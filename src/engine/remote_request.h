#pragma once

// Remote request safety: the rules every provider that talks to a service over the network keeps, in one place
// (#582). A provider builds its request (URL, body, answer parsing, error mapping) and sends it through
// remote::send(); what that guarantees:
//   - the key goes only to the origins the provider names (and, by an explicit flag, to one more), never to a
//     URL a service named, and is withheld when no key is set;
//   - no redirect is followed by Qt: the caller sees the 3xx and decides (remote::isRedirect, followHop);
//   - an answer is cut off past a size: the reply is aborted and reads as status 0 (remote::wasCapped);
//   - one transfer timeout per request (a job's own deadline is remote::jobDeadlineMs).
// The rest are the questions a provider asks before it sends: may the key travel to this URL (keyTransportOk),
// may a link the service named be fetched (downloadUrlAllowed), is a status worth another poll (transientStatus).
// isLocalHost() is the consent rule (remote_consent.h): whether a host is the person's own network. It is a
// different question from loopbackHost() (the key's transport) and stays a separate function.

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QPair>
#include <QString>
#include <QUrl>

#include <functional>
#include <memory>
#include <optional>

class QHttpMultiPart;
class QNetworkAccessManager;
class QNetworkReply;
class QNetworkProxy;

namespace fugue {

// Whether a host is on this machine or its own network: localhost, *.local and *.internal names, loopback, link-local,
// private (RFC 1918, unique local) and CGNAT (100.64/10, Tailscale) addresses, the unspecified address. A host that is not is
// off-machine (remote_consent.h).
bool isLocalHost(const QString &host);

// Whether a link a service names may be fetched: http or https, and not a loopback, link-local or private
// address unless the instance itself (`instanceHost`) is at one.
bool downloadUrlAllowed(const QUrl &url, const QString &instanceHost);

namespace remote {

constexpr int kMaxHops = 3;           // redirects followed by one download
constexpr int kMaxTransientPolls = 5; // polls in a row that may fail before the job does
constexpr int kJobDeadlineFactor = 6; // a job gives up after this many transfer timeouts

// How a provider's key is sent: `header: scheme key` (scheme empty: the key alone), only to URLs at `origins`.
struct Session {
    QByteArray header = "Authorization";
    QByteArray scheme;
    QString key;
    QList<QUrl> origins;
    int transferTimeoutMs = 0; // 0: none (the caller has a deadline of its own)
};

struct Call {
    QByteArray method = "GET";
    QByteArray body;
    QByteArray contentType;
    QHttpMultiPart *form = nullptr; // sent instead of `body`; the reply takes it over
    qint64 cap = 0; // the answer is cut off past this many bytes; every call sets its own (left at 0, any answer is cut off)
    bool withKey = false;           // the key goes along if the URL is at one of the session's origins
    bool keyAnywhere = false;       // ... or at any URL (the caller has judged it)
    QList<QPair<QByteArray, QByteArray>> headers;
};

// Sends the call under the rules above.
QNetworkReply *send(QNetworkAccessManager &network, const Session &session, const QUrl &url, const Call &call);

// The status of a reply: 0 when nothing answered or the answer was cut off for its size.
int statusOf(QNetworkReply *reply);
bool wasCapped(QNetworkReply *reply);

// A redirect to follow by hand (not 304, which has no Location). The target resolved against the reply's URL.
bool isRedirect(int code);
QUrl redirectTarget(QNetworkReply *reply);
// Counts one more redirect in `hops`; false once the limit is passed.
bool followHop(int &hops);

// A poll answer worth trying again: nothing, 429, 502-504, and 500 unless `serverError` is false.
bool transientStatus(int code, bool serverError = true);
// Counts one more failed poll in `failures`; true once the budget is spent.
bool pollsExhausted(int &failures);
// The wait a Retry-After header asks for (seconds, at most 30), in ms; 0 when there is none.
int retryAfterMs(QNetworkReply *reply);
int jobDeadlineMs(int timeoutMs);

// Whether a URL is http or https with a host.
bool wholeUrl(const QUrl &url);
// "scheme://host:port", lower case, the default port made explicit.
QString originOf(const QUrl &url);
// localhost, *.localhost and loopback addresses.
bool loopbackHost(const QString &host);
// Whether a key may be sent to this URL: https, a loopback host (a fake in a test, a service on this machine), or `unix+http`, the
// local socket of an ssh host's tunnel (ssh_session.h; the socket is Fugue's own, 0600 in a 0700 folder).
bool keyTransportOk(const QUrl &url);
// A URL of an ssh session's tunnel: `unix+http://ssh-<16 hex>/...`, and no other unix+http one.
bool sshTunnelUrl(const QUrl &url);
// The fugue-helper's wider rule (a helper on a paired host is reached over a tailnet or a LAN, #735): a key may go in clear
// over http only to the person's own network. A name is never trusted by its shape: it is resolved just before the first
// keyed request, and every address it gives must be own-network (below). https always passes.
// keyTransportOk stays as it was for the other providers.
//
// An own-network address: loopback, private (RFC 1918), link-local, unique local (fc00::/7, which holds Tailscale's IPv6
// range) or 100.64.0.0/10 (the tailnet); an IPv4-mapped IPv6 address by its IPv4 part. Not 0.0.0.0, not NAT64 (64:ff9b::/96).
bool ownNetworkAddress(const QHostAddress &address);
// An unspecified address (0.0.0.0, ::, ::ffff:0.0.0.0) is a destination that reaches only this host, so it is allowed as one.
//
// Calls done(true) when the key may be sent to `url` (always from the event loop, never inside this call). Resolves
// a host that is not an address literal; any address or a failed lookup that is not own-network gives false.
void checkKeyMayGoInClear(const QUrl &url, std::function<void(bool)> done);
// Whether the verdict needs no lookup, and what it is: https, or an http address literal.
std::optional<bool> keyMayGoInClearWithoutLookup(const QUrl &url);
// The verdict for one host, remembered for 60 s (Qt's host cache lifetime): a provider that outlives it looks again, because
// a name may be moved to another address meanwhile.
constexpr qint64 kClearKeyTtlMs = 60 * 1000;
class ClearKeyGate {
public:
    // The key may go to `url` with no lookup: https, an own-network literal, or a host verified less than 60 s ago.
    bool verified(const QUrl &url) const;
    // As checkKeyMayGoInClear, remembering a pass.
    void check(const QUrl &url, std::function<void(bool)> done);

private:
    struct Verdict {
        QString origin;
        qint64 atMs = 0;
    };
    std::shared_ptr<Verdict> m_verdict = std::make_shared<Verdict>(); // shared with a lookup that outlives the gate
};
// A key in clear text must never take a detour: Qt honours http_proxy and the system's proxy, so an http:// address could go through a
// remote proxy that reads the key. This gives the manager a proxy factory that answers "no proxy" for an http:// URL (the address was
// judged own-network above) and leaves every other URL to the application's own proxy settings. Set it on a manager that talks to a
// helper.
void noProxyForClearText(QNetworkAccessManager &network);
// The same rule for every manager of the process (a provider's own, a loopback http one): main and the command line call it once, right
// after the application object exists. A manager that talks to a helper still sets its own (noProxyForClearText), so a test or a library
// user without main gets the rule too. Every other URL follows the system's proxy configuration.
void installClearTextRuleForApplication();
// The proxy that would be used for `url` under that rule (for tests).
QNetworkProxy proxyForUrlUnderClearTextRule(const QUrl &url);
// The clock the gate reads (ms), for tests. Empty restores the system's.
void setClockForTest(std::function<qint64()> clock);
// A resolver of host names, for tests: calls back with the addresses (empty: not found). Empty restores QHostInfo's.
using Resolver = std::function<void(const QString &host, std::function<void(const QList<QHostAddress> &)>)>;
void setResolverForTest(Resolver resolver);

} // namespace remote
} // namespace fugue
