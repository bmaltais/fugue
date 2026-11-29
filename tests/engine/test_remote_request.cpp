// The request-safety rules every remote provider shares (#582), proven once here against local fake servers.
// Each provider's own tests keep its request shape and error mapping.

#include <QHash>
#include <QHttpMultiPart>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QtTest>

#include "engine/remote_request.h"
#include "fake_http.h"
#include "../test_shard.h"

using namespace fugue;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

// Sends a call and waits for the reply to finish; the reply is deleted with the object it is made a child of.
class Sent {
public:
    Sent(QNetworkAccessManager &network, const remote::Session &session, const QUrl &url, const remote::Call &call) {
        reply = remote::send(network, session, url, call);
        reply->setParent(&holder);
        QVERIFY2(QTest::qWaitFor([&] { return reply->isFinished(); }, 5000), "no reply");
    }
    QObject holder;
    QNetworkReply *reply = nullptr;
};

QUrl at(const FakeHttpServer &server, const char *path) { return QUrl(QString::fromLatin1(server.origin() + path)); }

remote::Call keyed() {
    remote::Call call;
    call.withKey = true;
    call.cap = 1 << 20;
    return call;
}

} // namespace

class TestRemoteRequest : public QObject {
    Q_OBJECT

    QNetworkAccessManager m_network;
    FakeHttpServer m_own, m_other;

private slots:
    void initTestCase() {
        QVERIFY(m_own.listen());
        QVERIFY(m_other.listen());
        for (FakeHttpServer *server : {&m_own, &m_other}) {
            server->on("GET", "/ok", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
            server->on("POST", "/ok", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        }
    }
    void init() {
        m_own.clearRequests();
        m_other.clearRequests();
    }

    void theKeyGoesOnlyToTheOriginsItIsGivenAndInTheSchemeAsked() {
        remote::Session session;
        session.key = "k-secret";
        session.scheme = "Key";
        session.origins = {QUrl(QString::fromLatin1(m_own.origin()))};
        Sent own(m_network, session, at(m_own, "/ok"), keyed());
        QCOMPARE(m_own.requests().last().headers.value("authorization"), QByteArray("Key k-secret"));
        // Another origin, even on the same host: another port.
        Sent other(m_network, session, at(m_other, "/ok"), keyed());
        QVERIFY(!m_other.requests().last().headers.contains("authorization"));
        // Unless the caller has judged that URL itself.
        remote::Call anywhere = keyed();
        anywhere.keyAnywhere = true;
        Sent judged(m_network, session, at(m_other, "/ok"), anywhere);
        QCOMPARE(m_other.requests().last().headers.value("authorization"), QByteArray("Key k-secret"));
        // A call that does not ask for the key never sends it; a session without a key sends no header.
        Sent bare(m_network, session, at(m_own, "/ok"), remote::Call{});
        QVERIFY(!m_own.requests().last().headers.contains("authorization"));
        remote::Session keyless = session;
        keyless.key.clear();
        Sent none(m_network, keyless, at(m_own, "/ok"), keyed());
        QVERIFY(!m_own.requests().last().headers.contains("authorization"));
    }
    void aKeyCanTravelInAnotherHeaderWithoutAScheme() {
        remote::Session session;
        session.key = "g-secret";
        session.header = "x-goog-api-key";
        session.origins = {QUrl(QString::fromLatin1(m_own.origin()))};
        Sent sent(m_network, session, at(m_own, "/ok"), keyed());
        QCOMPARE(m_own.requests().last().headers.value("x-goog-api-key"), QByteArray("g-secret"));
    }
    void aRedirectIsNotFollowedAndItsTargetIsNeverAsked() {
        remote::Session session;
        session.key = "k-secret";
        session.origins = {QUrl(QString::fromLatin1(m_own.origin()))};
        m_own.on("GET", "/moved", [this](const HttpRequest &) {
            return HttpResponse{302, {}, "text/plain", false, -1, {"Location: " + m_other.origin() + "/ok"}};
        });
        Sent sent(m_network, session, at(m_own, "/moved"), keyed());
        QCOMPARE(remote::statusOf(sent.reply), 302);
        QVERIFY(remote::isRedirect(302));
        QCOMPARE(remote::redirectTarget(sent.reply), at(m_other, "/ok"));
        QVERIFY(m_other.requests().isEmpty());
    }
    void anAnswerPastItsCapIsCutOffAndReadsAsNothing() {
        m_own.on("GET", "/big", [](const HttpRequest &) { return HttpResponse{200, QByteArray(300000, 'x'), "application/octet-stream"}; });
        remote::Call call;
        call.cap = 1000;
        Sent big(m_network, {}, at(m_own, "/big"), call);
        QVERIFY(remote::wasCapped(big.reply));
        QCOMPARE(remote::statusOf(big.reply), 0);
        // Within the cap it is an ordinary 200.
        Sent fine(m_network, {}, at(m_own, "/ok"), call);
        QVERIFY(!remote::wasCapped(fine.reply));
        QCOMPARE(remote::statusOf(fine.reply), 200);
        // A call that sets no cap gets no answer: a provider that forgets its cap fails its own tests.
        Sent uncapped(m_network, {}, at(m_own, "/ok"), remote::Call{});
        QVERIFY(remote::wasCapped(uncapped.reply));
    }
    void aTransferThatSaysNothingEndsAtTheTimeout() {
        m_own.on("GET", "/hold", [](const HttpRequest &) { return HttpResponse{200, {}, "text/plain", true}; });
        remote::Session session;
        session.transferTimeoutMs = 200;
        Sent slow(m_network, session, at(m_own, "/hold"), remote::Call{});
        QCOMPARE(slow.reply->error(), QNetworkReply::TimeoutError);
        QCOMPARE(remote::statusOf(slow.reply), 0);
    }
    void aFormIsSentWithItsOwnTypeAndKey() {
        remote::Session session;
        session.key = "k-secret";
        session.scheme = "Bearer";
        session.origins = {QUrl(QString::fromLatin1(m_own.origin()))};
        auto *form = new QHttpMultiPart(QHttpMultiPart::FormDataType);
        QHttpPart part;
        part.setHeader(QNetworkRequest::ContentDispositionHeader, QStringLiteral("form-data; name=\"a\""));
        part.setBody("1");
        form->append(part);
        remote::Call call = keyed();
        call.method = "POST";
        call.form = form;
        Sent sent(m_network, session, at(m_own, "/ok"), call);
        const HttpRequest request = m_own.requests().last();
        QCOMPARE(remote::statusOf(sent.reply), 200);
        QVERIFY(request.headers.value("content-type").startsWith("multipart/form-data; boundary="));
        QCOMPARE(request.headers.value("authorization"), QByteArray("Bearer k-secret"));
        QVERIFY(request.body.contains("name=\"a\""));
    }
    void aKeyTravelsOnlyOverHttpsOrToThisMachine() {
        QVERIFY(remote::keyTransportOk(QUrl("https://api.example.com")));
        QVERIFY(!remote::keyTransportOk(QUrl("http://api.example.com")));
        QVERIFY(!remote::keyTransportOk(QUrl("http://192.168.1.5"))); // own network is not this machine
        for (const char *url : {"http://localhost:1", "http://app.localhost", "http://127.0.0.1:9", "http://[::1]:9"})
            QVERIFY2(remote::keyTransportOk(QUrl(url)), url);
        QVERIFY(!remote::loopbackHost(QStringLiteral("localhost.example.com")));
    }
    // The ssh tunnel's own local socket (engine/ssh_session.h) is private, needs no lookup, and is never sent through a proxy.
    void aKeyMayGoOverTheSshTunnelsLocalSocket() {
        const QUrl socket(QStringLiteral("unix+http://ssh-0123456789abcdef/fugue/v1/describe"));
        QVERIFY(remote::keyTransportOk(socket));
        QCOMPARE(remote::keyMayGoInClearWithoutLookup(socket), std::optional<bool>(true));
        QCOMPARE(remote::proxyForUrlUnderClearTextRule(socket).type(), QNetworkProxy::NoProxy);
        QVERIFY(!remote::keyTransportOk(QUrl(QStringLiteral("ssh://gx10"))));
        // Only the tunnel's own URLs, not any unix+http one (another provider type's address).
        QVERIFY(!remote::keyTransportOk(QUrl(QStringLiteral("unix+http://other/fugue/v1/describe"))));
        QCOMPARE(remote::keyMayGoInClearWithoutLookup(QUrl(QStringLiteral("unix+http://other/x"))), std::optional<bool>(false));
    }
    // The verdict for a URL, resolving names through a fake resolver (name -> addresses).
    static bool clearOk(const QString &url, const QHash<QString, QStringList> &names = {}) {
        remote::setResolverForTest([names](const QString &host, std::function<void(const QList<QHostAddress> &)> done) {
            QList<QHostAddress> found;
            for (const QString &address : names.value(host))
                found.append(QHostAddress(address));
            done(found);
        });
        bool verdict = false, answered = false;
        remote::checkKeyMayGoInClear(QUrl(url), [&](bool ok) { verdict = ok; answered = true; });
        if (!QTest::qWaitFor([&] { return answered; }, 2000))
            return false;
        remote::setResolverForTest({});
        return verdict;
    }
    void theHelperMaySendItsKeyInClearOnlyToTheOwnNetwork() {
        for (const char *url : {"https://abc-8765.proxy.runpod.net", "https://203.0.113.5", "http://127.0.0.1:1", "http://[::1]:9", "http://10.0.0.4:8765",
                                "http://172.16.3.1", "http://192.168.1.5:8787", "http://100.84.169.13:8787", "http://100.64.0.1", "http://[fd7a:115c:a1e0::1]:8765",
                                "http://[fd12::1]", "http://[fe80::1]", "http://[::ffff:10.0.0.4]", "http://[::ffff:127.0.0.1]",
                                "http://0.0.0.0:8765", "http://[::]:1", "http://[::ffff:0.0.0.0]:1"}) // the unspecified address reaches only this host
            QVERIFY2(clearOk(QString::fromLatin1(url)), url);
        for (const char *url : {"http://203.0.113.5:8787", "http://8.8.8.8", "http://100.128.0.1", "http://172.32.0.1", "http://[2001:db8::1]",
                                "ftp://10.0.0.4", "http://", "http://[::ffff:8.8.8.8]", "http://[64:ff9b::808:808]", "http://[::ffff:808:808]"})
            QVERIFY2(!clearOk(QString::fromLatin1(url)), url);
    }
    void aNameIsTrustedByWhatItResolvesToNotByItsShape() {
        const QHash<QString, QStringList> names{
            {"gx10-f5f4", {"100.84.169.13"}},                  // a MagicDNS short name on the tailnet
            {"spark.local", {"192.168.1.9", "fd12::9"}},       // every address on the own network
            {"localhost", {"127.0.0.1", "::1"}},
            {"LOCALHOST", {"127.0.0.1"}},
            {"localhost.", {"127.0.0.1"}},
            {"evil.local", {"192.168.1.9", "8.8.8.8"}},        // one public address spoils it
            {"x.ts.net", {"203.0.113.5"}},                     // the suffix means nothing
            {"app.internal", {"34.1.2.3"}},
            {"box", {"203.0.113.5"}},                          // a single label that resolves to the internet
            {"2130706433", {"127.0.0.1"}},                     // decimal 127.0.0.1: the resolver's answer is judged
            {"0x7f.1", {"127.0.0.1"}},
            {"0177.0.0.1", {"127.0.0.1"}},
            {"0x08080808", {"8.8.8.8"}},                       // hex 8.8.8.8
            {"010.010.010.010", {"8.8.8.8"}},                  // octal 8.8.8.8
            {"mapped.example", {"::ffff:8.8.8.8"}},
            {"nat64.example", {"64:ff9b::808:808"}},
            {"empty.example", {}}};
        for (const char *name : {"gx10-f5f4", "spark.local", "localhost", "LOCALHOST", "localhost.", "2130706433", "0x7f.1", "0177.0.0.1"})
            QVERIFY2(clearOk(QStringLiteral("http://%1:8787").arg(QString::fromLatin1(name)), names), name);
        for (const char *name : {"evil.local", "x.ts.net", "app.internal", "box", "0x08080808", "010.010.010.010", "mapped.example", "nat64.example", "empty.example", "unknown.example"})
            QVERIFY2(!clearOk(QStringLiteral("http://%1:8787").arg(QString::fromLatin1(name)), names), name);
        // https is never looked up.
        QVERIFY(clearOk(QStringLiteral("https://evil.local"), names));
    }
    void aVerdictForANameIsLookedAtAgainAfterAMinute() {
        int lookups = 0;
        QString answer = QStringLiteral("192.168.1.9");
        remote::setResolverForTest([&](const QString &, std::function<void(const QList<QHostAddress> &)> done) {
            ++lookups;
            done({QHostAddress(answer)});
        });
        qint64 now = 1000000;
        remote::setClockForTest([&] { return now; });
        remote::ClearKeyGate gate;
        const QUrl url("http://spark:8787");
        bool ok = false, answered = false;
        const auto look = [&] {
            answered = false;
            gate.check(url, [&](bool verdict) { ok = verdict; answered = true; });
            QVERIFY(QTest::qWaitFor([&] { return answered; }, 2000));
        };
        QVERIFY(!gate.verified(url));
        look();
        QVERIFY(ok && lookups == 1 && gate.verified(url));
        now += remote::kClearKeyTtlMs - 1;
        QVERIFY2(gate.verified(url), "still trusted just inside the minute");
        now += 1;
        QVERIFY2(!gate.verified(url), "a minute old: looked at again");
        answer = QStringLiteral("203.0.113.5"); // the name moved to a public address
        look();
        QVERIFY(!ok && lookups == 2 && !gate.verified(url));
        QVERIFY(gate.verified(QUrl("https://anything.example")) && gate.verified(QUrl("http://10.0.0.4")));
        remote::setClockForTest({});
        remote::setResolverForTest({});
    }
    void otherProvidersKeepTheirRule() {
        QVERIFY(!remote::keyTransportOk(QUrl("http://10.0.0.4")));
        QVERIFY(!remote::keyTransportOk(QUrl("http://100.84.169.13")));
        QVERIFY(!remote::keyTransportOk(QUrl("http://gx10-f5f4")));
        QVERIFY(remote::keyTransportOk(QUrl("https://api.example.com")));
        QVERIFY(remote::keyTransportOk(QUrl("http://127.0.0.1:9")));
    }
    void aLinkAServiceNamesIsFetchedOnlyOverHttpAndNotFromAnotherMachinesNetwork() {
        QVERIFY(downloadUrlAllowed(QUrl("https://cdn.example.com/a.png"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("file:///mnt/windows/models/huge.safetensors"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("data:image/png;base64,AAAA"), "127.0.0.1"));
        QVERIFY(!downloadUrlAllowed(QUrl("qrc:/x"), "127.0.0.1"));
        QVERIFY(!downloadUrlAllowed(QUrl("http://127.0.0.1:8080/admin"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("http://localhost/x"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("http://169.254.169.254/latest"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("http://192.168.1.5/x"), "api.example.com"));
        QVERIFY(!downloadUrlAllowed(QUrl("http://[::1]/x"), "api.example.com"));
        QVERIFY(downloadUrlAllowed(QUrl("http://127.0.0.1:8080/x"), "127.0.0.1")); // the service is local itself
        QVERIFY(downloadUrlAllowed(QUrl("http://192.168.1.5/x"), "192.168.1.9"));
    }
    void redirectsAndPollFailuresAreBudgeted() {
        int hops = 0;
        for (int i = 0; i < remote::kMaxHops; ++i)
            QVERIFY(remote::followHop(hops));
        QVERIFY(!remote::followHop(hops));
        int failures = 0;
        for (int i = 1; i < remote::kMaxTransientPolls; ++i)
            QVERIFY(!remote::pollsExhausted(failures));
        QVERIFY(remote::pollsExhausted(failures));
        for (int code : {0, 429, 500, 502, 503, 504})
            QVERIFY(remote::transientStatus(code));
        QVERIFY(!remote::transientStatus(500, false));
        for (int code : {200, 202, 400, 401, 404, 501})
            QVERIFY(!remote::transientStatus(code));
        QVERIFY(!remote::isRedirect(304));
        QVERIFY(!remote::isRedirect(200));
        QCOMPARE(remote::jobDeadlineMs(1000), 6000);
    }
    void aRetryAfterIsReadInSecondsAndKeptUnderHalfAMinute() {
        m_own.on("GET", "/r", [](const HttpRequest &) { return HttpResponse{429, {}, "text/plain", false, -1, {"Retry-After: 2"}}; });
        m_own.on("GET", "/r-long", [](const HttpRequest &) { return HttpResponse{429, {}, "text/plain", false, -1, {"Retry-After: 3600"}}; });
        m_own.on("GET", "/r-date", [](const HttpRequest &) { return HttpResponse{429, {}, "text/plain", false, -1, {"Retry-After: Wed, 21 Oct 2026 07:28:00 GMT"}}; });
        QCOMPARE(remote::retryAfterMs(Sent(m_network, {}, at(m_own, "/r"), {}).reply), 2000);
        QCOMPARE(remote::retryAfterMs(Sent(m_network, {}, at(m_own, "/r-long"), {}).reply), 30000);
        QCOMPARE(remote::retryAfterMs(Sent(m_network, {}, at(m_own, "/r-date"), {}).reply), 0);
    }
    void clearTextUrlsGoDirectWhateverTheProxySettingsAre() {
        const QNetworkProxy before = QNetworkProxy::applicationProxy();
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("proxy.example"), 3128));
        QCOMPARE(remote::proxyForUrlUnderClearTextRule(QUrl("http://100.64.0.2:8765")).type(), QNetworkProxy::NoProxy);
        QCOMPARE(remote::proxyForUrlUnderClearTextRule(QUrl("http://spark.ts.net")).type(), QNetworkProxy::NoProxy);
        // https is untouched by the rule: as Qt does without it, the application proxy (the system's configuration is not used
        // unless the application already chose it).
        QCOMPARE(remote::proxyForUrlUnderClearTextRule(QUrl("https://pod-8765.proxy.runpod.net")).hostName(), QStringLiteral("proxy.example"));
        QNetworkProxy::setApplicationProxy(before);
    }
    // main installs the rule once for the process: a manager that never called noProxyForClearText still goes direct for http://.
    void theApplicationWideRuleKeepsAnyManagerOffAProxyForHttp() {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 1)); // nothing listens: any use fails
        remote::installClearTextRuleForApplication();
        QCOMPARE(QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(QUrl("http://127.0.0.1:8765"))).value(0).type(), QNetworkProxy::NoProxy);
        QNetworkAccessManager plain; // as OmarchyProvider's and HttpProvider's managers are made
        m_own.on("GET", "/direct", [](const HttpRequest &) { return HttpResponse{200, {}}; });
        QCOMPARE(remote::statusOf(Sent(plain, {}, at(m_own, "/direct"), {}).reply), 200);
        QNetworkProxyFactory::setApplicationProxyFactory(nullptr);
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    }
    void originsIgnoreCaseAndMakeDefaultPortsExplicit() {
        QCOMPARE(remote::originOf(QUrl("HTTPS://API.Example.com/x")), QStringLiteral("https://api.example.com:443"));
        QCOMPARE(remote::originOf(QUrl("http://a.test")), QStringLiteral("http://a.test:80"));
        QVERIFY(remote::wholeUrl(QUrl("http://a.test")));
        QVERIFY(!remote::wholeUrl(QUrl("ftp://a.test")));
        QVERIFY(!remote::wholeUrl(QUrl("https:///nohost")));
    }
};

FUGUE_TEST_MAIN(TestRemoteRequest, QCoreApplication)
#include "test_remote_request.moc"
