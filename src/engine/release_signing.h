#pragma once

// Signed helper downloads (spec 8.7, docs/release.md). A release (a v* tag) and the rolling `helper-main` pre-release each hold a
// SHA256SUMS and SHA256SUMS.sig: the base64 of a raw Ed25519 signature over "<tag>\n" and then the exact bytes of SHA256SUMS (the
// tag binds the set to its release: a helper-main set served as a release, or an older set under another tag, fails), made in CI with the key
// whose public half is packaging/release-signing-public.pem, compiled into this build. Fugue downloads both here, verifies the
// signature (Ed25519 of RFC 8032, with the vendored Monocypher: src/engine/third_party/), and only then trusts the sha256 lines; the host checks the tarball it downloads against the
// line of its asset. An asset swapped on GitHub, or a SHA256SUMS edited without the key, is refused.

#include <QByteArray>
#include <QMap>
#include <QString>

#include <array>
#include <functional>
#include <optional>

#include "engine/result.h"

namespace fugue {

// The PEM public key this build trusts (packaging/release-signing-public.pem, a Qt resource of the engine).
QByteArray releasePublicKeyPem();

// The 32 bytes of the Ed25519 public key in a PEM "PUBLIC KEY" (what `openssl pkey -pubout` writes): only the 44-byte
// SubjectPublicKeyInfo of id-Ed25519 (RFC 8410: 30 2a 30 05 06 03 2b 65 70 03 21 00, then the key), in one PEM block with nothing
// around it but whitespace. Anything else (another algorithm, parameters, a private key, a second block) is nullopt.
std::optional<std::array<unsigned char, 32>> ed25519PublicKeyFromPem(const QByteArray &pem);

// RFC 8032 Ed25519 (SHA-512, not Monocypher's default BLAKE2b EdDSA): true when `signature` (64 raw bytes) is `publicKey`'s over
// exactly `message`. What verifySignedSums checks with.
bool verifyEd25519(const std::array<unsigned char, 32> &publicKey, const QByteArray &signature, const QByteArray &message);

// sha256sum's output: `<64 hex>  <name>` (or ` *<name>`), one per line. A name with a slash, a repeated name, or a line that is not
// that shape fails the whole file: a signed file that does not parse is not half trusted.
Result<QMap<QString, QString>> parseSha256Sums(const QByteArray &text);

// Checks `signature` (SHA256SUMS.sig: base64 of 64 raw bytes, whitespace allowed around it) over "<tag>\n" + exactly `sums` with the
// PEM public key, `tag` the release Fugue expects (v0.1.0, helper-main), then parses `sums`. Errors are `release_unverified`: a missing or malformed signature, a key that is not Ed25519, a signature
// that does not verify (a changed file or another key).
Result<QMap<QString, QString>> verifySignedSums(const QByteArray &sums, const QByteArray &signature, const QByteArray &publicKeyPem, const QString &tag);

// helper-main.json, the rolling build's record: the commit it was built from, the engine fork and ggml pins of that commit, the date.
struct HelperMainManifest {
    QString commit;
    QString fork;
    QString ggml;
    QString date;
};
Result<HelperMainManifest> parseHelperMainManifest(const QByteArray &bytes);

// The tag of the rolling build, and a release's download base: https://github.com/bmaltais/fugue/releases/download/<tag>, or
// $FUGUE_RELEASE_DOWNLOADS/<tag> when it is set (a test's fake; what is downloaded is verified the same way).
inline constexpr const char *kHelperMainTag = "helper-main";
QString releaseDownloadBase(const QString &tag);

// A release's verified checksums (and, for helper-main, its manifest, whose bytes match its signed line).
struct SignedRelease {
    QString base;
    QString label;                       // "release v0.1.0", "helper-main (abc1234)"
    QMap<QString, QString> sha256;       // asset name -> sha256, from the verified SHA256SUMS
    std::optional<HelperMainManifest> main;
};

// Downloads <base>/SHA256SUMS and <base>/SHA256SUMS.sig (and <base>/helper-main.json with `withManifest`), here, and verifies them as
// the set of `tag`.
// `base` is https (a redirect may not leave https), or, for tests, http to a loopback address or file://. Blocking: it runs its own
// event loop, so it works on any thread. `cancelled` is polled. Errors: `release_unverified` (no signature, a bad one, a manifest
// that does not match its line) and `download_failed` (a file that cannot be fetched).
Result<SignedRelease> fetchSignedRelease(const QString &base, const QString &tag, const QString &label, bool withManifest,
                                         const QByteArray &publicKeyPem = releasePublicKeyPem(), const std::function<bool()> &cancelled = {});

} // namespace fugue
