#!/bin/sh
# A stand-in for fugue-helper on the host (the `helper` setting of the ssh tests): logs how it was started, then says it serves.
# $FAKE_SSH_DIR/helper-mode: `busy-once` (cannot listen the first time), `busy` (always), `silent` (never serves), `slow` (serves after 0.4 s,
# and makes the file `served` just before it says so), else serves.
dir=${FAKE_SSH_DIR:?}
port=; keyfile=
prev=
for a in "$@"; do
  [ "$prev" = "--port" ] && port=$a
  [ "$prev" = "--key-file" ] && keyfile=$a
  prev=$a
done
# One file per start (helper.<time>.<pid>.log), so two helpers started at once do not interleave their lines.
{
  echo "args: $*"
  echo "key-mode: $(stat -c %a "$keyfile")"
  echo "key: $(cat "$keyfile")"
  echo "pid: $$"
} > "$dir/helper.$(date +%s%N).$$.log"
mode=$(cat "$dir/helper-mode" 2>/dev/null || echo serve)
case $mode in
  busy) echo "fugue-helper: cannot listen on 127.0.0.1:$port" >&2; exit 1 ;;
  busy-once) if [ ! -f "$dir/helper-busy-done" ]; then : > "$dir/helper-busy-done"; echo "fugue-helper: cannot listen on 127.0.0.1:$port" >&2; exit 1; fi ;;
  silent) exec sleep 600 ;;
  slow) sleep 0.4; : > "$dir/served" ;;
esac
echo "fugue-helper: serving http://127.0.0.1:$port/fugue/v1/ (models: 1 roots)" >&2
exec sleep 600
