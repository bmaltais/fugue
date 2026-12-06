#!/bin/sh
# Pod-side watchdog (runpod-ssh design 4). Ends the pod when no Fugue ssh session has been alive for --idle-s, or at --deadline (unix time, 0 = none),
# using the pod's own key from PID 1's environment. --grace-s G: the idle clock starts G seconds from now (a start is still installing the helper
# and has no session yet); the grace ends as soon as one live session has been seen. Usage: runpod_pod_watch.sh --idle-s N [--deadline T] [--grace-s G] [--period MS]
# Env (test seams): FUGUE_POD_WATCH_API (loopback http only), FUGUE_POD_WATCH_ENVIRON (default /proc/1/environ), FUGUE_POD_WATCH_STATUS.
idle=900 deadline=0 period=30000 grace=0
while [ $# -gt 0 ]; do
  case $1 in
  --idle-s) idle=$2 ;; --deadline) deadline=$2 ;; --period) period=$2 ;; --grace-s) grace=$2 ;;
  *) echo "watch: unknown option $1" >&2; exit 2 ;;
  esac
  shift 2 || { echo "watch: missing value" >&2; exit 2; }
done
for n in "$idle" "$deadline" "$period" "$grace"; do case $n in '' | *[!0-9]*) echo "watch: numbers only" >&2; exit 2 ;; esac; done
status=${FUGUE_POD_WATCH_STATUS:-/root/.fugue-pod/watch.status}
say() { mkdir -p "${status%/*}" 2>/dev/null; printf 'watch=%s %s at=%s\n' "$1" "$2" "$(date +%s)" >"$status" 2>/dev/null; echo "fugue-pod-watch: $1 $2" >&2; }
snooze() { sleep "$(($1 / 1000)).$(printf %03d $(($1 % 1000)))"; }

api=https://api.runpod.io proto=https
if [ -n "${FUGUE_POD_WATCH_API:-}" ]; then
  case $FUGUE_POD_WATCH_API in
  http://127.0.0.1 | http://127.0.0.1:* | http://localhost | http://localhost:* | http://\[::1\] | http://\[::1\]:*) api=${FUGUE_POD_WATCH_API%/} proto=http ;;
  *) say refused "api=not-loopback"; exit 2 ;;
  esac
fi
environ=${FUGUE_POD_WATCH_ENVIRON:-/proc/1/environ}
vars=$(tr '\0' '\n' <"$environ" 2>/dev/null) || vars=
key=$(printf '%s\n' "$vars" | sed -n 's/^RUNPOD_API_KEY=//p' | head -n 1)
pod=$(printf '%s\n' "$vars" | sed -n 's/^RUNPOD_POD_ID=//p' | head -n 1)
case $pod in '' | *[!A-Za-z0-9_-]*) key= ;; esac
if [ -z "$key" ]; then say nokey "environ=$environ"; exit 3; fi
say ok "idle_s=$idle deadline=$deadline grace_s=$grace"

# Same rule as the session script's sweep (ssh_session.cpp): a pid file naming a process that exists and is not a zombie.
alive() {
  for f in "${TMPDIR:-/tmp}"/fugue-ssh.*/pid; do
    p=$(cat "$f" 2>/dev/null) || continue
    case $p in '' | *[!0-9]*) continue ;; esac
    kill -0 "$p" 2>/dev/null || continue
    s=$(cat "/proc/$p/stat" 2>/dev/null) || continue
    s=${s##*\) }
    [ "${s%% *}" = Z ] || return 0
  done
  return 1
}

# POST the action; prints the HTTP status (000 when curl failed). The key goes through a curl config on stdin, never argv.
post() {
  printf 'header = "Authorization: Bearer %s"\n' "$key" |
    curl -K - --proto "=$proto" -sS -o /dev/null -w '%{http_code}' --max-time 30 -X POST -H 'Content-Type: application/json' \
      -d "{\"action\":\"$1\"}" "$api/v2/pods/$pod/action" 2>/dev/null
}

finish() {
  action=terminate wait=$period
  while :; do
    code=$(post "$action")
    code=${code:-000}
    case $code in
    2??) say ended "reason=$1 action=$action"; exit 0 ;;
    400 | 401 | 403) if [ "$action" = terminate ]; then action=stop; say retry "reason=$1 http=$code fallback=stop"; continue; fi ;;
    esac
    say retry "reason=$1 action=$action http=$code"
    snooze "$wait"
    [ "$wait" -ge $((period * 10)) ] || wait=$((wait * 2))
  done
}

# The idle clock reads `last`: it starts at now+grace, and a live session sets it to now. So the grace ends the first time a session is seen, and
# only --idle-s counts after that. A `ready` file in the status folder ends the grace the same way.
last=$(($(date +%s) + grace)) readyseen=
while :; do
  now=$(date +%s)
  if alive; then last=$now; fi
  # Fugue's `ready` marker (touched once the helper install is verified) also ends the grace, and starts the idle clock from now, once.
  if [ -z "$readyseen" ] && [ -e "${status%/*}/ready" ]; then readyseen=1; [ "$last" -le "$now" ] || last=$now; fi
  if [ "$deadline" -gt 0 ] && [ "$now" -ge "$deadline" ]; then finish budget; fi
  if [ $((now - last)) -ge "$idle" ]; then finish idle; fi
  snooze "$period"
done
