#!/bin/sh
# The real helper binary: its usage lists the options for a session someone else starts (the ssh script's probe reads it), a bind failure leaves no work
# folder, and the socket is removed when stdin closes. No GPU. Run by ctest: flags_smoke.sh <fugue-helper binary>
helper=${1:?usage: flags_smoke.sh BINARY}
work=$(mktemp -d "${TMPDIR:-/tmp}/fugue-flags-smoke.XXXXXX") || exit 1
trap 'kill $pid $serve $inh 2>/dev/null; rm -rf "$work"' EXIT
serve=""; inh=""

fail() { echo "FAIL $*" >&2; exit 1; }
chmod 700 "$work"; mkdir "$work/models" "$work/tmp"; echo k > "$work/key"; chmod 600 "$work/key"
usage=$("$helper" --serve-http </dev/null 2>&1 || :)
for option in --socket --exit-on-stdin-eof --idle-exit; do
  printf '%s\n' "$usage" | tr -s ' []|,' '\n' | grep -qxF -- "$option" || fail "usage lacks $option"
done
export TMPDIR="$work/tmp"
"$helper" --serve-http --socket "$work/sock" --key-file "$work/key" --models "$work/models" --idle-exit abc </dev/null 2>/dev/null && fail "junk --idle-exit accepted"
"$helper" --serve-http --socket "$work/sock" --key-file "$work/key" --models "$work/models" --idle-exit 0 </dev/null 2>/dev/null && fail "--idle-exit 0 accepted"
# A listener that cannot bind ends the helper and leaves no work folder.
mkdir -m 755 "$work/open"
"$helper" --serve-http --socket "$work/open/sock" --key-file "$work/key" --models "$work/models" </dev/null 2>/dev/null && fail "a 0755 folder was accepted"
[ -z "$(ls "$work/tmp")" ] || fail "work folder left: $(ls "$work/tmp")"
# Its stdin is a pipe we hold: the socket appears (0600), and goes when the pipe closes.
mkfifo "$work/in"
"$helper" --serve-http --socket "$work/sock" --key-file "$work/key" --models "$work/models" --exit-on-stdin-eof < "$work/in" 2>"$work/err" &
pid=$!
exec 3> "$work/in"
n=0; while [ ! -S "$work/sock" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
[ -S "$work/sock" ] || fail "no socket: $(cat "$work/err")"
[ "$(stat -c %a "$work/sock")" = 600 ] || fail "socket mode $(stat -c %a "$work/sock")"
# Every context option Fugue sends is one a remote client may set (an H3 run sent audio_vae_path and was refused, #1143): the job is refused
# for its missing model, not for the option.
if command -v curl >/dev/null; then
  for option in vae_path audio_vae_path clip_vision_path high_noise_diffusion_model_path; do
    answer=$(curl -s --unix-socket "$work/sock" -H "Authorization: Bearer k" -H "Content-Type: application/json" \
      -d "{\"capability\":\"latent.decode\",\"params\":{\"context\":{\"$option\":\"absent.safetensors\"}}}" http://helper/fugue/v1/submit)
    [ -n "$answer" ] || fail "no answer to a submit with $option"
    case "$answer" in *"remote client may set"*) fail "$option refused: $answer" ;; esac
  done
fi
exec 3>&-
n=0; while kill -0 $pid 2>/dev/null && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
kill -0 $pid 2>/dev/null && fail "still running after stdin closed"
[ ! -e "$work/sock" ] || fail "socket left behind"
[ -z "$(ls "$work/tmp")" ] || fail "work folder left after exit"
# The provider protocol on a socket (--serve --socket: the helper of a command-line call, engine/shared_helper.h). The helper holds PATH.live for
# as long as it serves; a socket it did not bind is never removed by its end; SIGTERM removes its own; SIGKILL leaves the file and frees the lock.
command -v flock >/dev/null || { echo "ok (no flock: the lifetime lock was not checked)"; exit 0; }
mkdir -m 700 "$work/serve"; s="$work/serve/h.sock"
waitsock() { n=0; while [ ! -S "$1" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done; [ -S "$1" ]; }
"$helper" --serve --socket "$s" --idle-exit 120 </dev/null 2>"$work/serr" &
serve=$!
waitsock "$s" || fail "--serve --socket: no socket: $(cat "$work/serr")"
[ "$(stat -c %a "$s")" = 600 ] || fail "--serve --socket: mode $(stat -c %a "$s")"
flock -n "$s.live" true && fail "the live helper does not hold $s.live"
# It keeps nothing its starter's parent left open: a lock held by a script (`flock FILE fugue ...`) is free once the script lets go, not 10 minutes later.
exec 7> "$work/inherited.lock"; flock -n 7 || fail "cannot take the test lock"
exec 8> "$work/inherited.pipe"
"$helper" --serve --socket "$work/serve/i.sock" --idle-exit 120 </dev/null 2>"$work/serr3" 7>&7 &
inh=$!
waitsock "$work/serve/i.sock" || fail "no socket for the inheriting helper: $(cat "$work/serr3")"
exec 7>&- 8>&-
flock -n "$work/inherited.lock" true || fail "the helper still holds a lock its parent left open"
[ -L "/proc/$inh/fd/7" ] && fail "the helper still has descriptor 7 open"
kill -TERM $inh; wait $inh 2>/dev/null
# Another helper on the path: refused while the file is there, and refused by the lock when the file was taken away (a start that raced).
"$helper" --serve --socket "$s" </dev/null 2>"$work/serr2" && fail "a second helper took a live socket"
grep -q "exists already" "$work/serr2" || fail "second helper said: $(cat "$work/serr2")"
mv "$s" "$s.moved"
"$helper" --serve --socket "$s" </dev/null 2>"$work/serr2" && fail "a second helper ran beside a live one"
grep -q "another helper serves" "$work/serr2" || fail "second helper said: $(cat "$work/serr2")"
[ ! -e "$s" ] || fail "the refused helper made a socket"
# Its end removes a socket only if it is the file it bound: another file at the path stays.
echo other > "$s"
kill -TERM $serve; wait $serve 2>/dev/null
[ "$(cat "$s" 2>/dev/null)" = other ] || fail "the helper's end removed a file that is not its socket"
flock -n "$s.live" true || fail "the lock outlived the helper"
rm -f "$s" "$s.moved"
# SIGTERM removes its own socket; SIGKILL leaves the file, and the lock goes with the process (the starter then replaces the file).
"$helper" --serve --socket "$s" </dev/null 2>"$work/serr" &
serve=$!
waitsock "$s" || fail "no socket the second time: $(cat "$work/serr")"
kill -TERM $serve; wait $serve 2>/dev/null
[ ! -e "$s" ] || fail "SIGTERM left the socket"
"$helper" --serve --socket "$s" </dev/null 2>"$work/serr" &
serve=$!
waitsock "$s" || fail "no socket the third time: $(cat "$work/serr")"
kill -KILL $serve; wait $serve 2>/dev/null
[ -S "$s" ] || fail "SIGKILL removed the socket (it cannot)"
flock -n "$s.live" true || fail "SIGKILL left the lock held"
serve=""
echo ok
