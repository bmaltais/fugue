#!/bin/bash
# Smoke test of `fugue-helper --serve-http` (helper/README.md), with curl; needs no model:
# auth, describe, the key file's mode, bad input, a missing model, a path outside the roots.
#
#   helper/smoke-http.sh build-helper-cpu/fugue-helper-cpu
set -euo pipefail

helper="${1:?usage: smoke-http.sh <fugue-helper binary>}"
work="$(mktemp -d)"
pid=
cleanup() { [[ -n $pid ]] && kill "$pid" 2>/dev/null || true; rm -rf "$work"; }
trap cleanup EXIT
mkdir -p "$work/models/vae" "$work/models/tokenizers" "$work/models/tokenizers/a=b"
head -c 1000 /dev/zero > "$work/models/vae/small.safetensors"
echo '{"v": 1}' > "$work/models/tokenizers/tok.json"
cp "$work/models/tokenizers/tok.json" "$work/models/tokenizers/a=b/tok.json"
# A link under a root that leads out of it, and an outside file the link points to.
mkdir -p "$work/outside"
head -c 1000 /dev/zero > "$work/outside/stolen.safetensors"
ln -s "$work/outside/stolen.safetensors" "$work/models/vae/link.safetensors"
ln -s "$work/outside" "$work/models/outdir"
echo "secret-key" > "$work/key"
mkdir -p "$work/tmp"
export TMPDIR="$work/tmp" # the helper's job folders are made here
export XDG_STATE_HOME="$work/state" # where the helper keeps its hashes of model files
export XDG_CACHE_HOME="$work/xdg-cache" # where the uploads go (never the real ~/.cache)
chmod 600 "$work/key"
# Ports below the kernel's ephemeral range (32768 and up), where an outgoing connection's own port could already hold one, and in
# separate ranges so the servers of one run never pick the same one.
port=$((20000 + RANDOM % 4000))
url="http://127.0.0.1:$port/fugue/v1"
failures=0

check() { # name, expected, actual
  if [[ $2 == "$3" ]]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'"; failures=$((failures + 1)); fi
}
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
auth=(-H "Authorization: Bearer secret-key")

chmod 644 "$work/key"
if "$helper" --serve-http --listen 127.0.0.1 --port "$port" --key-file "$work/key" --models "$work/models" 2>/dev/null; then
  check "a world-readable key file is refused" refused started
else
  check "a world-readable key file is refused" refused refused
fi
chmod 600 "$work/key"
if "$helper" --serve-http --listen 127.0.0.1 --port "$port" --models "$work/models" 2>/dev/null; then
  check "no key file is refused" refused started
else
  check "no key file is refused" refused refused
fi

"$helper" --serve-http --listen 127.0.0.1 --port "$port" --key-file "$work/key" --models "$work/models" 2>"$work/log" &
pid=$!
for _ in $(seq 50); do curl -s -o /dev/null "$url/describe" && break; sleep 0.1; done

check "no key: 401" 401 "$(code -X POST -d '{}' "$url/describe")"
check "wrong key: 401" 401 "$(code -X POST -H 'Authorization: Bearer nope' -d '{}' "$url/describe")"
check "the 401 body" unauthorized "$(curl -s -X POST -d '{}' "$url/describe" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"
describe="$(curl -s "${auth[@]}" -X POST -d '{}' "$url/describe")"
check "describe" "1 sdcpp False True" "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d["protocol"], d["engine"], d["shares_filesystem"], d["free_memory_bytes"] > 0)' "$describe")"
check "describe capabilities" "text.encode latent.sample latent.decode latent.encode image.upscale image.restore" "$(python3 -c 'import json,sys; print(" ".join(json.loads(sys.argv[1])["capabilities"][:6]))' "$describe")"
# The ONNX ops (image.reconstruct, image.removebg, image.segment, image.find, image.removeobject, image.depth, and image.object3d with a CUDA device) only where ONNX Runtime opened,
# and then build.onnxruntime is its version.
check "describe: the ONNX ops with build.onnxruntime" "True" "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); c=d["capabilities"][6:]; onnx={"image.reconstruct","image.removebg","image.segment","image.find","image.removeobject","image.depth","image.object3d"}; print(set(c) <= onnx and (c == []) == (d["build"].get("onnxruntime") is None) and (c == [] or "image.reconstruct" in c))' "$describe")"
# A tarball carries ONNX Runtime beside the binary (bin/package-helper): FUGUE_SMOKE_ONNXRUNTIME=<that version> checks that it opened.
if [[ -n ${FUGUE_SMOKE_ONNXRUNTIME:-} ]]; then
  check "describe: image.reconstruct on ONNX Runtime $FUGUE_SMOKE_ONNXRUNTIME" "True $FUGUE_SMOKE_ONNXRUNTIME" "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print("image.reconstruct" in d["capabilities"], d["build"].get("onnxruntime"))' "$describe")"
fi
check "bad JSON: 400" 400 "$(code "${auth[@]}" -X POST -d '{nope' "$url/describe")"
check "unknown capability: 400" 400 "$(code "${auth[@]}" -X POST -d '{"capability":"x.y"}' "$url/submit")"
miss='{"capability":"latent.decode","params":{"context":{"vae_path":{"name":"vae/absent.safetensors","size":5}}},"inputs":{"latent":{"data":"AAAA","format":"latent"}}}'
check "missing model: 400" 400 "$(code "${auth[@]}" -X POST -d "$miss" "$url/submit")"
check "missing model code" model_missing "$(curl -s "${auth[@]}" -X POST -d "$miss" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"
check "a path outside the roots: 400" 400 "$(code "${auth[@]}" -X POST -d '{"capability":"latent.decode","params":{"context":{"vae_path":"/etc/passwd"}}}' "$url/submit")"
check "a name with ..: 400" 400 "$(code "${auth[@]}" -X POST -d '{"capability":"latent.decode","params":{"context":{"vae_path":{"name":"../key"}}}}' "$url/submit")"
# The engine's tokenizer option (MOSS Image): a path outside the roots and a name with .. are refused, a handle is
# resolved in tokenizers/, and a file whose path the engine would read as a list of settings is refused.
tok() { echo "{\"capability\":\"text.encode\",\"params\":{\"context\":{\"tokenizer\":$1}}}"; }
check "a tokenizer path outside the roots: 400" 400 "$(code "${auth[@]}" -X POST -d "$(tok '"/etc/passwd"')" "$url/submit")"
check "a tokenizer name with ..: 400" 400 "$(code "${auth[@]}" -X POST -d "$(tok '{"name":"../key"}')" "$url/submit")"
check "a tokenizer handle in tokenizers/ is accepted" 200 "$(code "${auth[@]}" -X POST -d "$(tok '{"name":"tok.json"}')" "$url/submit")"
check "a tokenizer path with = is refused: 400" 400 "$(code "${auth[@]}" -X POST -d "$(tok "\"$work/models/tokenizers/a=b/tok.json\"")" "$url/submit")"
# The context options a client may set are listed (#545): any other key is refused, a path or not.
ctx() { echo "{\"capability\":\"text.encode\",\"params\":{\"context\":$1}}"; }
check "an unknown context key: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ctx '{"rpc_servers":"10.0.0.1:50052"}')" "$url/submit")"
check "an unknown _path context key: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ctx '{"photo_maker_path":"/etc/passwd"}')" "$url/submit")"
check "the unknown key is named" 1 "$(curl -s "${auth[@]}" -X POST -d "$(ctx '{"rpc_servers":"x"}')" "$url/submit" | python3 -c 'import json,sys; print(int("rpc_servers" in json.load(sys.stdin)["error"]["message"]))')"
check "a context that is not an object: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ctx '"x"')" "$url/submit")"
check "an allowed switch is accepted" 200 "$(code "${auth[@]}" -X POST -d "$(ctx '{"sage_attn":false}')" "$url/submit")"
# A link under a root that points outside it is outside: by path, through a linked folder, and by handle.
link() { echo "{\"capability\":\"latent.decode\",\"params\":{\"context\":{\"vae_path\":$1}}}"; }
check "a symlink out of the root, by path: 400" 400 "$(code "${auth[@]}" -X POST -d "$(link "\"$work/models/vae/link.safetensors\"")" "$url/submit")"
check "a path through a linked folder: 400" 400 "$(code "${auth[@]}" -X POST -d "$(link "\"$work/models/outdir/stolen.safetensors\"")" "$url/submit")"
check "a symlink out of the root, by handle: 400" 400 "$(code "${auth[@]}" -X POST -d "$(link '{"name":"link.safetensors"}')" "$url/submit")"
check "a file of the root, by path" 200 "$(code "${auth[@]}" -X POST -d "$(link "\"$work/models/vae/small.safetensors\"")" "$url/submit")"
check "unknown job: 404" 404 "$(code "${auth[@]}" -X POST -d '{"job":"99"}' "$url/status")"
check "a result file of no job: 404" 404 "$(code "${auth[@]}" "$url/result/99/0")"
check "shutdown does nothing" "{}" "$(curl -s "${auth[@]}" -X POST -d '{}' "$url/shutdown")"
check "still serving" 200 "$(code "${auth[@]}" -X POST -d '{}' "$url/describe")"

# A handle that is found (the model is not loaded: the job fails, but is accepted).
ok='{"capability":"latent.decode","params":{"context":{"vae_path":{"name":"small.safetensors","size":1000}}},"inputs":{"latent":{"data":"AAAA","format":"latent"}}}'
check "a found handle is accepted" 200 "$(code "${auth[@]}" -X POST -d "$ok" "$url/submit")"

# An input named like a path writes inside the job's folder, never outside it.
evil='{"capability":"latent.decode","params":{"context":{"vae_path":{"name":"small.safetensors","size":1000}}},"inputs":{"../../escaped":{"data":"QUJD","format":"x"},"/abs/key":{"data":"QUJD","format":"x"}}}'
check "an input named like a path is accepted" 200 "$(code "${auth[@]}" -X POST -d "$evil" "$url/submit")"
sleep 1
check "... and writes nothing outside the job folder" none "$(find "$work" -name 'escaped*' -not -path '*/job-*/*' -o -path "$work/abs" | head -1 | grep . || echo none)"

# A chunked upload (upload.h), then a job input that names the blob.
check "describe lists upload" yes "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print("yes" if "upload" in d["operations"] and d["upload"]["chunk_most"] > 0 else "no")' "$describe")"
head -c 3000000 /dev/urandom > "$work/blob.bin"
bsha="$(sha256sum "$work/blob.bin" | cut -d' ' -f1)"
check "upload_begin" receiving "$(curl -s "${auth[@]}" -X POST -d "{\"sha256\":\"$bsha\",\"size\":3000000}" "$url/upload_begin" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])')"
head -c 2000000 "$work/blob.bin" > "$work/blob.1"
tail -c 1000000 "$work/blob.bin" > "$work/blob.2"
check "a chunk without the key: 401" 401 "$(code -X POST --data-binary @"$work/blob.1" "$url/upload_chunk?id=$bsha&offset=0")"
check "upload_chunk" 2000000 "$(curl -s "${auth[@]}" -X POST -H 'Content-Type: application/octet-stream' --data-binary @"$work/blob.1" "$url/upload_chunk?id=$bsha&offset=0" | python3 -c 'import json,sys; print(json.load(sys.stdin)["received"])')"
check "a chunk at the wrong offset: 409" 409 "$(code "${auth[@]}" -X POST -H 'Content-Type: application/octet-stream' --data-binary @"$work/blob.2" "$url/upload_chunk?id=$bsha&offset=5")"
curl -s -o /dev/null "${auth[@]}" -X POST -H 'Content-Type: application/octet-stream' --data-binary @"$work/blob.2" "$url/upload_chunk?id=$bsha&offset=2000000"
check "upload_end" "$bsha" "$(curl -s "${auth[@]}" -X POST -d "{\"id\":\"$bsha\"}" "$url/upload_end" | python3 -c 'import json,sys; print(json.load(sys.stdin)["blob"])')"
check "the blob is in the upload store" yes "$(cmp -s "$work/blob.bin" "$XDG_CACHE_HOME/fugue/helper-uploads/$bsha" && echo yes || echo no)"
check "an input by blob is accepted" 200 "$(code "${auth[@]}" -X POST -d "{\"capability\":\"latent.decode\",\"inputs\":{\"latent\":{\"blob\":\"$bsha\",\"format\":\"latent\"}}}" "$url/submit")"
check "an unknown blob: blob_missing" blob_missing "$(curl -s "${auth[@]}" -X POST -d "{\"capability\":\"latent.decode\",\"inputs\":{\"latent\":{\"blob\":\"$(printf 'f%.0s' {1..64})\"}}}" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"

# Linked jobs (job_refs.h): an input may name another job's output. No model is needed for the refusals and the failure path: the
# producer below fails to run (no model), and its consumer must fail with it, never run.
check "describe lists job_refs and the engine build" "yes" "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); b=d.get("build",{}); print("yes" if "job_refs" in d["operations"] and b.get("fork") and b.get("ggml") and b.get("helper") and b.get("backend") else "no")' "$describe")"
ref() { echo "{\"capability\":\"latent.sample\",\"inputs\":{\"$1\":{\"job\":\"$2\",\"output\":\"$3\"}}}"; }
check "a job that names a job this helper does not have: job_missing" job_missing "$(curl -s "${auth[@]}" -X POST -d "$(ref conditioning 99 conditioning)" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"
check "... as a 400" 400 "$(code "${auth[@]}" -X POST -d "$(ref conditioning 99 conditioning)" "$url/submit")"
check "a sample cannot name its own output file: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ref latent 1 latent)" "$url/submit")"
check "an encode cannot name a stage file: 400" 400 "$(code "${auth[@]}" -X POST -d '{"capability":"text.encode","inputs":{"conditioning":{"job":"1","output":"conditioning"}}}' "$url/submit")"
check "a picture input cannot name a job: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ref image 1 latent)" "$url/submit")"
check "an output that is no stage file: 400" 400 "$(code "${auth[@]}" -X POST -d "$(ref conditioning 1 image)" "$url/submit")"
check "a list of refs: 400" 400 "$(code "${auth[@]}" -X POST -d '{"capability":"latent.sample","inputs":{"conditioning":[{"job":"1","output":"conditioning"}]}}' "$url/submit")"
producer='{"capability":"text.encode","params":{"context":{"vae_path":{"name":"small.safetensors","size":1000}}}}'
pjob="$(curl -s "${auth[@]}" -X POST -d "$producer" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["job"])')"
cjob="$(curl -s "${auth[@]}" -X POST -d "$(ref conditioning "$pjob" conditioning)" "$url/submit" | python3 -c 'import json,sys; d=json.load(sys.stdin); print(d.get("job") or "rejected:" + d["error"]["code"])')"
for _ in $(seq 100); do
  pstate="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$pjob\"}" "$url/status" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])')"
  [[ $pstate == error ]] && break; sleep 0.1
done
check "the producer fails (no model)" error "$pstate"
if [[ $cjob == rejected:* ]]; then # the producer had failed before the consumer came: refused at submit
  check "a consumer of a producer that failed is refused" rejected:input_invalid "$cjob"
else
  for _ in $(seq 100); do
    cstatus="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$cjob\"}" "$url/status")"
    [[ $(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["state"])' "$cstatus") == error ]] && break; sleep 0.1
  done
  check "a consumer of a producer that failed fails with it" upstream_failed "$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["error"]["code"])' "$cstatus")"
fi
late="$(curl -s "${auth[@]}" -X POST -d "$(ref conditioning "$pjob" conditioning)" "$url/submit")"
check "a consumer that comes after the producer failed is refused" input_invalid "$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["error"]["code"])' "$late")"
check "... saying the producer failed" yes "$(python3 -c 'import json,sys; print("yes" if "failed" in json.loads(sys.argv[1])["error"]["message"] else "no")' "$late")"

# A handle with a sha256: the file is taken only if its content hashes to it.
good="$(sha256sum "$work/models/vae/small.safetensors" | cut -d' ' -f1)"
bad="$(printf '%064d' 0)"
withsha() { echo "{\"capability\":\"latent.decode\",\"params\":{\"context\":{\"vae_path\":{\"name\":\"small.safetensors\",\"size\":1000,\"sha256\":\"$1\"}}},\"inputs\":{\"latent\":{\"data\":\"AAAA\",\"format\":\"latent\"}}}"; }
job="$(curl -s "${auth[@]}" -X POST -d "$(withsha "sha256:$bad")" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["job"])')"
for _ in $(seq 50); do
  status="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$job\"}" "$url/status")"
  [[ $(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["state"])' "$status") == error ]] && break; sleep 0.1
done
check "same name, wrong sha256: model_missing" model_missing "$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["error"]["code"])' "$status")"
check "... saying the sha256 differs" yes "$(python3 -c 'import json,sys; print("yes" if "the sha256 differs" in json.loads(sys.argv[1])["error"]["message"] else "no")' "$status")"
check "a malformed sha256: 400" 400 "$(code "${auth[@]}" -X POST -d "$(withsha zz)" "$url/submit")"
check "the right sha256 is accepted (bare hex)" 200 "$(code "${auth[@]}" -X POST -d "$(withsha "$good")" "$url/submit")"
job="$(curl -s "${auth[@]}" -X POST -d "$(withsha "sha256:${good^^}")" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["job"])')"
sleep 0.5
status="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$job\"}" "$url/status")"
check "the right sha256 passes the models stage" no "$(python3 -c 'import json,sys; e=json.loads(sys.argv[1]).get("error"); print("yes" if e and e["code"]=="model_missing" else "no")' "$status")"
check "the hash is kept for a restart" "$good" "$(python3 -c 'import json,sys; print(next(iter(json.load(open(sys.argv[1])).values()))["sha256"])' "$work/state/fugue/model-hashes.json")"

# A text encoder the stage does not read and the host lacks is stood in for (helper/src/stage_reads.h), not refused: a decode, and a sample
# with no reference images, go on to the engine (and fail there on the 1000 zero bytes of the VAE, not with model_missing). A sample with
# reference images (an edit) may read it, so it is refused with model_missing before the engine opens anything.
llm='{"name":"absent-llm.safetensors","size":5000,"sha256":"sha256:'"$bad"'"}'
ref1="$(python3 -c 'import base64, struct, zlib
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 0, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(b"\0\xff")) + chunk(b"IEND", b"")
print(base64.b64encode(png).decode())')"
noencoder() { # capability, extra params, input json -> the job's error code ("none" when it has none)
  local id st
  id="$(curl -s "${auth[@]}" -X POST -d "{\"capability\":\"$1\",\"params\":{\"width\":8,\"height\":8$2,\"context\":{\"vae_path\":{\"name\":\"small.safetensors\",\"size\":1000},\"llm_path\":$llm}},\"inputs\":$3}" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["job"])')"
  for _ in $(seq 50); do
    st="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$id\"}" "$url/status")"
    [[ $(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["state"])' "$st") == error ]] && break; sleep 0.1
  done
  python3 -c 'import json,sys; e=json.loads(sys.argv[1]).get("error"); print(e["code"] if e else "none")' "$st"
}
latent='{"latent":{"data":"AAAA","format":"latent"}}'
check "a decode with no text encoder on the host is not refused for it" no "$([[ $(noencoder latent.decode "" "$latent") == model_missing ]] && echo yes || echo no)"
check "a sample without reference images is not refused for it" no "$([[ $(noencoder latent.sample "" '{"conditioning":{"data":"AAAA","format":"conditioning"}}') == model_missing ]] && echo yes || echo no)"
check "an edit sample with no text encoder on the host: model_missing" model_missing "$(noencoder latent.sample ",\"ref_images\":[{\"data\":\"$ref1\",\"format\":\"png\"}]" '{"conditioning":{"data":"AAAA","format":"conditioning"}}')"

# A mask is read and checked before any model loads: one of another size than the request and one
# that is no image are input_invalid. (A mask on a video model and an inpaint model without its
# picture need a loaded model: helper/README.md, "Moving the pin".)
mask4="$(python3 -c 'import base64, struct, zlib
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 4, 8, 0, 0, 0, 0)) + chunk(b"IDAT", zlib.compress((b"\0" + b"\xff" * 4) * 4)) + chunk(b"IEND", b"")
print(base64.b64encode(png).decode())')"
maskjob() { # base64 mask, request width and height -> the job's error as "code: message"
  local body id st
  body="{\"capability\":\"latent.sample\",\"params\":{\"width\":$2,\"height\":$2,\"context\":{\"vae_path\":{\"name\":\"small.safetensors\",\"size\":1000}}},\"inputs\":{\"mask\":{\"data\":\"$1\",\"format\":\"png\"},\"conditioning\":{\"data\":\"AAAA\",\"format\":\"conditioning\"}}}"
  id="$(curl -s "${auth[@]}" -X POST -d "$body" "$url/submit" | python3 -c 'import json,sys; print(json.load(sys.stdin)["job"])')"
  for _ in $(seq 50); do
    st="$(curl -s "${auth[@]}" -X POST -d "{\"job\":\"$id\"}" "$url/status")"
    [[ $(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["state"])' "$st") == error ]] && break; sleep 0.1
  done
  python3 -c 'import json,sys; e=json.loads(sys.argv[1])["error"]; print(e["code"] + ": " + e["message"])' "$st"
}
check "a mask of another size than the request" "input_invalid: the mask is 4x4, the request 8x8" "$(maskjob "$mask4" 8)"
check "a mask that is no image" input_invalid "$(maskjob QUJD 4 | cut -d: -f1)"
check "... saying so" yes "$(maskjob QUJD 4 | grep -q 'cannot read the mask' && echo yes || echo no)"
# (the job then stops for want of a picture, an error that names the mask too: only the mask's own errors count)
check "a mask of the request's size passes the mask check" no "$(maskjob "$mask4" 4 | grep -Eq 'the mask is|cannot read the mask' && echo yes || echo no)"

# The listing of the models (`models`, read-only): the files under the roots with their sizes, never one that a link leads out
# with, a sha256 only once the hash is known, and hashing on request.
check "describe advertises the models and upload operations" "models upload blob job_refs" "$(python3 -c 'import json,sys; print(" ".join(json.loads(sys.argv[1])["operations"]))' "$describe")"
check "models without the key: 401" 401 "$(code -X POST -d '{}' "$url/models")"
listing="$(curl -s "${auth[@]}" -X POST -d '{}' "$url/models")"
lister() { python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(" ".join(sorted(m["name"] for m in d["models"])))' "$1"; }
check "models lists the model files of the roots and a tokenizer's json" "tokenizers/a=b/tok.json tokenizers/tok.json vae/small.safetensors" "$(lister "$listing")"
check "... not the link out of the root, nor the folder link" no "$(python3 -c 'import sys; print("yes" if "stolen" in sys.argv[1] or "link" in sys.argv[1] or "outdir" in sys.argv[1] else "no")' "$listing")"
check "... with the size and the folder" "1000 vae" "$(python3 -c 'import json,sys; m=[m for m in json.loads(sys.argv[1])["models"] if m["name"]=="vae/small.safetensors"][0]; print(m["size"], m["folder"])' "$listing")"
check "... and the root that holds it (the model library opens its folder over sftp)" "$(cd "$work/models" && pwd)" "$(python3 -c 'import json,sys; print([m for m in json.loads(sys.argv[1])["models"] if m["name"]=="vae/small.safetensors"][0]["root"].rstrip("/"))' "$listing")"
check "... and the sha256 of a file hashed above" "$good" "$(python3 -c 'import json,sys; print([m for m in json.loads(sys.argv[1])["models"] if m["name"]=="vae/small.safetensors"][0]["sha256"])' "$listing")"
mkdir -p "$work/models/diffusion_models"
printf 'not a model but the right extension' > "$work/models/diffusion_models/m.safetensors"
printf 'second' > "$work/models/diffusion_models/n.safetensors"
printf 'a preview' > "$work/models/diffusion_models/preview.png"
touch "$work/models/diffusion_models/put_models_here.txt"
mkdir -p "$work/root2/diffusion_models"
listing="$(curl -s "${auth[@]}" -X POST -d '{"rescan":true}' "$url/models")"
check "no preview or note is listed" "diffusion_models/m.safetensors diffusion_models/n.safetensors tokenizers/a=b/tok.json tokenizers/tok.json vae/small.safetensors" "$(lister "$listing")"
check "... null for a file not hashed" None "$(python3 -c 'import json,sys; print([m for m in json.loads(sys.argv[1])["models"] if m["name"]=="diffusion_models/m.safetensors"][0]["sha256"])' "$listing")"
check "no hashing unless asked" 0 "$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["hash_started"])' "$listing")"
want="$(sha256sum "$work/models/diffusion_models/m.safetensors" | cut -d' ' -f1)"
asked="$(curl -s "${auth[@]}" -X POST -d '{"hash":true,"names":["diffusion_models/m.safetensors"]}' "$url/models")"
check "hash:true with names queues only the named file" "1" "$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d["hash_started"])' "$asked")"
got=None
for _ in $(seq 50); do
  got="$(curl -s "${auth[@]}" -X POST -d '{}' "$url/models" | python3 -c 'import json,sys; print([m for m in json.load(sys.stdin)["models"] if m["name"]=="diffusion_models/m.safetensors"][0]["sha256"])')"
  [[ $got != None ]] && break; sleep 0.1
done
check "... and the hash shows in the next listing" "$want" "$got"
check "... while the other file stays unhashed" None "$(curl -s "${auth[@]}" -X POST -d '{}' "$url/models" | python3 -c 'import json,sys; print([m for m in json.load(sys.stdin)["models"] if m["name"]=="diffusion_models/n.safetensors"][0]["sha256"])')"
check "models with a body that is not an object: 400" 400 "$(code "${auth[@]}" -X POST -d '[1]' "$url/models")"

# `fetch` (README, "Fetching models"): a helper with no --cache fetches nothing; with one it takes a model from a source into the
# cache, checks size and sha256, lists it, and refuses a name outside the cache or a source that is not allowed. The source is a
# server on this machine, named with the test-only --fetch-test-base (a real helper takes https from an allow-list).
check "no --cache: fetch is disabled (400)" 400 "$(code "${auth[@]}" -X POST -d '{}' "$url/fetch")"
check "no --cache: the code" fetch_disabled "$(curl -s "${auth[@]}" -X POST -d '{}' "$url/fetch" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"
check "no --cache: models says so" False "$(curl -s "${auth[@]}" -X POST -d '{}' "$url/models" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("fetch", {"enabled": False})["enabled"])')"
mkdir -p "$work/srv"
head -c 200000 /dev/urandom > "$work/srv/fetched.safetensors"
fsha="$(sha256sum "$work/srv/fetched.safetensors" | cut -d' ' -f1)"
fport=$((24000 + RANDOM % 4000))
(cd "$work/srv" && exec python3 -m http.server "$fport" --bind 127.0.0.1 >/dev/null 2>&1) &
srvpid=$!
cport=$((28000 + RANDOM % 4000))
curl_url="http://127.0.0.1:$cport/fugue/v1"
"$helper" --serve-http --listen 127.0.0.1 --port "$cport" --key-file "$work/key" --models "$work/models" --cache "$work/cache" \
  --fetch-test-base "http://127.0.0.1:$fport" 2>"$work/log2" &
cpid=$!
for _ in $(seq 50); do curl -s -o /dev/null "$curl_url/describe" && break; sleep 0.1; done
check "--cache: describe lists fetch" "models fetch upload blob upload_model job_refs" "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/describe" | python3 -c 'import json,sys; print(" ".join(json.load(sys.stdin)["operations"]))')"
check "--cache: models says it can fetch" True "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/models" | python3 -c 'import json,sys; print(json.load(sys.stdin)["fetch"]["enabled"])')"
check "fetch without the key: 401" 401 "$(code -X POST -d '{}' "$curl_url/fetch")"
fetchbody() { echo "{\"name\":\"$1\",\"source\":\"$2\",\"sha256\":\"$3\",\"size\":$4}"; }
fsrc="http://127.0.0.1:$fport/fetched.safetensors"
check "a name with ..: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody ../x.safetensors "$fsrc" "$fsha" 200000)" "$curl_url/fetch")"
check "an absolute name: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody /tmp/x.safetensors "$fsrc" "$fsha" 200000)" "$curl_url/fetch")"
check "a source that is not allowed: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody vae/x.safetensors http://example.org/x.safetensors "$fsha" 200000)" "$curl_url/fetch")"
check "a file:// source: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody vae/x.safetensors file:///etc/passwd "$fsha" 200000)" "$curl_url/fetch")"
check "a status of no download: 404" 404 "$(code "${auth[@]}" -X POST -d '{"name":"vae/none.safetensors"}' "$curl_url/fetch_status")"
fstate() { curl -s "${auth[@]}" -X POST -d "{\"name\":\"$1\"}" "$curl_url/fetch_status" | python3 -c 'import json,sys; d=json.load(sys.stdin); print(d.get("state") or d["error"]["code"], d.get("error", {}).get("code", ""))'; }
fwait() { local st=""; for _ in $(seq 100); do st="$(fstate "$1")"; case $st in queued*|running*) sleep 0.1;; *) break;; esac; done; echo "$st"; }
check "a fetch with the wrong hash is queued" 200 "$(code "${auth[@]}" -X POST -d "$(fetchbody vae/wrong.safetensors "$fsrc" "$(printf '%064d' 0)" 200000)" "$curl_url/fetch")"
check "... and fails on the hash, leaving nothing" "failed fetch_hash_mismatch none" "$(fwait vae/wrong.safetensors) $(n=0; for f in "$work"/cache/vae/*; do [[ -e $f ]] && n=$((n + 1)); done; ((n)) && echo "$n" || echo none)"
check "a good fetch is queued" 200 "$(code "${auth[@]}" -X POST -d "$(fetchbody vae/fetched.safetensors "$fsrc" "$fsha" 200000)" "$curl_url/fetch")"
check "... and arrives" "done " "$(fwait vae/fetched.safetensors)"
check "... byte for byte" yes "$(cmp -s "$work/srv/fetched.safetensors" "$work/cache/vae/fetched.safetensors" && echo yes || echo no)"
check "... and is listed with its hash" "$fsha" "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/models" | python3 -c 'import json,sys; print([m for m in json.load(sys.stdin)["models"] if m["name"]=="vae/fetched.safetensors"][0]["sha256"])')"
check "the same file at its name again is done at once" "done" "$(curl -s "${auth[@]}" -X POST -d "$(fetchbody vae/fetched.safetensors "$fsrc" "$fsha" 200000)" "$curl_url/fetch" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])')"
check "a pickle file is refused: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody vae/m.pt "$fsrc" "$fsha" 200000)" "$curl_url/fetch")"
check "a name with a control character: 400" 400 "$(code "${auth[@]}" -X POST -d "$(fetchbody 'vae/a\u0001.safetensors' "$fsrc" "$fsha" 200000)" "$curl_url/fetch")"
check "a fetched model is in the manifest only" yes "$(python3 -c 'import json,sys; print("yes" if list(json.load(open(sys.argv[1]))) == ["vae/fetched.safetensors"] else "no")' "$work/cache/.fetched.json")"
# A model upload (#756): the bytes are sent in two chunks into the cache's .parts, never shown in models until upload_end checks
# them; a name outside the cache, a sha that does not match and a name already taken are refused.
head -c 300000 /dev/urandom > "$work/up.safetensors"
usha=$(sha256sum "$work/up.safetensors" | cut -d' ' -f1)
ubody() { printf '{"sha256":"%s","size":%s,"kind":"model","name":"%s"}' "$1" "$2" "$3"; }
ucode() { curl -s "${auth[@]}" -X POST -d "$1" "$curl_url/upload_begin" | python3 -c 'import json,sys; d=json.load(sys.stdin); print(d.get("error",{}).get("code") or d["state"])'; }
check "a model upload outside the cache is refused" 400 "$(code "${auth[@]}" -X POST -d "$(ubody "$usha" 300000 ../escape.safetensors)" "$curl_url/upload_begin")"
check "a model upload with an absolute name is refused" 400 "$(code "${auth[@]}" -X POST -d "$(ubody "$usha" 300000 /tmp/escape.safetensors)" "$curl_url/upload_begin")"
check "a model upload over a name already there is refused" fetch_exists "$(ucode "$(ubody "$usha" 300000 vae/fetched.safetensors)")"
check "a model upload begins" receiving "$(ucode "$(ubody "$usha" 300000 vae/up.safetensors)")"
head -c 100000 "$work/up.safetensors" > "$work/up.1"
tail -c +100001 "$work/up.safetensors" > "$work/up.2"
check "... its first chunk" 100000 "$(curl -s "${auth[@]}" -H 'Content-Type: application/octet-stream' --data-binary @"$work/up.1" "$curl_url/upload_chunk?id=model-$usha&offset=0" | python3 -c 'import json,sys; print(json.load(sys.stdin)["received"])')"
check "... a chunk at the wrong offset: 409" 409 "$(code "${auth[@]}" -H 'Content-Type: application/octet-stream' --data-binary @"$work/up.2" "$curl_url/upload_chunk?id=model-$usha&offset=5")"
check "... not listed while partial" no "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/models" | python3 -c 'import json,sys; print("yes" if any(m["name"]=="vae/up.safetensors" for m in json.load(sys.stdin)["models"]) else "no")')"
check "... its second chunk" 300000 "$(curl -s "${auth[@]}" -H 'Content-Type: application/octet-stream' --data-binary @"$work/up.2" "$curl_url/upload_chunk?id=model-$usha&offset=100000" | python3 -c 'import json,sys; print(json.load(sys.stdin)["received"])')"
check "... ends done" "done" "$(curl -s "${auth[@]}" -X POST -d "{\"id\":\"model-$usha\",\"name\":\"vae/up.safetensors\"}" "$curl_url/upload_end" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])')"
check "... an end asked again answers done" "done" "$(curl -s "${auth[@]}" -X POST -d "{\"id\":\"model-$usha\",\"name\":\"vae/up.safetensors\"}" "$curl_url/upload_end" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])')"
check "... but not for another name: 404" 404 "$(code "${auth[@]}" -X POST -d "{\"id\":\"model-$usha\",\"name\":\"vae/other.safetensors\"}" "$curl_url/upload_end")"
check "... byte for byte in the cache" yes "$(cmp -s "$work/up.safetensors" "$work/cache/vae/up.safetensors" && echo yes || echo no)"
check "... and listed with its hash" "$usha" "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/models" | python3 -c 'import json,sys; print([m for m in json.load(sys.stdin)["models"] if m["name"]=="vae/up.safetensors"][0]["sha256"])')"
check "the same content at its name again is done at once" "done" "$(ucode "$(ubody "$usha" 300000 vae/up.safetensors)")"
bad=$(printf '%064d' 0)
check "a model upload whose bytes do not match its sha" upload_hash_mismatch "$(ucode "$(ubody "$bad" 1000 vae/bad.safetensors)" >/dev/null; head -c 1000 /dev/zero | curl -s "${auth[@]}" -H 'Content-Type: application/octet-stream' --data-binary @- "$curl_url/upload_chunk?id=model-$bad&offset=0" >/dev/null; curl -s "${auth[@]}" -X POST -d "{\"id\":\"model-$bad\"}" "$curl_url/upload_end" | python3 -c 'import json,sys; print(json.load(sys.stdin)["error"]["code"])')"
check "... leaves no file and no part" "no 0" "$( [[ -e $work/cache/vae/bad.safetensors ]] && echo yes || echo no) $(n=0; for f in "$work/cache/.parts/up-$bad"*; do [[ -e $f ]] && n=$((n + 1)); done; echo "$n")"
# Startup refusals: a cache that is or holds a models folder (its eviction could remove the person's files), a test base that is not
# loopback, a --fetch-hosts that is an IP address or a single label.
refused() { if "$helper" --serve-http --listen 127.0.0.1 --port $((20000 + RANDOM % 4000)) --key-file "$work/key" "$@" 2>/dev/null; then echo started; else echo refused; fi; }
check "a cache equal to a models folder is refused" refused "$(timeout 5 bash -c "$(declare -f refused); helper='$helper'; work='$work'; refused --models '$work/models' --cache '$work/models'")"
check "a cache holding a models folder is refused" refused "$(timeout 5 bash -c "$(declare -f refused); helper='$helper'; work='$work'; refused --models '$work/models' --cache '$work'")"
check "a test base that is not loopback is refused" refused "$(timeout 5 bash -c "$(declare -f refused); helper='$helper'; work='$work'; refused --models '$work/models' --cache '$work/c2' --fetch-test-base http://example.org:80")"
check "--fetch-hosts with an IP address is refused" refused "$(timeout 5 bash -c "$(declare -f refused); helper='$helper'; work='$work'; refused --models '$work/models' --cache '$work/c2' --fetch-hosts 10.0.0.1")"
check "--fetch-hosts with a single label is refused" refused "$(timeout 5 bash -c "$(declare -f refused); helper='$helper'; work='$work'; refused --models '$work/models' --cache '$work/c2' --fetch-hosts nas")"
check "the status lists the cache" yes "$(curl -s "${auth[@]}" -X POST -d '{}' "$curl_url/fetch_status" | python3 -c 'import json,sys; d=json.load(sys.stdin); print("yes" if d["cache"]["enabled"] and d["fetches"] else "no")')"
kill "$cpid" "$srvpid" 2>/dev/null || true

if ((failures == 0)); then echo "all passed"; else echo "$failures failed"; exit 1; fi
