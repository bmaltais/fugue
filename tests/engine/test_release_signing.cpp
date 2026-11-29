// Signed helper downloads (engine/release_signing.h): the Ed25519 check of SHA256SUMS.sig (and, under it, the PEM key parse and the
// RFC 8032 vectors), the parse of SHA256SUMS and helper-main.json, and the fetch from a fake GitHub on loopback. Keys are test keys made
// in a scratch folder and signed with packaging/sign-sums.sh (`openssl pkeyutl`), the script CI runs; the release key is never used.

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

// A PEM public key around `der`, wrapped at 64 columns as OpenSSL writes it.
QByteArray pemOf(const QByteArray &der, const QByteArray &label = "PUBLIC KEY", const QByteArray &newline = "\n") {
    QByteArray pem = "-----BEGIN " + label + "-----" + newline;
    const QByteArray base64 = der.toBase64();
    for (qsizetype at = 0; at < base64.size(); at += 64)
        pem += base64.mid(at, 64) + newline;
    return pem + "-----END " + label + "-----" + newline;
}

// The SubjectPublicKeyInfo of an Ed25519 key (RFC 8410).
QByteArray ed25519Der(const QByteArray &key) { return QByteArray::fromHex("302a300506032b6570032100") + key; }

QByteArray toBytes(const std::array<unsigned char, 32> &key) { return QByteArray(reinterpret_cast<const char *>(key.data()), qsizetype(key.size())); }
} // namespace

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

    // RFC 8032 section 7.1, TEST 1 (an empty message) and TEST 2 (one byte), through the PEM parse and the check verifySignedSums uses:
    // the check is RFC 8032 Ed25519 with SHA-512, the scheme `openssl pkeyutl -sign -rawin` signs with.
    void theRfc8032VectorsVerify() {
        struct Vector {
            QByteArray key, message, signature;
        };
        const Vector vectors[] = {
            {QByteArray::fromHex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"), QByteArray(),
             QByteArray::fromHex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")},
            {QByteArray::fromHex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c"), QByteArray::fromHex("72"),
             QByteArray::fromHex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00")},
        };
        std::optional<std::array<unsigned char, 32>> keys[2];
        for (int i = 0; i < 2; ++i) {
            keys[i] = ed25519PublicKeyFromPem(pemOf(ed25519Der(vectors[i].key)));
            QVERIFY(keys[i].has_value());
            QCOMPARE(toBytes(*keys[i]), vectors[i].key);
            QVERIFY(verifyEd25519(*keys[i], vectors[i].signature, vectors[i].message));
            QByteArray signature = vectors[i].signature;
            signature[40] = char(signature[40] ^ 0x01); // in S
            QVERIFY(!verifyEd25519(*keys[i], signature, vectors[i].message));
            QVERIFY(!verifyEd25519(*keys[i], vectors[i].signature, vectors[i].message + 'x'));
            QVERIFY(!verifyEd25519(*keys[i], vectors[i].signature.left(63), vectors[i].message));
        }
        // Each signature is its own key's.
        QVERIFY(!verifyEd25519(*keys[0], vectors[1].signature, vectors[1].message));
        QVERIFY(!verifyEd25519(*keys[1], vectors[0].signature, vectors[0].message));
    }

    // Only an Ed25519 SubjectPublicKeyInfo in one PEM block is a key: what OpenSSL wrote for the release key and the test keys.
    void aKeyMustBeExactlyAnEd25519PublicKey() {
        const QByteArray key = QByteArray::fromHex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
        QVERIFY(ed25519PublicKeyFromPem(pemOf(ed25519Der(key))).has_value());
        QVERIFY(ed25519PublicKeyFromPem("\n  " + pemOf(ed25519Der(key), "PUBLIC KEY", "\r\n") + "\n").has_value()); // CRLF, blank around
        QVERIFY(ed25519PublicKeyFromPem(m_signer->publicPem()).has_value());
        const QByteArray release = releasePublicKeyPem();
        const auto releaseKey = ed25519PublicKeyFromPem(release);
        QVERIFY(releaseKey.has_value());
        QCOMPARE(toBytes(*releaseKey), QByteArray::fromBase64("MCowBQYDK2VwAyEAgseIiYFaqyM9yyIpkgjJfcSJzZYxbqzjDES71i0DkRo=").mid(12));
        // Another algorithm (X25519, 1.3.101.110), a key a byte short or long, a changed header, the wrong label, a private key.
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(QByteArray::fromHex("302a300506032b656e032100") + key)).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(ed25519Der(key.left(31)))).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(ed25519Der(key + 'x'))).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(QByteArray::fromHex("302a300506032b6570032101") + key)).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(ed25519Der(key), "RSA PUBLIC KEY")).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(fugue_test::readAll(m_dir.path() + QStringLiteral("/test-key.pem"))).has_value());
        // Text around the block, two blocks, a body that is not base64, nothing.
        QVERIFY(!ed25519PublicKeyFromPem("key:\n" + pemOf(ed25519Der(key))).has_value());
        QVERIFY(!ed25519PublicKeyFromPem(pemOf(ed25519Der(key)) + pemOf(ed25519Der(key))).has_value());
        QVERIFY(!ed25519PublicKeyFromPem("-----BEGIN PUBLIC KEY-----\nMCow!BQYDK2VwAyEA\n-----END PUBLIC KEY-----\n").has_value());
        QVERIFY(!ed25519PublicKeyFromPem("-----BEGIN PUBLIC KEY----------END PUBLIC KEY-----").has_value());
        QVERIFY(!ed25519PublicKeyFromPem("").has_value());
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
