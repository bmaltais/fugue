#!/bin/bash
# Starts fugue-helper --serve-http in the container (packaging/docker/helper.Dockerfile, helper/README.md "Container image").
#
#   FUGUE_HELPER_KEY=<32 or more bytes>        the key, or
#   FUGUE_HELPER_KEY_FILE=/run/secrets/<name>  a mounted secret holding it (the first line, trimmed)
#   PORT (8765), FUGUE_MODELS (/workspace/models: folders separated by :)
#   FUGUE_HELPER_CACHE=<dir>                   where fetched models go (default /workspace/cache; empty: no fetching); passed as
#                                              `--cache` when this helper has it. It must not overlap FUGUE_MODELS: the helper refuses.
#   FUGUE_HELPER_CACHE_MAX=<GB>                optional, passed as `--cache-max`
#   FUGUE_HELPER_ARGS                          more helper options, each checked against the helper's own usage text
#
# It listens on 0.0.0.0: inside a container that is the container's own network, and the platform's proxy (a RunPod pod's
# https://<pod>-<port>.proxy.runpod.net, or docker's -p) is the edge. The helper runs with a clean environment: the pod's
# own variables (RunPod's RUNPOD_API_KEY, SSH keys, ...) never reach it.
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

# The helper wants a key file only its owner can read; a mounted secret rarely is, so the key is copied, to memory (/dev/shm),
# never to a volume or the image's layer.
umask 077
dir="$(mktemp -d -p /dev/shm)" || die "cannot make a folder in /dev/shm for the key file"
printf '%s\n' "$key" >"$dir/helper.key"
unset key

# What the helper may write: its hashes of the model files (XDG_STATE_HOME) go to the volume when it is writable, else to memory.
state=/workspace/state
if ! mkdir -p "$state" 2>/dev/null || [[ ! -w $state ]]; then state="$(mktemp -d -p /dev/shm)"; fi

models="${FUGUE_MODELS:-/workspace/models}"
mkdir -p "${models%%:*}" 2>/dev/null || true

# The options the helper itself lists (its usage text), so a typo or a made-up option stops here with a clear message,
# and so an option that only a newer helper has (--cache) is passed only to a helper that has it.
usage="$("$helper" --serve-http 2>&1 || true)"
has_option() { grep -q -e "$1" <<<"$usage"; }
args=(--serve-http --listen 0.0.0.0 --port "${PORT:-8765}" --key-file "$dir/helper.key" --models "$models")
cache="${FUGUE_HELPER_CACHE-/workspace/cache}"
if [[ -n $cache ]]; then
  if has_option -- --cache; then
    args+=(--cache "$cache")
    [[ -z ${FUGUE_HELPER_CACHE_MAX:-} ]] || args+=(--cache-max "$FUGUE_HELPER_CACHE_MAX")
  elif [[ -n ${FUGUE_HELPER_CACHE+set} ]]; then
    die "FUGUE_HELPER_CACHE is set, but this helper has no --cache option"
  fi
fi
read -r -a extra <<<"${FUGUE_HELPER_ARGS:-}"
for word in "${extra[@]}"; do
  [[ $word == --* ]] || continue
  case $word in
    --serve-http | --listen | --port | --key-file | --models) die "FUGUE_HELPER_ARGS cannot set $word: the image sets it" ;;
  esac
  has_option "${word%%=*}" || die "FUGUE_HELPER_ARGS: this helper has no option $word"
done
args+=("${extra[@]}" "$@")

clean=(PATH="$PATH" HOME="${HOME:-/home/fugue}" LANG="${LANG:-C.UTF-8}" TMPDIR="${TMPDIR:-/tmp}" XDG_STATE_HOME="$state")
for name in LD_LIBRARY_PATH NVIDIA_VISIBLE_DEVICES NVIDIA_DRIVER_CAPABILITIES CUDA_VISIBLE_DEVICES; do
  [[ -v $name ]] && clean+=("$name=${!name}")
done
exec env -i "${clean[@]}" "$helper" "${args[@]}"
