#pragma once

// A minimal HTTP/1.1 server for provider tests. It listens on a free loopback port, answers each
// request from a handler keyed by method and path, and records what it was sent. One request per
// connection; every answer closes the connection. Never point a test at a real server.

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace fugue::test {

struct HttpRequest {
    QByteArray method;
    QByteArray path;  // as sent, with its query
    QByteArray query; // after "?", when there is one
    QHash<QByteArray, QByteArray> headers; // names in lower case
    QByteArray body;
};

struct HttpResponse {
    int status = 200;
    QByteArray body;
    QByteArray contentType = "application/json";
    // Never answered: the connection stays open with nothing sent, as a server that is still
    // working on the request.
    bool hold = false;
    // Sends the headers (Content-Length of the whole body) and only this many bytes of the body,
    // then drops the connection: a break in the middle of a download. -1: the whole body.
    qsizetype cutAfter = -1;
    // More header lines, each "Name: value".
    QList<QByteArray> headers{};
    // An answer that goes on: the headers (with no length) and `body`, and the connection stays open for push() until endStreams().
    bool stream = false;
    // The connection is closed with nothing sent, as when it breaks on the way. (Last: responses are written by position.)
    bool drop = false;
};

class FakeHttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest &)>;

    FakeHttpServer() {
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection())
                accept(socket);
        });
    }

    bool listen() { return m_server.listen(QHostAddress::LocalHost, 0); }
    // On an address of this computer other than the loopback (a fake paired host that the code under test takes for another machine).
    bool listenOn(const QHostAddress &address) { return m_server.listen(address, 0); }
    // Listens on a Unix socket at `path` instead (the ssh tunnel's end, tests/engine/test_ssh_session.cpp). It is the same server: the
    // handlers and the recorded requests are shared.
    bool listenLocal(const QString &path) {
        QLocalServer::removeServer(path);
        m_local.setSocketOptions(QLocalServer::UserAccessOption);
        QObject::connect(&m_local, &QLocalServer::newConnection, &m_local, [this] {
            while (QLocalSocket *socket = m_local.nextPendingConnection())
                accept(socket);
        });
        return m_local.listen(path);
    }
    // Stops listening, so new connections are refused, as by a server that died.
    void close() { m_server.close(); }
    quint16 port() const { return m_server.serverPort(); }
    QByteArray origin() const { return "http://127.0.0.1:" + QByteArray::number(port()); }

    void on(const QByteArray &method, const QByteArray &path, Handler handler) {
        m_handlers.insert(method + ' ' + path, std::move(handler));
    }

    // Bodies over `bytes` are handed to their handler but recorded empty (an upload test sends hundreds of MB). -1: all are kept.
    void setRecordedBodyLimit(qsizetype bytes) { m_bodyLimit = bytes; }

    // Sends more of every stream open now; ends them all, as a server that finished (or died) does.
    void push(const QByteArray &bytes) {
        for (const QPointer<QIODevice> &open : std::as_const(m_streams))
            if (open)
                open->write(bytes);
    }
    void endStreams() {
        for (const QPointer<QIODevice> &open : std::exchange(m_streams, {}))
            if (auto *socket = qobject_cast<QTcpSocket *>(open.data()))
                socket->disconnectFromHost();
            else if (auto *local = qobject_cast<QLocalSocket *>(open.data()))
                local->disconnectFromServer();
    }
    // The streams the other side has not closed.
    int openStreams() const {
        return int(std::count_if(m_streams.cbegin(), m_streams.cend(), [](const QPointer<QIODevice> &open) { return open && open->isOpen(); }));
    }

    const QList<HttpRequest> &requests() const { return m_requests; }
    void clearRequests() { m_requests.clear(); }
    QList<HttpRequest> requestsTo(const QByteArray &method, const QByteArray &path) const {
        QList<HttpRequest> found;
        for (const HttpRequest &request : m_requests)
            if (request.method == method && request.path == path)
                found.append(request);
        return found;
    }

private:
    template <typename Socket> void accept(Socket *socket) {
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &Socket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &Socket::readyRead, socket, [this, socket, buffer] {
            buffer->append(socket->readAll());
            const qsizetype end = buffer->indexOf("\r\n\r\n");
            if (end < 0)
                return;
            HttpRequest request;
            const QList<QByteArray> lines = buffer->left(end).split('\n');
            const QList<QByteArray> start = lines.first().trimmed().split(' ');
            request.method = start.value(0);
            request.path = start.value(1);
            const qsizetype mark = request.path.indexOf('?');
            if (mark >= 0)
                request.query = request.path.mid(mark + 1);
            for (qsizetype i = 1; i < lines.size(); ++i) {
                const qsizetype colon = lines.at(i).indexOf(':');
                if (colon > 0)
                    request.headers.insert(lines.at(i).left(colon).trimmed().toLower(),
                                           lines.at(i).mid(colon + 1).trimmed());
            }
            const qsizetype length = request.headers.value("content-length", "0").toLongLong();
            if (buffer->size() < end + 4 + length)
                return;
            request.body = buffer->mid(end + 4, length);
            buffer->clear();
            m_requests.append(request);
            if (m_bodyLimit >= 0 && request.body.size() > m_bodyLimit)
                m_requests.last().body.clear();
            // A handler for the path with its query, else for the path alone.
            auto handler = m_handlers.constFind(request.method + ' ' + request.path);
            if (handler == m_handlers.constEnd() && mark >= 0)
                handler = m_handlers.constFind(request.method + ' ' + request.path.left(mark));
            const HttpResponse response = handler == m_handlers.constEnd()
                                              ? HttpResponse{404, "{\"error\":\"not found\"}"}
                                              : (*handler)(request);
            if (response.hold)
                return;
            if (response.drop) {
                if constexpr (std::is_same_v<Socket, QLocalSocket>)
                    socket->disconnectFromServer();
                else
                    socket->disconnectFromHost();
                return;
            }
            QByteArray reply = "HTTP/1.1 " + QByteArray::number(response.status) + " X\r\n" +
                               "Content-Type: " + response.contentType + "\r\n";
            if (!response.stream)
                reply += "Content-Length: " + QByteArray::number(response.body.size()) + "\r\n";
            for (const QByteArray &header : response.headers)
                reply += header + "\r\n";
            reply += "Connection: close\r\n\r\n";
            reply += response.cutAfter >= 0 ? response.body.left(response.cutAfter) : response.body;
            socket->write(reply);
            if (response.stream) {
                m_streams.append(QPointer<QIODevice>(socket));
                return;
            }
            // A cut body ends the same way: the client finds the connection closed short of its
            // Content-Length.
            if constexpr (std::is_same_v<Socket, QLocalSocket>)
                socket->disconnectFromServer();
            else
                socket->disconnectFromHost();
        });
    }

    QTcpServer m_server;
    QLocalServer m_local;
    QHash<QByteArray, Handler> m_handlers;
    QList<HttpRequest> m_requests;
    qsizetype m_bodyLimit = -1;
    QList<QPointer<QIODevice>> m_streams;
};

} // namespace fugue::test
