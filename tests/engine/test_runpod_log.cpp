// The RunPod pod's log stream (spec 8.12): the SSE parser, the line cleaning, and RunPodLog against a fake transport (chunks, a drop and
// the reconnect with Last-Event-ID, a 429 with Retry-After, a 404 that stops it, stop() that cancels), plus the Qt transport on loopback.
// No network and no real key.

#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/runpod.h"
#include "engine/runpod_log.h"

using namespace fugue;

namespace {

// What a fake connection saw and what the test can make it say.
struct Wire {
    QUrl url;
    QByteArray bearer;
    QByteArray lastEventId;
    RunPodSseTransport::Callbacks calls;
    bool cancelled = false;
};

class FakeTransport : public RunPodSseTransport {
public:
    explicit FakeTransport(std::shared_ptr<Wire> wire) : m_wire(std::move(wire)) {}
    void open(const QUrl &url, const QByteArray &bearer, const QByteArray &lastEventId, Callbacks callbacks) override {
        m_wire->url = url;
        m_wire->bearer = bearer;
        m_wire->lastEventId = lastEventId;
        m_wire->calls = std::move(callbacks);
    }
    void cancel() override { m_wire->cancelled = true; }

private:
    std::shared_ptr<Wire> m_wire;
};

QByteArray sse(const QByteArray &id, const QByteArray &source, const QByteArray &line) {
    return "id: " + id + "\ndata: {\"ts\":\"2026-06-01T12:02:03Z\",\"source\":\"" + source + "\",\"line\":\"" + line + "\"}\n\n";
}

} // namespace

class TestRunPodLog : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QList<std::shared_ptr<Wire>> m_wires;
    std::unique_ptr<RunPodLog> m_log;
    QList<RunPodLogLine> m_lines;
    QList<int> m_retries;

    void make(int tail = 500) {
        RunPodLog::Options options;
        options.apiBase = QStringLiteral("https://api.example.test/v2");
        options.apiKey = [path = m_dir.filePath("secrets.json")] { return RunPodSecrets(path).apiKey(); };
        options.tail = tail;
        options.timeScale = 0.001; // a 1 s backoff is 1 ms
        m_wires.clear();
        m_lines.clear();
        m_retries.clear();
        m_log = std::make_unique<RunPodLog>(options, [this] {
            m_wires.append(std::make_shared<Wire>());
            return std::make_unique<FakeTransport>(m_wires.last());
        });
        connect(m_log.get(), &RunPodLog::line, this, [this](const RunPodLogLine &line) { m_lines.append(line); });
        connect(m_log.get(), &RunPodLog::retryScheduled, this, [this](int ms) { m_retries.append(ms); });
    }

private slots:
    void initTestCase() { QVERIFY(RunPodSecrets(m_dir.filePath("secrets.json")).setApiKey("rpa_TESTKEY").isEmpty()); }

    void parserHandlesChunksCrlfCommentsAndMultilineData() {
        SseParser parser;
        QList<SseEvent> got;
        const QByteArray stream = ": keep-alive\r\nid: a/1\r\ndata:one\r\ndata: two\r\n\r\nid:b/2\rdata: x\r\r\ndata:\n\nid: c/3\n\n";
        for (const char c : stream) // one byte at a time: every cut is a cut
            got += parser.feed(QByteArray(1, c));
        QCOMPARE(got.size(), 3);
        QCOMPARE(got[0].id, QByteArray("a/1"));
        QCOMPARE(got[0].data, QByteArray("one\ntwo"));
        QCOMPARE(got[1].id, QByteArray("b/2"));
        QCOMPARE(got[1].data, QByteArray("x"));
        QCOMPARE(got[2].data, QByteArray()); // `data:` with no value is still data
        QCOMPARE(parser.lastId(), QByteArray("c/3"));
    }

    void linesAreCleanedAndTextOnly() {
        QCOMPARE(RunPodLog::clean(QStringLiteral("\x1b[31mred\x1b[0m ok\x1b]0;title\x07 \x01\x7f\tend")), QStringLiteral("red ok \tend"));
        QVERIFY(RunPodLog::clean(QString(9000, QLatin1Char('x'))).size() <= 4001);
        const RunPodLogLine line = RunPodLog::lineOf(R"({"ts":"2026-06-01T12:02:03Z","source":"system","line":"<b>pull</b>"})");
        QCOMPARE(line.source, QString("system"));
        QCOMPARE(line.text, QString("<b>pull</b>")); // never markup: it is shown as text
        QCOMPARE(line.time, QDateTime(QDate(2026, 6, 1), QTime(12, 2, 3), QTimeZone::UTC));
        QCOMPARE(RunPodLog::lineOf("not json").text, QString("not json"));
    }

    void streamsChunkedEventsThenReconnectsWithLastEventId() {
        make();
        m_log->start("pod123");
        QCOMPARE(m_wires.size(), 1);
        QCOMPARE(m_wires[0]->url.toString(), QString("https://api.example.test/v2/pods/pod123/logs?tail=500"));
        QCOMPARE(m_wires[0]->bearer, QByteArray("rpa_TESTKEY"));
        QVERIFY(m_wires[0]->lastEventId.isEmpty());
        QCOMPARE(m_log->state(), QString("connecting"));
        m_wires[0]->calls.head(200, {});
        QCOMPARE(m_log->state(), QString("streaming"));
        const QByteArray two = sse("2026-06-01T12:02:03Z/000000000001", "container", "hello") + sse("2026-06-01T12:02:04Z/000000000002", "system", "pulling");
        m_wires[0]->calls.data(two.left(40)); // cut inside the first event
        QCOMPARE(m_lines.size(), 0);
        m_wires[0]->calls.data(two.mid(40));
        QCOMPARE(m_lines.size(), 2);
        QCOMPARE(m_lines[0].text, QString("hello"));
        QCOMPARE(m_lines[1].source, QString("system"));

        m_wires[0]->calls.finished(QStringLiteral("connection reset")); // a drop
        QCOMPARE(m_log->state(), QString("waiting"));
        QCOMPARE(m_retries, QList<int>{1000});
        QTRY_COMPARE(m_wires.size(), 2);
        QCOMPARE(m_wires[1]->lastEventId, QByteArray("2026-06-01T12:02:04Z/000000000002"));
        QVERIFY(!m_wires[1]->url.hasQuery()); // a resume names no tail
        m_wires[1]->calls.head(200, {});
        // The server repeats the last event: it is not shown twice. A new one is.
        m_wires[1]->calls.data(sse("2026-06-01T12:02:04Z/000000000002", "system", "pulling") + sse("2026-06-01T12:02:05Z/000000000003", "container", "up"));
        QCOMPARE(m_lines.size(), 3);
        QCOMPARE(m_lines[2].text, QString("up"));
        // A drop after a good connection starts the backoff again from the first wait.
        m_wires[1]->calls.finished({});
        QCOMPARE(m_retries, (QList<int>{1000, 1000}));
        m_log->stop();
        QTest::qWait(20);
        QCOMPARE(m_wires.size(), 2); // the pending reconnect does not happen
        QCOMPARE(m_log->state(), QString());
    }

    void backoffDoublesWhileNothingConnects() {
        make();
        m_log->start("pod123");
        m_wires[0]->calls.head(502, {});
        QTRY_COMPARE(m_wires.size(), 2);
        m_wires[1]->calls.finished(QStringLiteral("no answer"));
        QTRY_COMPARE(m_wires.size(), 3);
        QCOMPARE(m_retries, (QList<int>{1000, 2000}));
    }

    // A stream that opens and closes without a line keeps backing off (no reconnect every second against the shared
    // rate limit); a line resets the wait.
    void anEmptyStreamKeepsBackingOffAndALineResetsIt() {
        make();
        m_log->start("pod123");
        m_wires[0]->calls.head(200, {});
        m_wires[0]->calls.finished({});
        QTRY_COMPARE(m_wires.size(), 2);
        m_wires[1]->calls.head(200, {});
        m_wires[1]->calls.finished({});
        QTRY_COMPARE(m_wires.size(), 3);
        m_wires[2]->calls.head(200, {});
        m_wires[2]->calls.data(sse("2026-06-01T12:02:03Z/000000000001", "container", "up"));
        m_wires[2]->calls.finished({});
        QTRY_COMPARE(m_wires.size(), 4);
        QCOMPARE(m_retries, (QList<int>{1000, 2000, 1000}));
    }

    void tooManyRequestsWaitsForRetryAfter() {
        make();
        m_log->start("pod123");
        m_wires[0]->calls.head(429, "7");
        QCOMPARE(m_log->state(), QString("waiting"));
        QCOMPARE(m_retries, QList<int>{7000});
        QVERIFY(m_wires[0]->cancelled);
        QTRY_COMPARE(m_wires.size(), 2);
    }

    void refusedAnswersStopForGood() {
        for (const int status : {401, 403, 404}) {
            make();
            m_log->start("pod123");
            m_wires[0]->calls.head(status, {});
            QCOMPARE(m_log->state(), QString("refused"));
            QVERIFY(!m_log->problem().isEmpty());
            QVERIFY(!m_log->running());
            m_wires[0]->calls.finished({}); // the body ending later changes nothing
            QTest::qWait(30); // a retry would have come in a few ms
            QCOMPARE(m_wires.size(), 1);
        }
        make();
        QVERIFY(RunPodSecrets(m_dir.filePath("none.json")).apiKey().isEmpty());
        RunPodLog::Options options;
        options.apiBase = QStringLiteral("https://api.example.test/v2");
        options.apiKey = [path = m_dir.filePath("none.json")] { return RunPodSecrets(path).apiKey(); };
        RunPodLog keyless(options, [] { return std::unique_ptr<RunPodSseTransport>(); });
        keyless.start("pod123");
        QCOMPARE(keyless.state(), QString("refused"));
    }

    // The 403 of a key without pods:read says what to do and quotes RunPod's own words.
    void aForbiddenKeyIsToldHowToFixIt() {
        make();
        m_log->start("pod123");
        m_wires[0]->calls.errorBody(R"({"title":"Forbidden","detail":"API key does not have access to this resource"})");
        m_wires[0]->calls.head(403, {});
        QCOMPARE(m_log->state(), QString("refused"));
        QVERIFY2(m_log->problem().contains("HTTP 403: the key lacks pods:read"), qPrintable(m_log->problem()));
        QVERIFY(m_log->problem().contains("Paste a key with read access in Settings > Providers > RunPod."));
        QVERIFY(m_log->problem().contains("RunPod said: API key does not have access to this resource."));
        make();
        m_log->start("pod123");
        m_wires.last()->calls.head(403, {}); // no body: no quote
        QVERIFY(!m_log->problem().contains("RunPod said"));
    }

    // The owner's crash: the real transport, a loopback RunPod that answers 403 with a body. The refusal is reported from inside the
    // reply's `finished`, and the log lets the transport go there: it must not be destroyed under that handler.
    void aRefusalOverTheRealTransportDoesNotCrash() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket] {
                if (!socket->readAll().contains("\r\n\r\n"))
                    return;
                const QByteArray body = R"({"title":"Forbidden","status":403,"detail":"access denied"})";
                socket->write("HTTP/1.1 403 Forbidden\r\nContent-Type: application/problem+json\r\nContent-Length: " + QByteArray::number(body.size()) +
                              "\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
            });
        });
        RunPodLog::Options options;
        options.apiBase = QStringLiteral("http://127.0.0.1:%1/v2").arg(server.serverPort());
        options.apiKey = [path = m_dir.filePath("secrets.json")] { return RunPodSecrets(path).apiKey(); };
        RunPodLog log(options, [] { return makeRunPodSseTransport(); });
        log.start("pod123");
        QTRY_COMPARE(log.state(), QString("refused"));
        QVERIFY2(log.problem().contains("RunPod said: access denied"), qPrintable(log.problem()));
        QTest::qWait(50); // the released transport goes after the handler: still alive, nothing touched freed memory
    }

    void stopCancelsAndIgnoresLateCallbacks() {
        make(0);
        m_log->start("pod123");
        QCOMPARE(m_wires[0]->url.query(), QString("tail=0"));
        m_wires[0]->calls.head(200, {});
        m_log->stop();
        QVERIFY(m_wires[0]->cancelled);
        m_wires[0]->calls.data(sse("a/1", "container", "late"));
        m_wires[0]->calls.finished({});
        QTest::qWait(20);
        QCOMPARE(m_lines.size(), 0);
        QCOMPARE(m_wires.size(), 1);
    }

    // The Qt transport against a loopback server: the head, the bearer and Last-Event-ID it sends, a body in two pieces, a clean close.
    void qtTransportReadsAStream() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QByteArray request;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket, &request] {
                request += socket->readAll();
                if (!request.contains("\r\n\r\n"))
                    return;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n");
                const QByteArray one = "id: a/1\ndata: {\"line\":\"x\"}\n";
                socket->write(QByteArray::number(one.size(), 16) + "\r\n" + one + "\r\n");
                socket->flush();
                QTimer::singleShot(20, socket, [socket] {
                    const QByteArray two = "\n";
                    socket->write(QByteArray::number(two.size(), 16) + "\r\n" + two + "\r\n0\r\n\r\n");
                    socket->flush();
                    socket->disconnectFromHost();
                });
            });
        });
        const std::unique_ptr<RunPodSseTransport> transport = makeRunPodSseTransport();
        int status = 0;
        QByteArray body;
        std::optional<QString> finished;
        RunPodSseTransport::Callbacks calls;
        calls.head = [&](int s, const QByteArray &) { status = s; };
        calls.data = [&](const QByteArray &bytes) { body += bytes; };
        calls.finished = [&](const QString &error) { finished = error; };
        transport->open(QUrl(QStringLiteral("http://127.0.0.1:%1/v2/pods/p/logs?tail=5").arg(server.serverPort())), "secretkey", "a/0", calls);
        QTRY_VERIFY(finished.has_value());
        QCOMPARE(status, 200);
        QCOMPARE(body, QByteArray("id: a/1\ndata: {\"line\":\"x\"}\n\n"));
        QVERIFY(request.contains("GET /v2/pods/p/logs?tail=5 "));
        QVERIFY(request.toLower().contains("authorization: bearer secretkey"));
        QVERIFY(request.toLower().contains("last-event-id: a/0")); // header names are case-blind
        QVERIFY(request.contains("text/event-stream"));
    }
};

QTEST_GUILESS_MAIN(TestRunPodLog)
#include "test_runpod_log.moc"
