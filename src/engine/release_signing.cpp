#include "engine/release_signing.h"

#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <cstring>
#include <memory>

#include "engine/third_party/monocypher/monocypher-ed25519.h"

namespace fugue {

namespace {

constexpr qint64 kMostBytes = 1 << 20; // SHA256SUMS, its signature and the manifest are a few hundred bytes

Error unverified(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("release_unverified"), message, hint); }

QString hintToBuild() { return QStringLiteral("Nothing was installed. Use --build to build the helper on the host from this checkout."); }

// https; for tests, http to a loopback address and file://.
bool allowedBase(const QUrl &url) {
    if (url.scheme() == QLatin1String("https") || url.scheme() == QLatin1String("file"))
        return true;
    if (url.scheme() != QLatin1String("http"))
        return false;
    const QString host = url.host();
    return host == QLatin1String("localhost") || QHostAddress(host).isLoopback();
}

// One GET, blocking. `missing` is set for a 404 (or a file that is not there), so a release without a signature says so plainly.
QByteArray fetch(QNetworkAccessManager &network, const QUrl &url, const std::function<bool()> &cancelled, QString *problem, bool *missing) {
    *missing = false;
    if (url.isLocalFile()) {
        QFile file(url.toLocalFile());
        if (!file.open(QIODevice::ReadOnly)) {
            *missing = !file.exists();
            *problem = file.errorString();
            return {};
        }
        const QByteArray bytes = file.read(kMostBytes + 1);
        if (bytes.size() > kMostBytes)
            *problem = QStringLiteral("it is larger than 1 MB");
        return bytes.size() > kMostBytes ? QByteArray() : bytes;
    }
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(60000);
    std::unique_ptr<QNetworkReply> reply(network.get(request));
    QByteArray bytes;
    QEventLoop loop;
    QObject::connect(reply.get(), &QNetworkReply::readyRead, &loop, [&] {
        bytes += reply->readAll();
        if (bytes.size() > kMostBytes)
            reply->abort();
    });
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer poll;
    if (cancelled) {
        QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
            if (cancelled())
                reply->abort();
        });
        poll.start(100);
    }
    if (!reply->isFinished())
        loop.exec();
    bytes += reply->readAll();
    if (bytes.size() > kMostBytes) {
        *problem = QStringLiteral("it is larger than 1 MB");
        return {};
    }
    if (reply->error() != QNetworkReply::NoError) {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        *missing = status == 404 || reply->error() == QNetworkReply::ContentNotFoundError;
        *problem = cancelled && cancelled() ? QStringLiteral("stopped") : reply->errorString();
        return {};
    }
    // A redirect that would have left https ends in an error above; the final URL is checked once more.
    if (url.scheme() == QLatin1String("https") && reply->url().scheme() != QLatin1String("https")) {
        *problem = QStringLiteral("it was redirected off https");
        return {};
    }
    return bytes;
}

} // namespace

std::optional<std::array<unsigned char, 32>> ed25519PublicKeyFromPem(const QByteArray &pem) {
    static const QByteArray begin("-----BEGIN PUBLIC KEY-----"), end("-----END PUBLIC KEY-----");
    // SubjectPublicKeyInfo { AlgorithmIdentifier { OID 1.3.101.112 (id-Ed25519), no parameters }, BIT STRING of the 32 bytes }.
    static const unsigned char header[12] = {0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
    const QByteArray text = pem.trimmed();
    if (!text.startsWith(begin) || !text.endsWith(end) || text.size() < begin.size() + end.size())
        return std::nullopt;
    QByteArray body = text.mid(begin.size(), text.size() - begin.size() - end.size());
    body.removeIf([](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; });
    const auto der = QByteArray::fromBase64Encoding(body, QByteArray::AbortOnBase64DecodingErrors);
    if (!der || der.decoded.size() != int(sizeof header) + 32 || std::memcmp(der.decoded.constData(), header, sizeof header) != 0)
        return std::nullopt;
    std::array<unsigned char, 32> key{};
    std::memcpy(key.data(), der.decoded.constData() + sizeof header, key.size());
    return key;
}

bool verifyEd25519(const std::array<unsigned char, 32> &publicKey, const QByteArray &signature, const QByteArray &message) {
    if (signature.size() != 64)
        return false;
    return crypto_ed25519_check(reinterpret_cast<const uint8_t *>(signature.constData()), publicKey.data(), reinterpret_cast<const uint8_t *>(message.constData()),
                                size_t(message.size())) == 0;
}

QByteArray releasePublicKeyPem() {
    QFile file(QStringLiteral(":/fugue/release-signing-public.pem"));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QString releaseDownloadBase(const QString &tag) {
    // $FUGUE_RELEASE_DOWNLOADS replaces GitHub's folder (a test's fake, a mirror). The signature is still checked with the key
    // compiled in, so a mirror can serve nothing this Fugue would install unless the release's own signed files are there.
    const QString mirror = qEnvironmentVariable("FUGUE_RELEASE_DOWNLOADS");
    return (mirror.isEmpty() ? QStringLiteral("https://github.com/bmaltais/fugue/releases/download") : mirror) + QLatin1Char('/') + tag;
}

Result<QMap<QString, QString>> parseSha256Sums(const QByteArray &text) {
    static const QRegularExpression line(QStringLiteral("^([0-9a-f]{64}) [ *]([A-Za-z0-9._+-]+)$"));
    QMap<QString, QString> sums;
    int number = 0;
    for (const QByteArray &raw : text.split('\n')) {
        ++number;
        if (raw.isEmpty())
            continue;
        const QRegularExpressionMatch match = line.match(QString::fromLatin1(raw));
        if (!match.hasMatch() || raw.contains('\r'))
            return Result<QMap<QString, QString>>(unverified(QStringLiteral("Line %1 of SHA256SUMS is not \"<sha256>  <file name>\".").arg(number)));
        const QString name = match.captured(2);
        if (name == QLatin1String(".") || name == QLatin1String("..") || sums.contains(name))
            return Result<QMap<QString, QString>>(unverified(QStringLiteral("SHA256SUMS names %1 twice, or names no file.").arg(name)));
        sums.insert(name, match.captured(1));
    }
    if (sums.isEmpty())
        return Result<QMap<QString, QString>>(unverified(QStringLiteral("SHA256SUMS lists no file.")));
    return sums;
}

Result<QMap<QString, QString>> verifySignedSums(const QByteArray &sums, const QByteArray &signature, const QByteArray &publicKeyPem, const QString &tag) {
    const QByteArray trimmed = signature.trimmed();
    const auto decoded = QByteArray::fromBase64Encoding(trimmed, QByteArray::AbortOnBase64DecodingErrors);
    if (trimmed.isEmpty())
        return Result<QMap<QString, QString>>(unverified(QStringLiteral("SHA256SUMS.sig is empty."), hintToBuild()));
    if (!decoded || decoded.decoded.size() != 64)
        return Result<QMap<QString, QString>>(unverified(QStringLiteral("SHA256SUMS.sig is not an Ed25519 signature (the base64 of 64 bytes)."), hintToBuild()));
    const std::optional<std::array<unsigned char, 32>> key = ed25519PublicKeyFromPem(publicKeyPem);
    if (!key)
        return Result<QMap<QString, QString>>(unverified(QStringLiteral("This Fugue build carries no Ed25519 release signing key, so it cannot check a download."), hintToBuild()));
    // What was signed: the tag the set belongs to, a newline, the file.
    const bool good = verifyEd25519(*key, decoded.decoded, tag.toUtf8() + '\n' + sums);
    if (!good)
        return Result<QMap<QString, QString>>(unverified(QStringLiteral("The signature of SHA256SUMS does not verify with this Fugue's release key as the files of %1: they were changed, belong to another release, or were signed with another key.").arg(tag),
                                                         hintToBuild()));
    return parseSha256Sums(sums);
}

Result<HelperMainManifest> parseHelperMainManifest(const QByteArray &bytes) {
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    static const QRegularExpression commit(QStringLiteral("^[0-9a-f]{40}$"));
    const QJsonObject object = document.object();
    HelperMainManifest manifest;
    manifest.commit = object.value("commit").toString();
    manifest.fork = object.value("fork").toString();
    manifest.ggml = object.value("ggml").toString();
    manifest.date = object.value("date").toString();
    if (error.error != QJsonParseError::NoError || !document.isObject() || !commit.match(manifest.commit).hasMatch() || !commit.match(manifest.fork).hasMatch() ||
        !commit.match(manifest.ggml).hasMatch())
        return Result<HelperMainManifest>(unverified(QStringLiteral("helper-main.json does not hold the commit, fork and ggml of the build as 40 hex digits each.")));
    return manifest;
}

Result<SignedRelease> fetchSignedRelease(const QString &base, const QString &tag, const QString &label, bool withManifest, const QByteArray &publicKeyPem,
                                         const std::function<bool()> &cancelled) {
    const QUrl baseUrl(base);
    if (!baseUrl.isValid() || !allowedBase(baseUrl))
        return Result<SignedRelease>(makeError(QStringLiteral("usage"), QStringLiteral("%1 is not an https address to download a release from.").arg(base)));
    QNetworkAccessManager network;
    const auto get = [&](const QString &name, Result<QByteArray> *out) {
        QString problem;
        bool missing = false;
        const QByteArray bytes = fetch(network, QUrl(base + QLatin1Char('/') + name), cancelled, &problem, &missing);
        if (!problem.isEmpty()) {
            *out = missing ? Result<QByteArray>(unverified(QStringLiteral("The %1 has no %2, so its helper cannot be checked.").arg(label, name), hintToBuild()))
                           : Result<QByteArray>(makeError(QStringLiteral("download_failed"), QStringLiteral("%1 of the %2 could not be downloaded: %3").arg(name, label, problem)));
            return false;
        }
        *out = bytes;
        return true;
    };
    Result<QByteArray> sums{QByteArray()}, signature{QByteArray()}, manifestBytes{QByteArray()};
    if (!get(QStringLiteral("SHA256SUMS"), &sums))
        return Result<SignedRelease>(sums.errors());
    if (!get(QStringLiteral("SHA256SUMS.sig"), &signature))
        return Result<SignedRelease>(signature.errors());
    const Result<QMap<QString, QString>> verified = verifySignedSums(sums.value(), signature.value(), publicKeyPem, tag);
    if (!verified)
        return Result<SignedRelease>(verified.errors());
    SignedRelease release;
    release.base = base;
    release.label = label;
    release.sha256 = verified.value();
    if (withManifest) {
        const QString name = QStringLiteral("helper-main.json");
        const QString expected = release.sha256.value(name);
        if (expected.isEmpty())
            return Result<SignedRelease>(unverified(QStringLiteral("The signed SHA256SUMS of the %1 does not list helper-main.json.").arg(label), hintToBuild()));
        if (!get(name, &manifestBytes))
            return Result<SignedRelease>(manifestBytes.errors());
        if (QString::fromLatin1(QCryptographicHash::hash(manifestBytes.value(), QCryptographicHash::Sha256).toHex()) != expected)
            return Result<SignedRelease>(unverified(QStringLiteral("helper-main.json is not the file the signed SHA256SUMS lists (its sha256 differs)."), hintToBuild()));
        const Result<HelperMainManifest> manifest = parseHelperMainManifest(manifestBytes.value());
        if (!manifest)
            return Result<SignedRelease>(manifest.errors());
        release.main = manifest.value();
    }
    return release;
}

} // namespace fugue
