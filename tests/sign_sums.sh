#!/usr/bin/env bash
# packaging/sign-sums.sh with test keys made in a scratch folder (never the release key): it signs, the signature verifies with the
# public key it is told to trust, and a missing secret or one that is not that key fails without writing a signature.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
script="$root/packaging/sign-sums.sh"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
openssl genpkey -algorithm ed25519 -out "$work/test-key.pem" 2>/dev/null
openssl pkey -in "$work/test-key.pem" -pubout -out "$work/test-public.pem"
openssl genpkey -algorithm ed25519 -out "$work/other-key.pem" 2>/dev/null
printf '%064d  fugue-helper-cpu-x86_64-linux.tar.zst\n' 0 > "$work/SHA256SUMS"

# 1: signed, base64 of 64 bytes, verifies
FUGUE_RELEASE_PUBLIC_KEY="$work/test-public.pem" FUGUE_RELEASE_SIGNING_KEY="$(cat "$work/test-key.pem")" "$script" "$work/SHA256SUMS" v1.2.3 >"$work/out" || fail "a good key was refused"
base64 -d "$work/SHA256SUMS.sig" > "$work/raw" || fail "the .sig is not base64"
[[ $(stat -c %s "$work/raw") == 64 ]] || fail "the signature is not 64 bytes"
{ printf 'v1.2.3\n'; cat "$work/SHA256SUMS"; } > "$work/message"
openssl pkeyutl -verify -rawin -pubin -inkey "$work/test-public.pem" -in "$work/message" -sigfile "$work/raw" >/dev/null || fail "the signature does not verify over the tag and the file"
openssl pkeyutl -verify -rawin -pubin -inkey "$work/test-public.pem" -in "$work/SHA256SUMS" -sigfile "$work/raw" >/dev/null 2>&1 && fail "the signature is not bound to the tag"
grep -q 'BEGIN\|PRIVATE' "$work/out" && fail "the output shows the key"

# 2: another key than the trusted one: refused, no .sig
rm -f "$work/SHA256SUMS.sig"
rc=0; FUGUE_RELEASE_PUBLIC_KEY="$work/test-public.pem" FUGUE_RELEASE_SIGNING_KEY="$(cat "$work/other-key.pem")" "$script" "$work/SHA256SUMS" v1.2.3 >/dev/null 2>"$work/err" || rc=$?
[[ $rc != 0 ]] || fail "a key Fugue does not trust signed"
[[ ! -e $work/SHA256SUMS.sig ]] || fail "a signature was written with the wrong key"
grep -q 'not the key Fugue trusts' "$work/err" || fail "the wrong key is not named"

# 3: no secret (a pull request): refused
rc=0; FUGUE_RELEASE_SIGNING_KEY='' "$script" "$work/SHA256SUMS" v1.2.3 >/dev/null 2>&1 || rc=$?
[[ $rc != 0 ]] || fail "signed with no key"

# 3b: no tag, or a tag that is not a name: refused
rc=0; FUGUE_RELEASE_PUBLIC_KEY="$work/test-public.pem" FUGUE_RELEASE_SIGNING_KEY="$(cat "$work/test-key.pem")" "$script" "$work/SHA256SUMS" >/dev/null 2>&1 || rc=$?
[[ $rc != 0 ]] || fail "signed with no tag"
rc=0; FUGUE_RELEASE_PUBLIC_KEY="$work/test-public.pem" FUGUE_RELEASE_SIGNING_KEY="$(cat "$work/test-key.pem")" "$script" "$work/SHA256SUMS" 'v1 x' >/dev/null 2>&1 || rc=$?
[[ $rc != 0 ]] || fail "signed with no key"

# 4: the committed public key is an Ed25519 key
openssl pkey -pubin -in "$root/packaging/release-signing-public.pem" -noout -text | grep -q ED25519 || fail "packaging/release-signing-public.pem is not an Ed25519 public key"
echo "sign_sums: ok"
