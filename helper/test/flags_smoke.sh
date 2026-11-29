#!/bin/sh
# The real helper binary: its usage lists the options for a session someone else starts (the ssh script's probe reads it), a bind failure leaves no work
# folder, and the socket is removed when stdin closes. No engine work, no GPU. Run by ctest: flags_smoke.sh <fugue-helper binary>
helper=${1:?usage: flags_smoke.sh BINARY}
work=$(mktemp -d "${TMPDIR:-/tmp}/fugue-flags-smoke.XXXXXX") || exit 1
trap 'kill $pid 2>/dev/null; rm -rf "$work"' EXIT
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
echo ok
