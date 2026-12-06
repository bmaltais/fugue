#!/usr/bin/env bash
# src/engine/runpod_pod_watch.sh with a fake curl on PATH (no network): idle, a live and a zombie session, the deadline, the 403 fallback to stop,
# no key, and a non-loopback API. Scratch TMPDIR and status file; periods in ms.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
script="$root/src/engine/runpod_pod_watch.sh"
work="$(mktemp -d)"; trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
mkdir -p "$work/bin" "$work/tmp"
# fake curl: logs "<body> <url>" and the config read from stdin; answers with the codes in $work/codes (one per call, the last repeats).
cat >"$work/bin/curl" <<'CURL'
#!/bin/sh
body=; url=; while [ $# -gt 0 ]; do case $1 in -d) body=$2; shift ;; http*) url=$1 ;; esac; shift; done
echo "$body $url" >>"$FAKE_DIR/calls"; cat >>"$FAKE_DIR/stdin"
n=$(wc -l <"$FAKE_DIR/calls"); c=$(sed -n "${n}p" "$FAKE_DIR/codes"); [ -n "$c" ] || c=$(tail -n 1 "$FAKE_DIR/codes"); printf %s "$c"
CURL
chmod +x "$work/bin/curl"
printf 'HOME=/root\0RUNPOD_API_KEY=sekret\0RUNPOD_POD_ID=pod123\0' >"$work/environ"
export FAKE_DIR="$work" TMPDIR="$work/tmp" FUGUE_POD_WATCH_ENVIRON="$work/environ" FUGUE_POD_WATCH_STATUS="$work/status" \
  FUGUE_POD_WATCH_API=http://127.0.0.1:9 PATH="$work/bin:$PATH"
reset() { rm -f "$work/calls" "$work/stdin" "$work/status"; rm -rf "$work"/tmp/*; echo "${1:-200}" >"$work/codes"; }
run() { timeout "${T:-5}" sh "$script" --period 50 "$@" 2>/dev/null; }

reset; run --idle-s 0 || fail "idle: exit $?"
grep -q '"terminate".*pod123/action' "$work/calls" || fail "idle: no terminate"
grep -q 'Bearer sekret' "$work/stdin" || fail "key not sent"
grep -q 'reason=idle' "$work/status" || fail "status: $(cat "$work/status")"

reset; echo '403
200' >"$work/codes"; run --idle-s 0 || fail "403: exit $?"
[ "$(cut -d' ' -f1 "$work/calls" | tr '\n' ,)" = '{"action":"terminate"},{"action":"stop"},' ] || fail "403 calls: $(cat "$work/calls")"

reset; echo '500
500
200' >"$work/codes"; run --idle-s 0 || fail "retry: exit $?"
[ "$(wc -l <"$work/calls")" = 3 ] || fail "retry calls"

reset; run --idle-s 0 --deadline 1 || fail "budget"
reset; run --idle-s 1000 --deadline 1 || fail "deadline: exit $?"
grep -q 'reason=budget' "$work/status" || fail "deadline reason"

# the grace period: the idle clock starts after it (a start still installing has no session yet), the deadline does not wait for it
reset; rc=0; T=2 run --idle-s 0 --grace-s 60 || rc=$?; [ "$rc" = 124 ] || fail "grace: exit $rc"; [ ! -e "$work/calls" ] || fail "grace: called the API"
reset; run --idle-s 0 --grace-s 1 || fail "grace end: exit $?"; grep -q 'reason=idle' "$work/status" || fail "grace end reason"
reset; run --idle-s 0 --grace-s 60 --deadline 1 || fail "grace deadline: exit $?"; grep -q 'reason=budget' "$work/status" || fail "grace deadline reason"

# the grace ends at the first live session: it then goes away, and idle (1 s) fires long before the grace (600 s)
reset; mkdir "$work/tmp/fugue-ssh.a"; sleep 30 & live=$!; echo $live >"$work/tmp/fugue-ssh.a/pid"
( sleep 1; kill $live ) & rc=0; T=8 run --idle-s 1 --grace-s 600 || rc=$?; [ "$rc" = 0 ] || fail "grace after a session: exit $rc"
grep -q 'reason=idle' "$work/status" || fail "grace after a session: no idle"
# a pid file that never held a live process: still the grace
reset; mkdir "$work/tmp/fugue-ssh.a"; echo 999999 >"$work/tmp/fugue-ssh.a/pid"
rc=0; T=2 run --idle-s 0 --grace-s 60 || rc=$?; [ "$rc" = 124 ] || fail "grace, no live pid: exit $rc"

# the `ready` marker (next to the status file) ends the grace: idle fires 1 s later; without it the grace still holds
reset; touch "$work/ready"; run --idle-s 1 --grace-s 600 || fail "ready marker: exit $?"; grep -q 'reason=idle' "$work/status" || fail "ready marker: no idle"
rm -f "$work/ready"; reset; rc=0; T=2 run --idle-s 0 --grace-s 600 || rc=$?; [ "$rc" = 124 ] || fail "no marker: exit $rc"

# a live session keeps the pod; a zombie or a dead pid does not
reset; mkdir "$work/tmp/fugue-ssh.a"; sleep 30 & live=$!; echo $live >"$work/tmp/fugue-ssh.a/pid"
rc=0; T=2 run --idle-s 1 || rc=$?; [ "$rc" = 124 ] || fail "live: exit $rc"; [ ! -e "$work/calls" ] || fail "live: called the API"
kill $live
reset; mkdir "$work/tmp/fugue-ssh.a"; echo 999999 >"$work/tmp/fugue-ssh.a/pid"
run --idle-s 0 || fail "dead pid kept the pod"
reset; mkdir "$work/tmp/fugue-ssh.a"; ( exit 0 ) & dead=$!; sleep 0.1
# an unreaped child of this shell stays a zombie until wait
echo $dead >"$work/tmp/fugue-ssh.a/pid"; run --idle-s 0 || fail "zombie kept the pod"; wait $dead || true

reset; printf 'HOME=/root\0' >"$work/environ2"
rc=0; FUGUE_POD_WATCH_ENVIRON="$work/environ2" run --idle-s 0 || rc=$?; [ "$rc" = 3 ] || fail "nokey: exit $rc"
grep -q '^watch=nokey' "$work/status" || fail "nokey status"; [ ! -e "$work/calls" ] || fail "nokey called"

reset; rc=0; FUGUE_POD_WATCH_API=https://example.com run --idle-s 0 || rc=$?; [ "$rc" = 2 ] || fail "api refusal: exit $rc"
[ ! -e "$work/calls" ] || fail "refused API was called"
echo "pod_watch: ok"
