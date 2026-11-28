#!/bin/bash
# Starts fugue-helper --serve-http in the container (packaging/docker/helper.Dockerfile, helper/README.md "Container image").
#
#   FUGUE_HELPER_KEY=<32 or more bytes>        the key, or
#   FUGUE_HELPER_KEY_FILE=/run/secrets/<name>  a mounted secret holding it (the first line, trimmed)
#   PORT (8765), FUGUE_MODELS (/workspace/models: folders separated by :), FUGUE_HELPER_ARGS (extra helper options)
#
# It listens on 0.0.0.0: inside a container that is the container's own network, and the platform's proxy (a RunPod pod's
# https://<pod>-<port>.proxy.runpod.net, or docker's -p) is the edge.
set -euo pipefail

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

# The helper wants a key file only its owner can read; a mounted secret rarely is, so the key is copied.
umask 077
dir="${XDG_RUNTIME_DIR:-$(mktemp -d)}"
printf '%s\n' "$key" >"$dir/helper.key"
chmod 600 "$dir/helper.key"
unset key FUGUE_HELPER_KEY FUGUE_HELPER_KEY_FILE

models="${FUGUE_MODELS:-/workspace/models}"
mkdir -p "${models%%:*}" 2>/dev/null || true
# Extra options are split on whitespace, the way a shell would.
read -r -a extra <<<"${FUGUE_HELPER_ARGS:-}"
exec /usr/local/bin/fugue-helper-cuda --serve-http --listen 0.0.0.0 --port "${PORT:-8765}" --key-file "$dir/helper.key" \
  --models "$models" "${extra[@]}" "$@"
