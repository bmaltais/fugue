#!/bin/sh
# A stand-in for fugue-helper on the host (the `helper` setting of the ssh tests): logs how it was started, then says it serves.
# $FAKE_SSH_DIR/helper-mode: `busy-once` (cannot listen the first time), `busy` (always), `silent` (never serves), `slow` (serves after 0.15 s,
# and makes the file `served` just before it says so), `restart` (the first start serves until the file `restart-now` is made, then ends itself
# as a helper does to load the ONNX CUDA add-on: its line, exit 75; later starts serve), else serves.
dir=${FAKE_SSH_DIR:?}
# `--serve-http` alone is how the script asks which options there are: the usage, and a failure, as the real helper does. A helper of an earlier
# release (the file helper-old) has no --upload-dir and refuses it as unknown; one of the release before the session options (helper-prev) has
# --upload-dir but not --socket, --exit-on-stdin-eof and --idle-exit.
old=; [ -f "$dir/helper-old" ] && old=1
prev_release=; [ -f "$dir/helper-prev" ] && prev_release=1
if [ $# -eq 1 ]; then
  base="usage: fugue-helper --serve-http --listen ADDR --port N --key-file FILE --models DIR[:DIR...] [--cache DIR [--cache-max GB] [--fetch-hosts HOST,...]]"
  if [ -n "$old" ]; then echo "$base" >&2
  elif [ -n "$prev_release" ]; then echo "$base [--upload-dir DIR] [--upload-max GB]" >&2
  else echo "$base [--upload-dir DIR] [--upload-max GB] [--socket PATH in place of --listen and --port] [--exit-on-stdin-eof] [--idle-exit SECONDS]" >&2
  fi
  exit 2
fi
for a in "$@"; do
  if [ -n "$old" ] && [ "$a" = "--upload-dir" ]; then echo "fugue-helper: unknown option --upload-dir" >&2; exit 2; fi
  if { [ -n "$old" ] || [ -n "$prev_release" ]; } && { [ "$a" = "--socket" ] || [ "$a" = "--exit-on-stdin-eof" ] || [ "$a" = "--idle-exit" ]; }; then echo "fugue-helper: unknown option $a" >&2; exit 2; fi
done
port=; keyfile=; socket=; eof=
prev=
for a in "$@"; do
  [ "$prev" = "--port" ] && port=$a
  [ "$prev" = "--key-file" ] && keyfile=$a
  [ "$prev" = "--socket" ] && socket=$a
  [ "$a" = "--exit-on-stdin-eof" ] && eof=1
  prev=$a
done
# One file per start (helper.<time>.<pid>.log), so two helpers started at once do not interleave their lines.
{
  echo "args: $*"
  echo "key-mode: $(stat -c %a "$keyfile")"
  echo "key: $(cat "$keyfile")"
  echo "pid: $$"
  echo "socket-folder-mode: $(stat -c %a "${socket%/*}" 2>/dev/null)"
} > "$dir/helper.$(date +%s%N).$$.log"
mode=$(cat "$dir/helper-mode" 2>/dev/null || echo serve)
case $mode in
  busy) echo "fugue-helper: cannot listen on 127.0.0.1:$port" >&2; exit 1 ;;
  busy-once) if [ ! -f "$dir/helper-busy-done" ]; then : > "$dir/helper-busy-done"; echo "fugue-helper: cannot listen on 127.0.0.1:$port" >&2; exit 1; fi ;;
  silent) if [ -n "$eof" ]; then exec cat >/dev/null; fi; exec sleep 600 ;; # never serves, but ends with its stdin when it has it
  slow) sleep 0.15; : > "$dir/served" ;;
esac
if [ -n "$socket" ]; then echo "fugue-helper: serving unix:$socket (models: 1 roots)" >&2
else echo "fugue-helper: serving http://127.0.0.1:$port/fugue/v1/ (models: 1 roots)" >&2; fi
if [ "$mode" = restart ] && [ ! -f "$dir/helper-restarted" ]; then
  : > "$dir/helper-restarted"
  exec 4<&0 # a background job's stdin is /dev/null: the session's is given by number
  cat <&4 >/dev/null & reader=$!
  while kill -0 "$reader" 2>/dev/null && [ ! -f "$dir/restart-now" ]; do sleep 0.02; done
  kill "$reader" 2>/dev/null
  [ -f "$dir/restart-now" ] || exit 0
  echo "fugue-helper: restarting to load the ONNX CUDA add-on installed since it started" >&2
  exit 75
fi
# --exit-on-stdin-eof: the helper has the session's stdin and ends when it closes (it reads and drops what comes).
if [ -n "$eof" ]; then cat >/dev/null; echo "stdin closed" > "$dir/helper-stdin-closed"; exit 0; fi
exec sleep 600
