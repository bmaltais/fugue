// The SSH host provider's requests go over Qt's `unix+http` scheme (QNetworkAccessManager over a local Unix socket): no proxy ever
// sees one. The server is a local Unix-socket HTTP server (fake_http.h), the same way the tunnel's end looks to Fugue.

#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/remote_request.h"
#include "fake_http.h"

using namespace fugue;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

class TestUnixHttp : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_dir;
    QString m_socket;
    FakeHttpServer m_server;

    QNetworkRequest requestFor(const QString &path) const {
        QNetworkRequest request(QUrl(QStringLiteral("unix+http://localhost") + path));
        request.setAttribute(QNetworkRequest::FullLocalServerNameAttribute, m_socket);
        request.setRawHeader("Authorization", "Bearer k");
        return request;
    }
    bool done(QNetworkReply *reply) {
        if (reply->isFinished())
            return true;
        QEventLoop loop;
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        loop.exec();
        return reply->isFinished();
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        m_socket = m_dir.filePath(QStringLiteral("s"));
        QVERIFY(m_server.listenLocal(m_socket));
        m_server.on("GET", "/fugue/v1/ping", [](const HttpRequest &) { return HttpResponse{200, "{\"ok\":true}"}; });
    }

    void aProxyIsNotUsed() {
        // The key goes to a local socket, never through a proxy, even one set for the whole application or for the manager.
        QNetworkAccessManager proxied;
        proxied.setProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 1));
        remote::noProxyForClearText(proxied);
        QNetworkReply *reply = proxied.get(requestFor(QStringLiteral("/fugue/v1/ping")));
        QVERIFY(done(reply));
        QCOMPARE(reply->error(), QNetworkReply::NoError);
        reply->deleteLater();
        QCOMPARE(remote::proxyForUrlUnderClearTextRule(QUrl(QStringLiteral("unix+http://localhost/x"))).type(), QNetworkProxy::NoProxy);
    }
};

QTEST_MAIN(TestUnixHttp)
#include "test_unix_http.moc"
