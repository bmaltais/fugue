#!/bin/bash
# Signs a SHA256SUMS for Fugue's helper downloads (docs/release.md): writes <file>.sig, the base64 of the raw Ed25519 signature
# over "<tag>\n" followed by the file's exact bytes, the format engine/release_signing.cpp verifies. The tag (v0.1.0, helper-main)
# binds the set to its release: a helper-main set served as a release, or an older set under another tag, does not verify. The private key (PEM) comes in the environment
# variable FUGUE_RELEASE_SIGNING_KEY (the repo secret); it is written to a 0600 file in a 0700 folder, used once and removed,
# and never printed. The signature is then checked with the public key committed in packaging/release-signing-public.pem (or
# FUGUE_RELEASE_PUBLIC_KEY, for the test), so a secret that is not the key Fugue trusts fails here instead of on every host.
#
#   FUGUE_RELEASE_SIGNING_KEY=... packaging/sign-sums.sh dist/SHA256SUMS v0.1.0
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
sums=${1:?usage: sign-sums.sh <SHA256SUMS> <tag>}
tag=${2:?usage: sign-sums.sh <SHA256SUMS> <tag>}
public=${FUGUE_RELEASE_PUBLIC_KEY:-$here/release-signing-public.pem}
die() { echo "sign-sums: $*" >&2; exit 1; }
[[ -s $sums ]] || die "$sums is missing or empty"
[[ $tag =~ ^[A-Za-z0-9._-]+$ ]] || die "\"$tag\" is not a tag name"
[[ -n ${FUGUE_RELEASE_SIGNING_KEY:-} ]] || die "FUGUE_RELEASE_SIGNING_KEY is not set (the repo secret; a pull request never has it)"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
chmod 700 "$work"
(umask 077 && printf '%s\n' "$FUGUE_RELEASE_SIGNING_KEY" > "$work/key.pem")
{ printf '%s\n' "$tag"; cat "$sums"; } > "$work/message"
openssl pkeyutl -sign -rawin -inkey "$work/key.pem" -in "$work/message" -out "$work/sig" || die "openssl could not sign with the key (is it an Ed25519 PEM key?)"
rm -f "$work/key.pem"
[[ $(stat -c %s "$work/sig") == 64 ]] || die "the signature is not 64 bytes: the key is not Ed25519"
openssl pkeyutl -verify -rawin -pubin -inkey "$public" -in "$work/message" -sigfile "$work/sig" >/dev/null ||
  die "the signature does not verify with $public: the secret is not the key Fugue trusts"
base64 -w0 "$work/sig" > "$sums.sig"
echo >> "$sums.sig"
echo "sign-sums: signed $sums ($(wc -l < "$sums") lines) for $tag -> $sums.sig"
