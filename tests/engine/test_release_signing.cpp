// Signed helper downloads (engine/release_signing.h): the Ed25519 check of SHA256SUMS.sig, the parse of SHA256SUMS and helper-main.json,
// and the fetch from a fake GitHub on loopback. Keys are test keys made in a scratch folder and signed with packaging/sign-sums.sh, the
// script CI runs; the release key is never used.

#include <QTemporaryDir>
#include <QtTest>

#include "engine/release_signing.h"
#include "pairing_fakes.h"

using namespace fugue;
using fugue_test::FakeGitHub;
using fugue_test::TestSigner;
using fugue_test::sumLine;

namespace {
const QString kTag = QStringLiteral("v1.2.3");
}

class TestReleaseSigning : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    std::unique_ptr<TestSigner> m_signer, m_other;
    QByteArray m_sums;

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        m_signer = std::make_unique<TestSigner>(m_dir.path(), QStringLiteral("test"));
        m_other = std::make_unique<TestSigner>(m_dir.path(), QStringLiteral("other"));
        QVERIFY(m_signer->publicPem().contains("BEGIN PUBLIC KEY"));
        m_sums = sumLine("cpu", QStringLiteral("fugue-helper-cpu-x86_64-linux.tar.zst")) + sumLine("cuda", QStringLiteral("fugue-helper-cuda-aarch64-linux.tar.zst"));
    }

    void aGoodSignatureGivesTheChecksums() {
        const QByteArray signature = m_signer->sign(m_sums, kTag);
        QVERIFY(!signature.isEmpty());
        const Result<QMap<QString, QString>> verified = verifySignedSums(m_sums, signature, m_signer->publicPem(), kTag);
        QVERIFY2(verified.ok(), qPrintable(verified.error().message));
        QCOMPARE(verified.value().size(), 2);
        QCOMPARE(verified.value().value(QStringLiteral("fugue-helper-cpu-x86_64-linux.tar.zst")), QString::fromLatin1(sumLine("cpu", {}).left(64)));
    }

    void aChangedFileABadSignatureAndAnotherKeyAreRefused() {
        const QByteArray signature = m_signer->sign(m_sums, kTag);
        // One byte of the file changed (a swapped asset's line).
        QByteArray changed = m_sums;
        changed[3] = changed[3] == 'a' ? 'b' : 'a';
        Result<QMap<QString, QString>> verified = verifySignedSums(changed, signature, m_signer->publicPem(), kTag);
        QVERIFY(!verified.ok());
        QCOMPARE(verified.error().code, QStringLiteral("release_unverified"));
        QVERIFY(verified.error().message.contains(QStringLiteral("does not verify")));
        QVERIFY(verified.error().hint.contains(QStringLiteral("--build")));
        // A bit of the signature flipped.
        QByteArray raw = QByteArray::fromBase64(signature.trimmed());
        raw[10] = char(raw[10] ^ 1);
        QVERIFY(!verifySignedSums(m_sums, raw.toBase64(), m_signer->publicPem(), kTag).ok());
        // Signed with a key this Fugue does not trust.
        verified = verifySignedSums(m_sums, m_other->sign(m_sums, kTag), m_signer->publicPem(), kTag);
        QVERIFY(!verified.ok());
        QVERIFY(verified.error().message.contains(QStringLiteral("another key")));
    }

    // The tag is part of what is signed: a helper-main set served as a release, or a set of another release, does not verify.
    void aSetOfAnotherTagIsRefused() {
        const QByteArray mainSignature = m_signer->sign(m_sums, QStringLiteral("helper-main"));
        QVERIFY(verifySignedSums(m_sums, mainSignature, m_signer->publicPem(), QStringLiteral("helper-main")).ok());
        Result<QMap<QString, QString>> verified = verifySignedSums(m_sums, mainSignature, m_signer->publicPem(), QStringLiteral("v1.2.3"));
        QVERIFY(!verified.ok());
        QVERIFY2(verified.error().message.contains(QStringLiteral("as the files of v1.2.3")), qPrintable(verified.error().message));
        QVERIFY(!verifySignedSums(m_sums, m_signer->sign(m_sums, QStringLiteral("v1.2.2")), m_signer->publicPem(), QStringLiteral("v1.2.3")).ok());
        // A tag holds no newline (sign-sums.sh refuses one), so where the tag ends in the signed message is never ambiguous.
        QVERIFY(m_signer->sign(m_sums, QStringLiteral("v1\nx")).isEmpty());
    }

    void aMissingOrMalformedSignatureOrKeyIsRefused() {
        QCOMPARE(verifySignedSums(m_sums, "", m_signer->publicPem(), kTag).error().code, QStringLiteral("release_unverified"));
        QVERIFY(verifySignedSums(m_sums, "\n", m_signer->publicPem(), kTag).error().message.contains(QStringLiteral("empty")));
        QVERIFY(verifySignedSums(m_sums, "not base64!", m_signer->publicPem(), kTag).error().message.contains(QStringLiteral("64 bytes")));
        QVERIFY(verifySignedSums(m_sums, QByteArray(32, 'x').toBase64(), m_signer->publicPem(), kTag).error().message.contains(QStringLiteral("64 bytes")));
        // No key, or a key that is not Ed25519 (a placeholder): nothing is trusted.
        QVERIFY(verifySignedSums(m_sums, m_signer->sign(m_sums, kTag), "# placeholder", kTag).error().message.contains(QStringLiteral("no Ed25519")));
    }

    void theCompiledInKeyIsTheRepositorysEd25519Key() {
        const QByteArray pem = releasePublicKeyPem();
        QCOMPARE(pem, fugue_test::readAll(fugue_test::sourceDir() + QStringLiteral("/packaging/release-signing-public.pem")));
        // A test signature does not verify with it (and the key loads: the message is the signature's, not "no key").
        const Result<QMap<QString, QString>> verified = verifySignedSums(m_sums, m_signer->sign(m_sums, kTag), pem, kTag);
        QVERIFY(!verified.ok());
        QVERIFY2(verified.error().message.contains(QStringLiteral("does not verify")), qPrintable(verified.error().message));
    }

    void sumsMustParseWhole() {
        QVERIFY(parseSha256Sums(m_sums).ok());
        QVERIFY(parseSha256Sums(QByteArray(64, 'a') + " *binary-mode.tar.zst\n").ok());
        QVERIFY(!parseSha256Sums(QByteArray(64, 'a') + "  dir/name\n").ok());          // a path
        QVERIFY(!parseSha256Sums(QByteArray(63, 'a') + "  short\n").ok());             // not a sha256
        QVERIFY(!parseSha256Sums(m_sums + m_sums).ok());                               // a name twice
        QVERIFY(!parseSha256Sums(m_sums + "garbage\n").ok());                          // one bad line fails the file
        QVERIFY(!parseSha256Sums("").ok());
    }

    void aManifestNeedsItsThreeCommits() {
        const QByteArray good = fugue_test::manifestJson(QString(40, QLatin1Char('c')), QString(40, QLatin1Char('f')), QString(40, QLatin1Char('9')));
        const Result<HelperMainManifest> manifest = parseHelperMainManifest(good);
        QVERIFY(manifest.ok());
        QCOMPARE(manifest.value().fork, QString(40, QLatin1Char('f')));
        QVERIFY(!parseHelperMainManifest(fugue_test::manifestJson(QStringLiteral("abc"), QString(40, QLatin1Char('f')), QString(40, QLatin1Char('9')))).ok());
        QVERIFY(!parseHelperMainManifest("not json").ok());
    }

    // The fetch: from loopback http, the manifest checked against its signed line, every failure named.
    void fetchVerifiesAFakeRelease() {
        FakeGitHub github;
        const QByteArray manifest = fugue_test::manifestJson(QString(40, QLatin1Char('c')), QString(40, QLatin1Char('f')), QString(40, QLatin1Char('9')));
        const QByteArray sums = m_sums + sumLine(manifest, QStringLiteral("helper-main.json"));
        github.put(QStringLiteral("helper-main"), QStringLiteral("SHA256SUMS"), sums);
        github.put(QStringLiteral("helper-main"), QStringLiteral("SHA256SUMS.sig"), m_signer->sign(sums, QStringLiteral("helper-main")));
        github.put(QStringLiteral("helper-main"), QStringLiteral("helper-main.json"), manifest);
        Result<SignedRelease> fetched = fetchSignedRelease(github.base(QStringLiteral("helper-main")), QStringLiteral("helper-main"), QStringLiteral("helper-main pre-release"), true, m_signer->publicPem());
        QVERIFY2(fetched.ok(), qPrintable(fetched.error().message));
        QCOMPARE(fetched.value().sha256.size(), 3);
        QVERIFY(fetched.value().main.has_value());
        QCOMPARE(fetched.value().main->commit, QString(40, QLatin1Char('c')));
        // Wrong key.
        QCOMPARE(fetchSignedRelease(github.base(QStringLiteral("helper-main")), QStringLiteral("helper-main"), QStringLiteral("x"), true, m_other->publicPem()).error().code, QStringLiteral("release_unverified"));
        // A manifest swapped after signing.
        github.put(QStringLiteral("helper-main"), QStringLiteral("helper-main.json"), manifest + " ");
        fetched = fetchSignedRelease(github.base(QStringLiteral("helper-main")), QStringLiteral("helper-main"), QStringLiteral("x"), true, m_signer->publicPem());
        QVERIFY(!fetched.ok());
        QVERIFY(fetched.error().message.contains(QStringLiteral("sha256 differs")));
        // No signature on the release at all.
        github.remove(QStringLiteral("helper-main"), QStringLiteral("SHA256SUMS.sig"));
        fetched = fetchSignedRelease(github.base(QStringLiteral("helper-main")), QStringLiteral("helper-main"), QStringLiteral("helper-main pre-release"), true, m_signer->publicPem());
        QCOMPARE(fetched.error().code, QStringLiteral("release_unverified"));
        QVERIFY2(fetched.error().message.contains(QStringLiteral("has no SHA256SUMS.sig")), qPrintable(fetched.error().message));
        // Only https, loopback http and file:// are taken.
        QCOMPARE(fetchSignedRelease(QStringLiteral("http://example.com/x"), QStringLiteral("x"), QStringLiteral("x"), false, m_signer->publicPem()).error().code, QStringLiteral("usage"));
    }
};

QTEST_GUILESS_MAIN(TestReleaseSigning)
#include "test_release_signing.moc"
