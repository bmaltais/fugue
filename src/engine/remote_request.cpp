#include "engine/remote_request.h"

#include <QRegularExpression>

#include <QCoreApplication>
#include <QDateTime>
#include <QHostAddress>
#include <QHostInfo>
#include <QHttpMultiPart>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>

#include <algorithm>


namespace fugue {

bool isLocalHost(const QString &host) {
    if (host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0 || host.endsWith(QLatin1String(".localhost"), Qt::CaseInsensitive) ||
        host.endsWith(QLatin1String(".local"), Qt::CaseInsensitive) || host.endsWith(QLatin1String(".internal"), Qt::CaseInsensitive))
        return true;
    QHostAddress address;
    if (!address.setAddress(host))
        return false;
    return address.isLoopback() || address.isLinkLocal() || address.isPrivateUse() || address.isInSubnet(QHostAddress(QStringLiteral("fc00::")), 7) || address.isNull() ||
           address == QHostAddress::Any || address == QHostAddress::AnyIPv4 || address.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10);
}

bool downloadUrlAllowed(const QUrl &url, const QString &instanceHost) {
    if (!remote::wholeUrl(url))
        return false;
    return !isLocalHost(url.host()) || isLocalHost(instanceHost);
}

namespace remote {

namespace {
const char *const kCapped = "fugue-capped";

bool atOrigin(const Session &session, const QUrl &url) {
    const QString origin = originOf(url);
    return std::any_of(session.origins.begin(), session.origins.end(), [&](const QUrl &own) { return wholeUrl(url) && originOf(own) == origin; });
}
} // namespace

QNetworkReply *send(QNetworkAccessManager &network, const Session &session, const QUrl &url, const Call &call) {
    QNetworkRequest request(url);
    request.setTransferTimeout(session.transferTimeoutMs);
    // No redirect is followed by Qt: a download's is checked hop by hop, and an API call's is an error.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    if (call.withKey && !session.key.isEmpty() && (call.keyAnywhere || atOrigin(session, url)))
        request.setRawHeader(session.header, (session.scheme.isEmpty() ? QByteArray() : session.scheme + ' ') + session.key.toUtf8());
    for (const auto &header : call.headers)
        request.setRawHeader(header.first, header.second);
    if (!call.form && call.method != "GET")
        request.setHeader(QNetworkRequest::ContentTypeHeader, call.contentType);
    QNetworkReply *reply = call.form ? network.sendCustomRequest(request, call.method, call.form) : network.sendCustomRequest(request, call.method, call.body);
    if (call.form)
        call.form->setParent(reply);
    const qint64 cap = call.cap;
    QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [reply, cap](qint64 got, qint64) {
        if (got > cap && !reply->property(kCapped).toBool()) {
            reply->setProperty(kCapped, true);
            reply->abort();
        }
    });
    return reply;
}

bool wasCapped(QNetworkReply *reply) { return reply->property(kCapped).toBool(); }

int statusOf(QNetworkReply *reply) { return wasCapped(reply) ? 0 : reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(); }

bool isRedirect(int code) { return code >= 300 && code < 400 && code != 304; }

QUrl redirectTarget(QNetworkReply *reply) { return reply->url().resolved(QUrl(QString::fromLatin1(reply->rawHeader("Location")))); }

bool followHop(int &hops) { return ++hops <= kMaxHops; }

bool transientStatus(int code, bool serverError) { return code == 0 || code == 429 || (serverError && code == 500) || code == 502 || code == 503 || code == 504; }

bool pollsExhausted(int &failures) { return ++failures >= kMaxTransientPolls; }

int retryAfterMs(QNetworkReply *reply) {
    bool seconds = false;
    const int wait = QString::fromLatin1(reply->rawHeader("Retry-After")).trimmed().toInt(&seconds);
    return seconds ? std::clamp(wait, 0, 30) * 1000 : 0;
}

int jobDeadlineMs(int timeoutMs) { return timeoutMs * kJobDeadlineFactor; }

bool wholeUrl(const QUrl &url) {
    return (url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https")) && !url.host().isEmpty();
}

QString originOf(const QUrl &url) {
    return QStringLiteral("%1://%2:%3").arg(url.scheme(), url.host().toLower()).arg(url.port(url.scheme() == QLatin1String("https") ? 443 : 80));
}

bool loopbackHost(const QString &host) {
    QHostAddress address;
    return host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0 || host.endsWith(QLatin1String(".localhost"), Qt::CaseInsensitive) ||
           (address.setAddress(host) && address.isLoopback());
}

namespace {
class ClearTextDirect : public QNetworkProxyFactory {
public:
    explicit ClearTextDirect(bool useSystem = QNetworkProxyFactory::usesSystemConfiguration()) : m_useSystem(useSystem) {}
    QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery &query) override {
        // unix+http is the ssh tunnel's local socket (engine/ssh_session.h): a proxy could never reach it.
        if (query.url().scheme() == QLatin1String("http") || query.url().scheme() == QLatin1String("unix+http") ||
            query.protocolTag() == QLatin1String("http"))
            return {QNetworkProxy(QNetworkProxy::NoProxy)};
        // Everything else exactly as before this factory: the system configuration only if the application already used it,
        // else the application proxy (none by default). proxyForQuery would ask this factory again.
        if (m_useSystem)
            return QNetworkProxyFactory::systemProxyForQuery(query);
        return {QNetworkProxy::applicationProxy()};
    }

private:
    bool m_useSystem;
};
} // namespace

void noProxyForClearText(QNetworkAccessManager &network) { network.setProxyFactory(new ClearTextDirect); }

void installClearTextRuleForApplication() { QNetworkProxyFactory::setApplicationProxyFactory(new ClearTextDirect); }

QNetworkProxy proxyForUrlUnderClearTextRule(const QUrl &url) {
    ClearTextDirect factory;
    return factory.queryProxy(QNetworkProxyQuery(url)).value(0);
}

bool sshTunnelUrl(const QUrl &url) {
    static const QRegularExpression own(QStringLiteral("^ssh-[0-9a-f]{16}$")); // the host of a session's URLs (ssh_session.cpp makeSocketFolder)
    return url.scheme() == QLatin1String("unix+http") && own.match(url.host()).hasMatch();
}

bool keyTransportOk(const QUrl &url) { return url.scheme() == QLatin1String("https") || sshTunnelUrl(url) || loopbackHost(url.host()); }

namespace {
Resolver &testResolver() {
    static Resolver resolver;
    return resolver;
}
} // namespace

void setResolverForTest(Resolver resolver) { testResolver() = std::move(resolver); }

bool ownNetworkAddress(const QHostAddress &given) {
    QHostAddress address = given;
    bool mapped = false;
    if (address.protocol() == QAbstractSocket::IPv6Protocol && address.isInSubnet(QHostAddress(QStringLiteral("::ffff:0:0")), 96)) {
        address = QHostAddress(address.toIPv4Address(&mapped));
        if (!mapped)
            return false;
    }
    if (address == QHostAddress::Any || address == QHostAddress::AnyIPv4 || address == QHostAddress::AnyIPv6)
        return true; // connecting to it reaches only this host
    if (address.isNull())
        return false;
    return address.isLoopback() || address.isLinkLocal() || address.isPrivateUse() ||
           address.isInSubnet(QHostAddress(QStringLiteral("fc00::")), 7) || address.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10);
}

std::optional<bool> keyMayGoInClearWithoutLookup(const QUrl &url) {
    if (url.scheme() == QLatin1String("https"))
        return true;
    // The ssh tunnel's own socket (engine/ssh_session.h): a file of this user, 0600 in a 0700 folder, never the network.
    if (sshTunnelUrl(url))
        return true;
    if (url.scheme() != QLatin1String("http") || url.host().isEmpty())
        return false;
    QHostAddress address;
    if (address.setAddress(url.host()))
        return ownNetworkAddress(address);
    return std::nullopt;
}

namespace {
std::function<qint64()> &testClock() {
    static std::function<qint64()> clock;
    return clock;
}
qint64 nowMs() { return testClock() ? testClock()() : QDateTime::currentMSecsSinceEpoch(); }
} // namespace

void setClockForTest(std::function<qint64()> clock) { testClock() = std::move(clock); }

bool ClearKeyGate::verified(const QUrl &url) const {
    if (const std::optional<bool> known = keyMayGoInClearWithoutLookup(url))
        return *known;
    return !m_verdict->origin.isEmpty() && m_verdict->origin == originOf(url) && nowMs() - m_verdict->atMs < kClearKeyTtlMs;
}

void ClearKeyGate::check(const QUrl &url, std::function<void(bool)> done) {
    checkKeyMayGoInClear(url, [verdict = m_verdict, origin = originOf(url), done = std::move(done)](bool ok) {
        if (ok) {
            verdict->origin = origin;
            verdict->atMs = nowMs();
        }
        done(ok);
    });
}

void checkKeyMayGoInClear(const QUrl &url, std::function<void(bool)> done) {
    const std::optional<bool> known = keyMayGoInClearWithoutLookup(url);
    if (known) {
        QTimer::singleShot(0, [done = std::move(done), verdict = *known] { done(verdict); });
        return;
    }
    const auto answer = [done = std::move(done)](const QList<QHostAddress> &addresses) {
        done(!addresses.isEmpty() && std::all_of(addresses.begin(), addresses.end(), ownNetworkAddress));
    };
    if (testResolver())
        return testResolver()(url.host(), [answer](const QList<QHostAddress> &addresses) { QTimer::singleShot(0, [answer, addresses] { answer(addresses); }); });
    QHostInfo::lookupHost(url.host(), QCoreApplication::instance(), [answer](const QHostInfo &info) { answer(info.error() == QHostInfo::NoError ? info.addresses() : QList<QHostAddress>()); });
}

} // namespace remote
} // namespace fugue
