// The chunked upload of a paired helper's job inputs (RemoteHelperProvider, helper/README.md "Uploads").
//
// Seam: the Provider interface against a fake host that implements upload_begin, upload_chunk and upload_end on loopback, hashing the
// bytes as they arrive (it keeps none of them). The large input is a sparse file: its size is on disk, not in memory.

#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrlQuery>
#include <QtTest>

#include "engine/providers.h"
#include "engine/remote_helper_provider.h"
#include "fake_http.h"
#include "provider_support.h"

using namespace fugue;
using fugue::test::await;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

const QByteArray kKey = "tailnet-key-0123";

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }
QJsonObject parsed(const QByteArray &body) { return QJsonDocument::fromJson(body).object(); }

HttpResponse failure(int status, const QString &code, const QString &message) {
    return HttpResponse{status, json({{"error", QJsonObject{{"code", code}, {"message", message}}}})};
}

// A host with the upload: one upload at a time, by sha256; `holdChunkAfter` leaves the chunk that would pass that many bytes unanswered.
struct UploadHost {
    FakeHttpServer server;
    QString sha;
    qint64 size = 0;
    qint64 received = 0;
    QCryptographicHash hash{QCryptographicHash::Sha256};
    QStringList blobs;
    qint64 holdChunkAfter = -1;
    int chunks = 0;
    bool upload = true; // describe lists it
    qint64 chunkMost = 33554432;
    int dropCancels = 0; // the first n upload_cancel requests lose their connection unanswered

    UploadHost() {
        server.setRecordedBodyLimit(1 << 20);
        server.listen();
        keyed("describe", [this](const QJsonObject &) {
            QJsonObject described{{"protocol", 1}, {"engine", "sdcpp"}, {"shares_filesystem", false}, {"host", "gx10"},
                                  {"capabilities", QJsonArray{"latent.sample"}},
                                  {"operations", upload ? QJsonArray{"models", "upload"} : QJsonArray{"models"}}};
            if (upload)
                described.insert("upload", QJsonObject{{"chunk_most", double(chunkMost)}});
            return HttpResponse{200, json(described)};
        });
        keyed("upload_begin", [this](const QJsonObject &body) {
            if (blobs.contains(body.value("sha256").toString()))
                return HttpResponse{200, json({{"id", body.value("sha256")}, {"state", "done"}, {"received", body.value("size")}, {"size", body.value("size")}})};
            if (sha != body.value("sha256").toString()) {
                sha = body.value("sha256").toString();
                size = qint64(body.value("size").toDouble());
                received = 0;
                hash.reset();
            }
            return HttpResponse{200, json({{"id", sha}, {"state", "receiving"}, {"received", double(received)}, {"size", double(size)}})};
        });
        server.on("POST", "/fugue/v1/upload_chunk", [this](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return failure(401, "unauthorized", "Bad key.");
            const QUrlQuery query(QString::fromLatin1(request.query));
            if (query.queryItemValue("id") != sha || query.queryItemValue("offset").toLongLong() != received)
                return failure(409, "upload_offset", "Not there.");
            if (request.headers.value("content-type") != "application/octet-stream")
                return failure(400, "input_invalid", "Not bytes.");
            ++chunks;
            if (holdChunkAfter >= 0 && received + request.body.size() > holdChunkAfter) {
                HttpResponse held;
                held.hold = true;
                return held;
            }
            hash.addData(request.body);
            received += request.body.size();
            return HttpResponse{200, json({{"id", sha}, {"received", double(received)}, {"size", double(size)}})};
        });
        keyed("upload_end", [this](const QJsonObject &) {
            if (received != size || QString::fromLatin1(hash.result().toHex()) != sha)
                return failure(400, "upload_hash_mismatch", "No.");
            blobs.append(sha);
            return HttpResponse{200, json({{"id", sha}, {"state", "done"}, {"blob", sha}, {"size", double(size)}})};
        });
        server.on("POST", "/fugue/v1/upload_cancel", [this](const HttpRequest &) {
            HttpResponse answer{200, R"({"state":"cancelled"})"};
            answer.drop = dropCancels-- > 0;
            return answer;
        });
        keyed("submit", [](const QJsonObject &) { return HttpResponse{200, R"({"job":"7"})"}; });
        keyed("status", [](const QJsonObject &) { return HttpResponse{200, R"({"state":"running","progress":0.5,"stage":"sample"})"}; });
        keyed("cancel", [](const QJsonObject &) { return HttpResponse{200, R"({"state":"cancelled"})"}; });
    }

    void keyed(const QByteArray &op, std::function<HttpResponse(const QJsonObject &)> handler) {
        server.on("POST", "/fugue/v1/" + op, [handler](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return failure(401, "unauthorized", "Bad key.");
            return handler(parsed(request.body));
        });
    }
    int count(const QByteArray &op) const { return int(server.requestsTo("POST", "/fugue/v1/" + op).size()); }
    QJsonObject last(const QByteArray &op) const {
        const QList<HttpRequest> sent = server.requestsTo("POST", "/fugue/v1/" + op);
        return sent.isEmpty() ? QJsonObject() : parsed(sent.last().body);
    }
};

// Waits for `done` in a running event loop: the fake host shares this thread, and QTRY's sleeps between its looks would let it read
// a 16 MB chunk at a crawl.
bool spin(const std::function<bool()> &done, int ms = 10000) {
    QEventLoop loop;
    QTimer look;
    look.setInterval(1);
    QObject::connect(&look, &QTimer::timeout, &loop, [&] {
        if (done())
            loop.quit();
    });
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    look.start();
    if (!done())
        loop.exec();
    return done();
}

QString shaOfFile(const QString &path) {
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? QString::fromLatin1(hash.result().toHex()) : QString();
}

} // namespace

class TestRemoteHelperUpload : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    std::shared_ptr<RemoteHelperProvider> provider(const UploadHost &host) const {
        ProviderInstance made;
        made.name = QStringLiteral("gx10");
        made.type = QStringLiteral("fugue-helper");
        made.address = QString::fromLatin1(host.server.origin());
        made.key = QString::fromLatin1(kKey);
        const Result<std::shared_ptr<Provider>> created = createProvider(made);
        return created ? std::dynamic_pointer_cast<RemoteHelperProvider>(created.value()) : nullptr;
    }

    // A sparse file of `size` bytes with a few bytes written, so its hash is not that of zeros.
    QString sparse(const QString &name, qint64 size) const {
        const QString path = m_dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || !file.resize(size))
            return {};
        for (const qint64 at : {qint64(0), size / 3, size - 4}) {
            file.seek(at);
            file.write("fugu");
        }
        return path;
    }

    JobRequest sample(const QString &conditioning) const {
        JobRequest request;
        request.capability = QStringLiteral("latent.sample");
        request.params = QJsonObject{{"seed", 7}};
        request.inputs = QJsonObject{{"conditioning", QJsonObject{{"path", conditioning}}}};
        request.outputDir = m_dir.path();
        return request;
    }

private slots:
    // The owner's case (#735): 245 MB of conditioning for a sampler on the host goes by upload, then the job names the blob.
    void aLargeInputGoesByUploadThenByBlob() {
        UploadHost host;
        auto helper = provider(host);
        QVERIFY(helper);
        const QString conditioning = sparse(QStringLiteral("conditioning.bin"), qint64(245) << 20);
        QVERIFY(!conditioning.isEmpty());
        const QString sha = shaOfFile(conditioning);
        QStringList messages;
        connect(helper.get(), &Provider::statusChanged, this, [&messages](const QString &, const JobStatus &status) {
            if (!status.message.isEmpty())
                messages.append(status.message + QStringLiteral(" %1").arg(qRound(status.progress * 100)));
        });
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(conditioning), reply); });
        QVERIFY2(job.ok(), qPrintable(job.ok() ? QString() : job.error().message));
        QVERIFY(job.value().startsWith(QLatin1String("upload-"))); // the provider's own id while the files go
        QVERIFY(spin([&] { return host.count("submit") == 1; }));
        QCOMPARE(host.last("upload_begin").value("sha256").toString(), sha);
        QCOMPARE(qint64(host.last("upload_begin").value("size").toDouble()), qint64(245) << 20);
        QCOMPARE(host.blobs, QStringList{sha});
        QCOMPARE(host.chunks, 245 / 16 + 1); // chunks of 16 MB
        const QJsonObject input = host.last("submit").value("inputs").toObject().value("conditioning").toObject();
        QCOMPARE(input, (QJsonObject{{"blob", sha}, {"format", "conditioning"}}));
        QVERIFY(host.server.requestsTo("POST", "/fugue/v1/submit").last().body.size() < 1000); // no bytes inline
        QVERIFY(messages.contains(QStringLiteral("Sending 245 MB to gx10… 0")));
        QVERIFY(messages.size() > 10); // one per chunk at least
        // The job is the host's now: its status comes from there, under the same id.
        QVERIFY(spin([&] { return host.count("status") > 0; }));
        QCOMPARE(host.last("status").value("job").toString(), QStringLiteral("7"));
        const Result<JobStatus> now = await<JobStatus>([&](Reply<JobStatus> reply) { helper->status(job.value(), reply); });
        QVERIFY(now.ok());

        // The same content again is "already have it": begun, not sent.
        const int chunks = host.chunks;
        const Result<QString> again = await<QString>([&](Reply<QString> reply) { helper->submit(sample(conditioning), reply); });
        QVERIFY(again.ok());
        QVERIFY(spin([&] { return host.count("submit") == 2; }));
        QCOMPARE(host.chunks, chunks);
    }

    // Small inputs stay inline, as before, and nothing is asked of describe for them.
    void aSmallInputStaysInline() {
        UploadHost host;
        auto helper = provider(host);
        const QString path = m_dir.filePath(QStringLiteral("small.bin"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("tiny");
        file.close();
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QCOMPARE(job.value(), QStringLiteral("7"));
        QCOMPARE(host.last("submit").value("inputs").toObject().value("conditioning").toObject().value("data").toString(), QStringLiteral("dGlueQ=="));
        QCOMPARE(host.count("upload_begin") + host.count("describe"), 0);
    }

    // A host whose describe has no upload gets the file inline (the RunPod guard is test_runpod's).
    void aHelperWithoutTheUploadGetsTheFileInline() {
        UploadHost host;
        host.upload = false;
        auto helper = provider(host);
        helper->setUploadThreshold(1000);
        const QString path = sparse(QStringLiteral("old.bin"), 5000);
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QCOMPARE(host.count("upload_begin"), 0);
        QVERIFY(host.last("submit").value("inputs").toObject().value("conditioning").toObject().contains("data"));
    }

    // Cancel while a chunk is out: the upload stops, nothing is submitted, the job is cancelled.
    void cancelStopsTheUpload() {
        UploadHost host;
        host.holdChunkAfter = qint64(32) << 20; // the third chunk never answers
        auto helper = provider(host);
        const QString path = sparse(QStringLiteral("cancel.bin"), qint64(64) << 20);
        JobStatus last;
        connect(helper.get(), &Provider::statusChanged, this, [&last](const QString &, const JobStatus &status) { last = status; });
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QVERIFY(spin([&] { return host.chunks == 3; }));
        const Result<QString> cancelled = await<QString>([&](Reply<QString> reply) { helper->cancel(job.value(), reply); });
        QCOMPARE(cancelled.value(), QStringLiteral("cancelled"));
        QCOMPARE(last.state, QStringLiteral("cancelled"));
        spin([] { return false; }, 100);
        QCOMPARE(host.chunks, 3);
        QCOMPARE(host.count("upload_end") + host.count("submit"), 0);
        QCOMPARE(host.count("upload_cancel"), 1); // the host drops the part: an abandoned upload holds no slot
        QCOMPARE(host.last("upload_cancel").value("id").toString(), shaOfFile(path));
    }

    // A cancel that is lost on the way (the aborted chunk's connection closes) is sent again, and the run's own cancel does not wait for it.
    void aLostCancelIsSentAgain() {
        RemoteHelperProvider::setTimingForTest(0, 20);
        UploadHost host;
        host.holdChunkAfter = qint64(32) << 20;
        host.dropCancels = 1;
        auto helper = provider(host);
        const QString path = sparse(QStringLiteral("lost.bin"), qint64(64) << 20);
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QVERIFY(spin([&] { return host.chunks == 3; }));
        const Result<QString> cancelled = await<QString>([&](Reply<QString> reply) { helper->cancel(job.value(), reply); });
        QCOMPARE(cancelled.value(), QStringLiteral("cancelled"));
        QVERIFY(spin([&] { return host.count("upload_cancel") == 2; }));
        spin([] { return false; }, 150);
        QCOMPARE(host.count("upload_cancel"), 2); // the second was answered: no third
        RemoteHelperProvider::setTimingForTest(0, 0);
    }

    // A host that is gone gets the cancel a few times and no more; a provider destroyed in the middle takes the resends with it.
    void aCancelToAGoneHostStopsAfterTheCap() {
        RemoteHelperProvider::setTimingForTest(0, 20);
        for (const bool destroyed : {false, true}) {
            UploadHost host;
            host.holdChunkAfter = qint64(32) << 20;
            host.dropCancels = 1000;
            auto helper = provider(host);
            const QString path = sparse(QStringLiteral("gone.bin"), qint64(64) << 20);
            const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
            QVERIFY(job.ok());
            QVERIFY(spin([&] { return host.chunks == 3; }));
            const Result<QString> cancelled = await<QString>([&](Reply<QString> reply) { helper->cancel(job.value(), reply); });
            QCOMPARE(cancelled.value(), QStringLiteral("cancelled"));
            if (destroyed) {
                QVERIFY(spin([&] { return host.count("upload_cancel") >= 1; }));
                helper.reset();
                const int seen = host.count("upload_cancel");
                spin([] { return false; }, 150);
                QVERIFY(host.count("upload_cancel") <= seen + 1); // one may have been out; none after
                continue;
            }
            QVERIFY(spin([&] { return host.count("upload_cancel") == 4; }));
            spin([] { return false; }, 150);
            QCOMPARE(host.count("upload_cancel"), 4);
        }
        RemoteHelperProvider::setTimingForTest(0, 0);
    }

    // The id is the content's hash: the file submitted again at once is not hit by the resend of the cancel before it. The new upload
    // is held on a chunk, so it is going on when the resend is due.
    void aResendDoesNotDropAnUploadBegunAgain() {
        RemoteHelperProvider::setTimingForTest(0, 400);
        UploadHost host;
        host.chunkMost = qint64(4) << 20; // a small file, quick to hash: the new upload has begun well before the resend
        host.holdChunkAfter = qint64(4) << 20;
        host.dropCancels = 1000;
        auto helper = provider(host);
        const QString path = sparse(QStringLiteral("again.bin"), qint64(8) << 20);
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QVERIFY(spin([&] { return host.chunks == 2; }));
        QVERIFY(await<QString>([&](Reply<QString> reply) { helper->cancel(job.value(), reply); }).ok());
        QVERIFY(spin([&] { return host.count("upload_cancel") == 1; })); // dropped, to be sent again in 400 ms
        const Result<QString> again = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(again.ok());
        QVERIFY(spin([&] { return host.chunks > 2; })); // the new upload sent a chunk, which is held
        spin([] { return false; }, 600);
        QCOMPARE(host.count("upload_cancel"), 1);
        RemoteHelperProvider::setTimingForTest(0, 0);
    }

    // A chunk the host lost: the provider asks where the host is and goes on from there.
    void aRefusedChunkIsResumedFromTheHostsCount() {
        UploadHost host;
        auto helper = provider(host);
        helper->setUploadThreshold(1000);
        int refusals = 1;
        host.server.on("POST", "/fugue/v1/upload_status", [&host](const HttpRequest &) {
            return HttpResponse{200, json({{"id", host.sha}, {"state", "receiving"}, {"received", double(host.received)}, {"size", double(host.size)}})};
        });
        const QString path = sparse(QStringLiteral("resume.bin"), 3000);
        // The first chunk is refused once, as by a proxy that cut it (a 502).
        auto chunkHandler = [&host, &refusals](const HttpRequest &request) {
            if (refusals-- > 0)
                return HttpResponse{502, "bad gateway", "text/plain"};
            const QUrlQuery query(QString::fromLatin1(request.query));
            if (query.queryItemValue("offset").toLongLong() != host.received)
                return failure(409, "upload_offset", "Not there.");
            host.hash.addData(request.body);
            host.received += request.body.size();
            return HttpResponse{200, json({{"id", host.sha}, {"received", double(host.received)}, {"size", double(host.size)}})};
        };
        host.server.on("POST", "/fugue/v1/upload_chunk", chunkHandler);
        const Result<QString> job = await<QString>([&](Reply<QString> reply) { helper->submit(sample(path), reply); });
        QVERIFY(job.ok());
        QVERIFY(spin([&] { return host.count("submit") == 1; }));
        QCOMPARE(host.count("upload_status"), 1);
        QCOMPARE(host.blobs.size(), 1);
    }
};

QTEST_GUILESS_MAIN(TestRemoteHelperUpload)
#include "test_remote_helper_upload.moc"
