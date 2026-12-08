#!/bin/sh
# A fake PhotoCraft companion, `fugue-photocraft`, for tests/photocraft and for driving the panel by hand (docs/photocraft-panel.md). It speaks
# the same commands as the real one (`status --json`, `launch --json`, `actions --json`, `run NAME [--prompt TEXT] [--seed N] [--count N] [--input k=v]... --json`,
# and `fill`, which is `run fill`; for a run that made variations also `pick JOB N`, `keep JOB [N|all]` and `discard JOB`, each `--json`) and does what the files in $FAKE_PC_DIR say, so a test sets the scene by writing files and reads what happened
# from `calls`:
#
#   status.json   what `status` prints (default: PhotoCraft 0.23.1 with nook.jpg and a 200 x 330 selection); status.delay seconds before it
#                 answers; status.exit its exit code; status.err what it writes on stderr
#   down          while this file is there `status` says PhotoCraft is not running; a `launch` that succeeds takes it away
#   launch.json   what `launch` prints (default {"pid": 4242, "port": 51234}); launch.exit its exit code; launch.delay; launch.err on stderr
#   actions.json  what `actions` prints (default: the five rows fill, remove, expand, upscale and cutout); actions.delay, actions.exit, actions.err
#   fill.script   what `run` and `fill` do, one line at a time (`<name>.script` first when there is one, so each action may do its own): `sleep N`, `until FILE` (hold until the file exists: a test gates a step on the condition it waits for, not on a timer), `stderr TEXT`, `exit N`, `rm FILE`, `wait` (until it is interrupted), or any
#                 other line printed as it is (a JSON line, or a line that is not JSON)
#   pick.json, keep.json, discard.json   what that command prints (default: {"event": "picked", "job": JOB, "visible": N}, {"event": "kept", "job": JOB,
#                 "kept": [N] or [1, 2, 3] for all, "layer": "Fill 1" or "Generative Fill"} and {"event": "discarded", "job": JOB}); <command>.exit its
#                 exit code (a refusal is {"event": "failed", "reason": "...", "code": "moved"} with exit 1); <command>.delay seconds before it answers
#   doors.exit    `doors` ends at once with this code (2: a companion without `doors`)
#   doors.script  what `doors` prints, as fill.script (`until FILE` and plain lines); meanwhile each line on its input is added to `notices`,
#                 and it ends when both are done (Fugue closes its input when it quits)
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
        # shellcheck disable=SC2016 # the backticks are the companion's own words, not a command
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
pick|keep|discard)
    [ -f "$dir/$command.delay" ] && sleep "$(cat "$dir/$command.delay")"
    if [ -f "$dir/$command.json" ]; then
        cat "$dir/$command.json"
    else
        job=${1:-}
        case $command in
        pick) printf '{"event": "picked", "job": "%s", "visible": %s}\n' "$job" "${2:-1}" ;;
        keep)
            if [ "${2:-all}" = all ]; then
                printf '{"event": "kept", "job": "%s", "kept": [1, 2, 3], "layer": "Generative Fill"}\n' "$job"
            else
                printf '{"event": "kept", "job": "%s", "kept": [%s], "layer": "Fill 1"}\n' "$job" "$2"
            fi ;;
        discard) printf '{"event": "discarded", "job": "%s"}\n' "$job" ;;
        esac
    fi
    [ -f "$dir/$command.exit" ] && code=$(cat "$dir/$command.exit")
    ;;
doors)
    [ -f "$dir/doors.exit" ] && exit "$(cat "$dir/doors.exit")" # an older companion: argparse's usage error, before anything
    # Its input is read while the script plays, as the real one reads notices while it watches (an explicit <&0: a job in the background
    # would read /dev/null otherwise).
    cat <&0 >>"$dir/notices" &
    if [ -f "$dir/doors.script" ]; then
        while IFS= read -r line; do
            case $line in
            "until "*) while [ ! -f "${line#until }" ]; do sleep 0.01; done ;;
            *) printf '%s\n' "$line" ;;
            esac
        done <"$dir/doors.script"
    fi
    wait
    ;;
actions)
    [ -f "$dir/actions.delay" ] && sleep "$(cat "$dir/actions.delay")"
    [ -f "$dir/actions.err" ] && cat "$dir/actions.err" >&2
    if [ -f "$dir/actions.json" ]; then
        cat "$dir/actions.json"
    else
        printf '%s\n' '[{"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "optional", "seed": true, "inputs": [{"name": "strength", "choices": [], "default": "100", "range": {"min": 10, "max": 100}, "advanced": true}, {"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true}], "result": "layer", "count": {"max": 4}},
 {"name": "remove", "fugue_action": "remove", "selection": "required", "prompt": "none", "seed": true, "inputs": [{"name": "repaint_margin", "choices": [], "default": "0", "range": {"min": 0, "max": 50}, "advanced": true}], "result": "layer"},
 {"name": "expand", "fugue_action": "expand", "selection": "none", "prompt": "none", "seed": true, "inputs": [{"name": "side", "choices": ["left", "right", "top", "bottom"], "default": "right"}, {"name": "amount", "choices": ["25%", "50%"], "default": "25%"}], "result": "grow"},
 {"name": "upscale", "fugue_action": "upscale", "selection": "none", "prompt": "none", "seed": false, "inputs": [{"name": "method", "choices": ["fast", "best"], "default": "fast", "fugue_actions": {"fast": "upscale", "best": "upscale-best-detail"}}, {"name": "scale", "choices": ["2x", "4x"], "default": "2x", "depends_on": {"input": "method", "choices": {"fast": ["2x", "4x"], "best": ["2x", "3x"]}}}], "result": "document"},
 {"name": "cutout", "fugue_action": "remove-background-action", "selection": "optional", "prompt": "none", "seed": false, "inputs": [], "result": "layer"}]'
    fi
    [ -f "$dir/actions.exit" ] && code=$(cat "$dir/actions.exit")
    ;;
fill|run)
    name=fill
    [ "$command" = run ] && name=$1
    script=$dir/$name.script
    [ -f "$script" ] || script=$dir/fill.script
    sleeper=
    trap 'log interrupted; printf "%s\n" "{\"event\": \"cancelled\"}"; [ -n "$sleeper" ] && kill "$sleeper" 2>/dev/null; log "end $command"; exit 130' INT
    while IFS= read -r line; do
        case $line in
        "sleep "*) sleep "${line#sleep }" & sleeper=$!; wait "$sleeper" ;;
        "until "*) while [ ! -f "${line#until }" ]; do sleep 0.01 & sleeper=$!; wait "$sleeper"; done ;;
        "stderr "*) printf '%s\n' "${line#stderr }" >&2 ;;
        "exit "*) log "end $command"; exit "${line#exit }" ;;
        "rm "*) rm -f "${line#rm }" ;;
        wait) sleep 30 & sleeper=$!; wait "$sleeper" ;;
        *) printf '%s\n' "$line" ;;
        esac
    done <"$script"
    ;;
*)
    echo "unknown command: $command" >&2
    code=2
    ;;
esac
log "end $command"
exit "$code"
