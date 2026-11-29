#!/bin/sh
# A stand-in for fugue-helper on the host (the `helper` setting of the ssh tests): logs how it was started, then says it serves.
# $FAKE_SSH_DIR/helper-mode: `busy-once` (cannot listen the first time), `busy` (always), `silent` (never serves), `slow` (serves after 0.4 s,
# and makes the file `served` just before it says so), else serves.
dir=${FAKE_SSH_DIR:?}
# `--serve-http` alone is how the script asks which options there are: the usage, and a failure, as the real helper does. A helper of an earlier
# release (the file helper-old) has no --upload-dir and refuses it as unknown.
old=; [ -f "$dir/helper-old" ] && old=1
if [ $# -eq 1 ]; then
  if [ -n "$old" ]; then
    echo "usage: fugue-helper --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...] [--cache DIR [--cache-max GB] [--fetch-hosts HOST,...]]" >&2
  else
    echo "usage: fugue-helper --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...] [--cache DIR [--cache-max GB] [--fetch-hosts HOST,...]] [--upload-dir DIR] [--upload-max GB]" >&2
  fi
  exit 2
fi
for a in "$@"; do
  if [ -n "$old" ] && [ "$a" = "--upload-dir" ]; then echo "fugue-helper: unknown option --upload-dir" >&2; exit 2; fi
done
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
