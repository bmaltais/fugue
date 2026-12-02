#!/bin/sh
# A fake PhotoCraft companion, `fugue-photocraft`, for tests/photocraft and for driving the panel by hand (docs/photocraft-panel.md). It speaks
# the same three commands as the real one (`status --json`, `launch --json`, `fill --prompt TEXT [--seed N] --json`) and does what the files in
# $FAKE_PC_DIR say, so a test sets the scene by writing files and reads what happened from `calls`:
#
#   status.json   what `status` prints (default: PhotoCraft 0.23.1 with nook.jpg and a 200 x 330 selection); status.delay seconds before it
#                 answers; status.exit its exit code; status.err what it writes on stderr
#   down          while this file is there `status` says PhotoCraft is not running; a `launch` that succeeds takes it away
#   launch.json   what `launch` prints (default {"pid": 4242, "port": 51234}); launch.exit its exit code; launch.delay; launch.err on stderr
#   fill.script   what `fill` does, one line at a time: `sleep N`, `stderr TEXT`, `exit N`, `rm FILE`, `wait` (until it is interrupted), or any
#                 other line printed as it is (a JSON line, or a line that is not JSON)
#   calls         one line per call: "<time> start|end <command> <arguments> FUGUE_BIN=<value>", and "interrupted" when SIGINT came
#
# On SIGINT a fill prints {"event":"cancelled"} and exits 130, as the real one does. Standard library of the shell only.
dir=${FAKE_PC_DIR:?FAKE_PC_DIR names the folder the scene is in}
log() { printf '%s %s\n' "$(date +%s.%N)" "$*" >>"$dir/calls"; }
command=${1:-}
[ $# -gt 0 ] && shift
log "start $command $* FUGUE_BIN=${FUGUE_BIN:-}"
code=0
case $command in
status)
    [ -f "$dir/status.delay" ] && sleep "$(cat "$dir/status.delay")"
    [ -f "$dir/status.err" ] && cat "$dir/status.err" >&2
    if [ -f "$dir/status.json" ]; then
        cat "$dir/status.json"
    elif [ -f "$dir/down" ]; then
        printf '%s\n' '{"connected": false, "version": null, "document": null, "selection": null, "reason": "PhotoCraft was not started by `fugue-photocraft launch`. Run that first.", "code": "not_launched"}'
    else
        printf '%s\n' '{"connected": true, "version": "0.23.1", "document": {"name": "nook.jpg", "width": 1024, "height": 1024}, "selection": {"x": 520, "y": 240, "width": 200, "height": 330}, "reason": null, "code": null}'
    fi
    [ -f "$dir/status.exit" ] && code=$(cat "$dir/status.exit")
    ;;
launch)
    [ -f "$dir/launch.delay" ] && sleep "$(cat "$dir/launch.delay")"
    if [ -f "$dir/launch.json" ]; then cat "$dir/launch.json"; else printf '%s\n' '{"pid": 4242, "port": 51234}'; fi
    [ -f "$dir/launch.err" ] && cat "$dir/launch.err" >&2
    [ -f "$dir/launch.exit" ] && code=$(cat "$dir/launch.exit")
    [ "$code" = 0 ] && rm -f "$dir/down"
    ;;
fill)
    sleeper=
    trap 'log interrupted; printf "%s\n" "{\"event\": \"cancelled\"}"; [ -n "$sleeper" ] && kill "$sleeper" 2>/dev/null; log "end $command"; exit 130' INT
    while IFS= read -r line; do
        case $line in
        "sleep "*) sleep "${line#sleep }" & sleeper=$!; wait "$sleeper" ;;
        "stderr "*) printf '%s\n' "${line#stderr }" >&2 ;;
        "exit "*) log "end $command"; exit "${line#exit }" ;;
        "rm "*) rm -f "${line#rm }" ;;
        wait) sleep 30 & sleeper=$!; wait "$sleeper" ;;
        *) printf '%s\n' "$line" ;;
        esac
    done <"$dir/fill.script"
    ;;
*)
    echo "unknown command: $command" >&2
    code=2
    ;;
esac
log "end $command"
exit "$code"
