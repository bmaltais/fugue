#!/bin/bash
# A real `fetch` over https (helper/README.md, "Fetching models"): the helper downloads a small file from huggingface.co at a
# pinned commit (389 bytes, through Hugging Face's redirect) into its cache and checks its sha256. It proves TLS works on this
# host: the OpenSSL in the binary, and the trusted certificates it finds (src/tls_trust.h). Needs the network, curl and python3.
# Then the same with SSL_CERT_FILE naming no file: the fetch must fail, not trust everything.
#
#   helper/smoke-https.sh <fugue-helper binary>
set -euo pipefail

helper="${1:?usage: smoke-https.sh <fugue-helper binary>}"
source='https://huggingface.co/openai/clip-vit-large-patch14/resolve/32bd64288804d66eefd0ccbe215aa642df71cc41/special_tokens_map.json'
sha=f8c0d6c39aee3f8431078ef6646567b0aba7f2246e9c54b8b99d55c22b707cbf
size=389
work="$(mktemp -d)"
pid=
cleanup() { [[ -n $pid ]] && kill "$pid" 2>/dev/null || true; rm -rf "$work"; }
trap cleanup EXIT
mkdir -p "$work/models" "$work/tmp"
echo "secret-key" >"$work/key" && chmod 600 "$work/key"
export TMPDIR="$work/tmp" XDG_STATE_HOME="$work/state" XDG_CACHE_HOME="$work/xdg-cache"
auth=(-H "Authorization: Bearer secret-key")
failures=0

# Starts the helper with a cache (the environment given first), fetches the file as `name`, prints its last fetch_status.
fetch() { # name [VAR=value...]
  local name=$1 port st=""
  shift
  port=$((20000 + RANDOM % 12000)) # below the ephemeral range (32768 and up)
  env "$@" "$helper" --serve-http --listen 127.0.0.1 --port "$port" --key-file "$work/key" --models "$work/models" --cache "$work/cache" >>"$work/log" 2>&1 &
  pid=$!
  local url="http://127.0.0.1:$port/fugue/v1"
  for _ in $(seq 50); do curl -s -o /dev/null "$url/describe" && break; sleep 0.1; done
  curl -s "${auth[@]}" -X POST -d "{\"name\":\"$name\",\"source\":\"$source\",\"sha256\":\"$sha\",\"size\":$size}" "$url/fetch" >/dev/null
  for _ in $(seq 300); do
    st="$(curl -s "${auth[@]}" -X POST -d "{\"name\":\"$name\"}" "$url/fetch_status")"
    case $(python3 -c 'import json,sys; print(json.loads(sys.argv[1]).get("state", ""))' "$st") in queued | running) sleep 0.1 ;; *) break ;; esac
  done
  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  pid=
  echo "$st"
}
state() { python3 -c 'import json,sys; print(json.loads(sys.argv[1]).get("state", ""))' "$1"; }

st="$(fetch tokenizers/clip-l-special-tokens.json)"
if [[ $(state "$st") == "done" ]] && echo "$sha  $work/cache/tokenizers/clip-l-special-tokens.json" | sha256sum -c - >/dev/null 2>&1; then
  echo "ok   an https fetch from huggingface.co arrives, byte for byte"
else
  echo "FAIL an https fetch from huggingface.co: $st"
  failures=$((failures + 1))
fi
st="$(fetch tokenizers/untrusted.json SSL_CERT_FILE=/nonexistent/ca.pem)"
if [[ $(state "$st") == failed && ! -e $work/cache/tokenizers/untrusted.json ]]; then
  echo "ok   with SSL_CERT_FILE naming no file the fetch fails: $(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("error", {}).get("message", d))' "$st")"
else
  echo "FAIL with SSL_CERT_FILE naming no file the fetch did not fail: $st"
  failures=$((failures + 1))
fi
((failures == 0)) || { cat "$work/log" >&2; exit 1; }
