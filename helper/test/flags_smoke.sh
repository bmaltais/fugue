#!/bin/sh
# The real helper binary: its usage lists the options for a session someone else starts (the ssh script's probe reads it), a bind failure leaves no work
# folder, and the socket is removed when stdin closes; a CUDA ONNX job runs in a child process once an add-on is installed. No GPU. Run by ctest: flags_smoke.sh <fugue-helper binary>
helper=${1:?usage: flags_smoke.sh BINARY}
work=$(mktemp -d "${TMPDIR:-/tmp}/fugue-flags-smoke.XXXXXX") || exit 1
trap 'kill $pid $serve $inh $rs 2>/dev/null; rm -rf "$work"' EXIT
serve=""; inh=""; rs=""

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
exec 3>&-
n=0; while kill -0 $pid 2>/dev/null && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
kill -0 $pid 2>/dev/null && fail "still running after stdin closed"
[ ! -e "$work/sock" ] || fail "socket left behind"
[ -z "$(ls "$work/tmp")" ] || fail "work folder left after exit"
# An ONNX CUDA add-on installed after the helper opened ONNX Runtime (describe opens it): a removebg on cuda runs in a child process, which
# loads the add-on, while the helper stays up; one on the processor runs in the helper. The fake add-on's library is the system's ONNX Runtime
# (CI's is the CPU build, so the child says it has no CUDA provider). A copy of the binary: the add-on is looked for beside it. No GPU is used.
# A --run-job whose parent is not the pid it was given (its parent ended before it began) ends at once, without reading a request.
"$helper" --run-job --parent 1 </dev/null >/dev/null 2>&1 3</dev/null; [ $? = 127 ] || fail "a run-job child of another parent did not end at once"
ort=$(ldconfig -p 2>/dev/null | sed -n 's/.*libonnxruntime\.so\.1 .*=> //p' | head -1)
if command -v curl >/dev/null && command -v python3 >/dev/null && [ -n "$ort" ]; then
  mkdir -m 700 "$work/bin" "$work/rs"; mkdir -p "$work/models/birefnet"
  cp "$helper" "$work/bin/fugue-helper"
  cp "$(dirname "$0")/fixtures/tiny-birefnet.onnx" "$work/models/birefnet/tiny.onnx"
  CUDA_VISIBLE_DEVICES='' "$work/bin/fugue-helper" --serve-http --socket "$work/rs/a" --key-file "$work/key" --models "$work/models" </dev/null 2>"$work/rerr" &
  rs=$!
  ask() { curl -s --unix-socket "$work/rs/a" -H "Authorization: Bearer k" -d "$2" "http://helper/fugue/v1/$1"; }
  field() { python3 -c '
import json, sys
v = json.load(sys.stdin)
for k in sys.argv[1:]:
    v = v.get(k, "") if isinstance(v, dict) else ""
print(v)' "$@"; }
  n=0; while [ ! -S "$work/rs/a" ] && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done
  if ask describe '{}' | grep -q image.removebg; then
    mkdir -p "$work/bin/onnx-cuda/lib"
    ln -s "$ort" "$work/bin/onnx-cuda/lib/libonnxruntime.so.1"; : > "$work/bin/onnx-cuda/lib/libonnxruntime_providers_cuda.so"
    echo '{"addon": "onnx-cuda"}' > "$work/bin/onnx-cuda/manifest.json"
    png=$(python3 -c '
import base64, struct, zlib
chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
rows = (b"\0" + b"\x80\x40\x20" * 64) * 64
print(base64.b64encode(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 64, 64, 8, 2, 0, 0, 0))
                       + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")).decode())')
    removebg() { # DEVICE: the job's end state, then its error message
      job=$(ask submit "{\"capability\":\"image.removebg\",\"params\":{\"context\":{\"model_path\":\"$work/models/birefnet/tiny.onnx\"},\"device\":\"$1\"},\"inputs\":{\"image\":{\"data\":\"$png\",\"format\":\"png\"}}}" | field job)
      [ -n "$job" ] || fail "removebg on $1 not taken: $(cat "$work/rerr")"
      n=0; while [ $n -lt 300 ]; do
        state=$(ask status "{\"job\":\"$job\"}" | field state)
        { [ "$state" = "done" ] || [ "$state" = error ]; } && break
        sleep 0.1; n=$((n + 1))
      done
      echo "$state $(ask status "{\"job\":\"$job\"}" | field error message)"
    }
    ended=$(removebg cuda)
    case $ended in error*) ;; *) fail "removebg on cuda with a CPU add-on: $ended";; esac
    grep -q "CUDA ONNX jobs run in a new process each" "$work/rerr" || fail "no line for the stale ONNX Runtime: $(cat "$work/rerr")"
    grep -q "removebg runs in process" "$work/rerr" || fail "the cuda job did not run in a child process: $(cat "$work/rerr")"
    # The child's own error: a CPU library has no CUDA provider; a CUDA one (a developer's onnxruntime-cuda) finds no CUDA libraries in the fake add-on.
    case $ended in *"no CUDA provider"*|*"ONNX CUDA add-on"*) ;; *) fail "the child's error: $ended";; esac
    kill -0 $rs 2>/dev/null || fail "the helper ended: $(cat "$work/rerr")"
    ended=$(removebg cpu)
    [ "${ended%% *}" = "done" ] || fail "removebg on the processor: $ended: $(cat "$work/rerr")"
    [ "$(grep -c "runs in process" "$work/rerr")" = 1 ] || fail "the processor job ran in a child process"
  fi
  kill -TERM $rs; wait $rs 2>/dev/null; rs=""
fi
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
