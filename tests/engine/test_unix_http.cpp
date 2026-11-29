// Phase 0 of the SSH host provider: Qt's `unix+http` scheme (QNetworkAccessManager over a local Unix socket) carries what Fugue sends a
// helper: GETs, POSTs with a body, a streamed download (`GET blob/<sha>`) and a chunked upload (`upload_chunk`, Content-Length).
// The server is a local Unix-socket HTTP server (fake_http.h), the same way the tunnel's end looks to Fugue.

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
    QNetworkAccessManager m_network;

    QNetworkRequest requestFor(const QString &path) const {
        QNetworkRequest request(QUrl(QStringLiteral("unix+http://localhost") + path));
        request.setAttribute(QNetworkRequest::FullLocalServerNameAttribute, m_socket);
        request.setRawHeader("Authorization", "Bearer k");
        return request;
    }
    // An event loop, not QTest::qWaitFor: that one polls every few ms, which made a 16 MB upload look slow (1.5 MB/s) when it takes 50 ms.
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
        remote::noProxyForClearText(m_network);
        m_server.on("GET", "/fugue/v1/ping", [](const HttpRequest &) { return HttpResponse{200, "{\"ok\":true}"}; });
        m_server.on("POST", "/fugue/v1/echo", [](const HttpRequest &request) { return HttpResponse{200, request.body}; });
        m_server.on("GET", "/fugue/v1/blob/abc", [](const HttpRequest &) {
            return HttpResponse{200, QByteArray(9 << 20, 'x'), "application/octet-stream"};
        });
        m_server.on("POST", "/fugue/v1/upload_chunk", [](const HttpRequest &request) {
            return HttpResponse{200, "{\"received\":" + QByteArray::number(request.body.size()) + "}"};
        });
    }

    void aGetAnswers() {
        QNetworkReply *reply = m_network.get(requestFor(QStringLiteral("/fugue/v1/ping")));
        QVERIFY(done(reply));
        QCOMPARE(reply->error(), QNetworkReply::NoError);
        QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
        QCOMPARE(reply->readAll(), QByteArray("{\"ok\":true}"));
        reply->deleteLater();
    }

    void aPostCarriesItsBodyAndHeaders() {
        m_server.clearRequests();
        QNetworkRequest request = requestFor(QStringLiteral("/fugue/v1/echo"));
        request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
        QNetworkReply *reply = m_network.sendCustomRequest(request, "POST", QByteArrayLiteral("{\"a\":1}"));
        QVERIFY(done(reply));
        QCOMPARE(reply->readAll(), QByteArray("{\"a\":1}"));
        QCOMPARE(m_server.requests().size(), 1);
        QCOMPARE(m_server.requests().first().headers.value("authorization"), QByteArray("Bearer k"));
        QCOMPARE(m_server.requests().first().path, QByteArray("/fugue/v1/echo"));
        reply->deleteLater();
    }

    void aDownloadStreamsIntoItsReader() {
        QNetworkReply *reply = m_network.get(requestFor(QStringLiteral("/fugue/v1/blob/abc")));
        qint64 got = 0;
        int reads = 0;
        connect(reply, &QIODevice::readyRead, reply, [&] {
            got += reply->readAll().size();
            ++reads;
        });
        QVERIFY(done(reply));
        got += reply->readAll().size();
        QCOMPARE(reply->error(), QNetworkReply::NoError);
        QCOMPARE(got, qint64(9 << 20));
        QVERIFY2(reads > 1, "the body came in one piece, not streamed");
        reply->deleteLater();
    }

    void anUploadChunkSendsItsContentLength() {
        m_server.clearRequests();
        const QByteArray chunk(16 << 20, 'u');
        QNetworkRequest request = requestFor(QStringLiteral("/fugue/v1/upload_chunk"));
        request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/octet-stream"));
        request.setTransferTimeout(30000);
        QNetworkReply *reply = m_network.sendCustomRequest(request, "POST", chunk);
        QVERIFY(done(reply));
        QCOMPARE(reply->readAll(), QByteArray("{\"received\":16777216}"));
        QCOMPARE(m_server.requests().first().headers.value("content-length"), QByteArray("16777216"));
        reply->deleteLater();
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

    void aMissingSocketIsAConnectionError() {
        // The connection cache is keyed by the URL's host, not by the socket: a session's URL host is its own (ssh_session.cpp), or a
        // request for a dead socket would be answered by the live connection of another one.
        QNetworkRequest request(QUrl(QStringLiteral("unix+http://other/fugue/v1/ping")));
        request.setAttribute(QNetworkRequest::FullLocalServerNameAttribute, m_dir.filePath(QStringLiteral("gone")));
        QNetworkReply *reply = m_network.get(request);
        QVERIFY(done(reply));
        QVERIFY(reply->error() != QNetworkReply::NoError);
        QCOMPARE(reply->error(), QNetworkReply::HostNotFoundError);
        QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 0);
        reply->deleteLater();
    }
};

QTEST_MAIN(TestUnixHttp)
#include "test_unix_http.moc"
