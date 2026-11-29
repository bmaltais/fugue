#!/bin/bash
# Starts fugue-helper --serve-http in the container (packaging/docker/helper.Dockerfile, helper/README.md "Container image").
#
#   FUGUE_HELPER_KEY=<32 or more bytes>        the key, or
#   FUGUE_HELPER_KEY_FILE=/run/secrets/<name>  a mounted secret holding it (the first line, trimmed)
#   PORT (8765), FUGUE_MODELS (/workspace/models: folders separated by :)
#   FUGUE_HELPER_CACHE=<dir>                   where fetched models go (default /workspace/cache; empty: no fetching); passed as
#                                              `--cache` when this helper has it. It must not overlap FUGUE_MODELS: the helper refuses.
#   FUGUE_HELPER_CACHE_MAX=<GB>                optional, passed as `--cache-max`
#   FUGUE_HELPER_IDLE_MINUTES=<n>              the idle stop above
#   FUGUE_HELPER_ARGS                          more helper options, each checked against the helper's own usage text
#
# It listens on 0.0.0.0: inside a container that is the container's own network, and the platform's proxy (a RunPod pod's
# https://<pod>-<port>.proxy.runpod.net, or docker's -p) is the edge. The helper runs with a clean environment: the pod's
# own variables (RunPod's RUNPOD_API_KEY, SSH keys, ...) never reach it.
#
# Started as root (the image's default), the entrypoint makes the cache and state folders for uid 10001 (a RunPod network volume
# mounted at /workspace is owned by root), puts the key files in /dev/shm owned by 10001, and then drops to 10001 with no
# capabilities (setpriv) before the helper runs: the helper itself never runs as root. Started as any other user, it
# changes nothing and runs as that user.
#
# On a RunPod pod (RUNPOD_API_KEY and RUNPOD_POD_ID set) the helper ends its own pod after FUGUE_HELPER_IDLE_MINUTES (15; 0: never)
# idle minutes (helper/src/runpod_idle.h): the pod's key goes to the helper in a file in /dev/shm, never in its environment.
set -euo pipefail

helper=/usr/local/bin/fugue-helper-cuda
die() { echo "fugue-helper: $*" >&2; exit 2; }

key=
if [[ -n ${FUGUE_HELPER_KEY_FILE:-} ]]; then
  [[ -r $FUGUE_HELPER_KEY_FILE ]] || die "FUGUE_HELPER_KEY_FILE=$FUGUE_HELPER_KEY_FILE cannot be read"
  IFS= read -r key <"$FUGUE_HELPER_KEY_FILE" || true
elif [[ -n ${FUGUE_HELPER_KEY:-} ]]; then
  key=$FUGUE_HELPER_KEY
else
  die "no key: set FUGUE_HELPER_KEY (or FUGUE_HELPER_KEY_FILE) to at least 32 bytes, for example the output of: openssl rand -hex 24"
fi
key="${key#"${key%%[![:space:]]*}"}"
key="${key%"${key##*[![:space:]]}"}"
((${#key} >= 32)) || die "the key is ${#key} bytes; it must be at least 32 (openssl rand -hex 24)"

uid=10001
root=false
[[ $(id -u) -eq 0 ]] && root=true
drop=()
if $root; then
  drop=(setpriv --reuid="$uid" --regid="$uid" --clear-groups --inh-caps=-all --bounding-set=-all --no-new-privs)
  "${drop[@]}" true 2>/dev/null || die "cannot drop privileges (setpriv failed): the container needs the default capabilities, or start it as a non-root user"
fi

# The helper wants a key file only its owner can read; a mounted secret rarely is, so the key is copied, to memory (/dev/shm),
# never to a volume or the image's layer.
umask 077
dir="$(mktemp -d -p /dev/shm)" || die "cannot make a folder in /dev/shm for the key file"
printf '%s\n' "$key" >"$dir/helper.key"
unset key
runpod_key=
if [[ -n ${RUNPOD_API_KEY:-} && -n ${RUNPOD_POD_ID:-} && ${FUGUE_HELPER_IDLE_MINUTES-15} != 0 ]]; then
  [[ ${FUGUE_HELPER_IDLE_MINUTES-15} =~ ^[0-9]+$ ]] || die "FUGUE_HELPER_IDLE_MINUTES must be a number of minutes (0: never)"
  printf '%s\n' "$RUNPOD_API_KEY" >"$dir/runpod.key"
  runpod_key="$dir/runpod.key"
fi
$root && chown -R $uid:$uid "$dir"

# A folder the helper writes, made for uid 10001 (exactly this folder, not what is in it). No part of its path may be a link, and the
# folder is made with its final mode, then chown -h'd (which never follows a link), then looked at again.
make_writable() {
  local folder=$1 resolved
  resolved="$(realpath -m -- "$folder")"
  [[ $resolved == "${folder%/}" ]] || die "$folder passes through a symbolic link ($resolved); the image will not change an owner through one"
  if $root; then
    mkdir -p -- "$(dirname -- "$folder")" 2>/dev/null || return 1
    [[ -e $folder ]] || mkdir -m 0750 -- "$folder" 2>/dev/null || return 1
    chown -h "$uid:$uid" -- "$folder" 2>/dev/null || return 1
    [[ -d $folder && ! -L $folder && $(stat -c %u -- "$folder") == "$uid" ]] || die "$folder is not a folder owned by uid $uid after all"
  else
    mkdir -p -- "$folder" 2>/dev/null || return 1
  fi
  [[ -w $folder ]] || "${drop[@]}" test -w "$folder"
}

# What the helper may write: its hashes of the model files (XDG_STATE_HOME) go to the volume when it can be written, else to memory.
state=/workspace/state
# (A subshell: a link planted at the state folder makes make_writable die, which here only sends the state to memory.)
if ! (make_writable "$state"); then
  echo "fugue-helper: warning: $state cannot be used; the state is kept in memory" >&2
  state="$(mktemp -d -p /dev/shm)"
  $root && chown $uid:$uid "$state"
fi

models="${FUGUE_MODELS:-/workspace/models}"
mkdir -p "${models%%:*}" 2>/dev/null || true

# The helper and its probes get a clean environment: only what it needs of the image's.
base_env=(PATH="$PATH" HOME=/home/fugue LANG="${LANG:-C.UTF-8}" TMPDIR="${TMPDIR:-/tmp}")
for name in LD_LIBRARY_PATH NVIDIA_VISIBLE_DEVICES NVIDIA_DRIVER_CAPABILITIES CUDA_VISIBLE_DEVICES; do
  [[ -v $name ]] && base_env+=("$name=${!name}")
done

# The options the helper itself lists (its usage text), so a typo or a made-up option stops here with a clear message,
# and so an option that only a newer helper has (--cache) is passed only to a helper that has it. Whole words only.
usage="$("${drop[@]}" env -i "${base_env[@]}" "$helper" --serve-http 2>&1 || true)"
words="$(tr -s ' []|,\n' '\n' <<<"$usage")"
has_option() { grep -qxF -- "$1" <<<"$words"; }
args=(--serve-http --listen 0.0.0.0 --port "${PORT:-8765}" --key-file "$dir/helper.key" --models "$models")
cache="${FUGUE_HELPER_CACHE-/workspace/cache}"
if [[ -n $cache ]]; then
  if has_option --cache; then
    make_writable "$cache" || echo "fugue-helper: warning: $cache cannot be written; fetching will fail" >&2
    args+=(--cache "$cache")
    [[ -z ${FUGUE_HELPER_CACHE_MAX:-} ]] || args+=(--cache-max "$FUGUE_HELPER_CACHE_MAX")
  elif [[ -n ${FUGUE_HELPER_CACHE+set} ]]; then
    die "FUGUE_HELPER_CACHE is set, but this helper has no --cache option"
  fi
fi
if [[ -n $runpod_key ]]; then
  if has_option --idle-terminate-minutes; then
    args+=(--idle-terminate-minutes "${FUGUE_HELPER_IDLE_MINUTES-15}" --runpod-key-file "$runpod_key" --runpod-pod-id "$RUNPOD_POD_ID")
    # For the image's own smoke test only (the helper refuses any address but loopback).
    [[ -z ${FUGUE_HELPER_RUNPOD_API_BASE:-} ]] || args+=(--runpod-api-base "$FUGUE_HELPER_RUNPOD_API_BASE")
  else
    rm -f -- "$runpod_key"
    echo "fugue-helper: warning: this helper has no idle stop; the pod is not ended by itself" >&2
  fi
fi
read -r -a extra <<<"${FUGUE_HELPER_ARGS:-}"
for word in "${extra[@]}"; do
  [[ $word == --* ]] || continue
  case $word in
    --serve-http | --listen | --port | --key-file | --models | --cache | --cache-max | --fetch-hosts | --fetch-test-base | --idle-terminate-minutes | --runpod-key-file | --runpod-pod-id | --runpod-api-base | --exit-on-stdin-eof | --idle-exit | --socket) die "FUGUE_HELPER_ARGS cannot set $word: the image sets it (see FUGUE_HELPER_CACHE, FUGUE_HELPER_CACHE_MAX and FUGUE_HELPER_IDLE_MINUTES)" ;;
  esac
  has_option "${word%%=*}" || die "FUGUE_HELPER_ARGS: this helper has no option $word"
done
args+=("${extra[@]}" "$@")

exec "${drop[@]}" env -i "${base_env[@]}" XDG_STATE_HOME="$state" "$helper" "${args[@]}"
