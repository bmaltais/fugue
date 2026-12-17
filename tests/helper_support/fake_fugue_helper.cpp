// A stand-in for `fugue-helper --serve` (helper/src/main.cpp) in the engine's tests: the same
// stdio protocol (spec 8.8), one job at a time, but no inference. What a job does comes from
// its params' "fake" object:
//
//   steps (2)       progress lines before it ends, 20 ms apart
//   fail "<code>"   ends with that error instead of a result
//   crash true      exits (code 3) at its first step, as a helper that crashed
//   hold true       runs until it is cancelled
//   ignore_cancel   a cancel changes nothing, and a client that leaves does not stop it (socket mode: the job stays, as a job that
//                   does not stop does in the real helper)
//   stderr "<text>" writes that line to stderr when the job starts
//   frames true     a sample job asked to preview (the submit's "preview") writes output_dir/preview.png
//                   and says so ("preview": PATH) at each step, as the helper does
//
// A finished job writes one file into output_dir, named by what the capability makes
// (conditioning.bin, latent.bin, image.png). The .bin files hold the job's params without
// "fake" as compact JSON, so a file differs whenever what made it does; the image is a 1x1 PNG.
// A decode with a "video_frames" param (a video model) writes video.y4m instead, as the real
// helper does: two 16x16 gray frames at 8 a second. With "fake": {"audio": true} (or FAKE_HELPER_AUDIO set) it also writes audio.wav
// beside it, a quarter second of a 16-bit mono tone, as a helper does for a clip with sound (MiniMax-H3). Other inputs, such as an
// encode's or a sample's "ref_video" and "ref_video_audio", are accepted and not read.
// With FAKE_HELPER_SIZED set, the picture is a gray PNG of the size a real one would have, so that what
// follows can use it (a whole template run, fugue-workflows' bin/verify-templates): a decode's "width" x "height",
// 4x an upscale's input (a video upscale's "frames" folder: each frame into output_dir/frames-out), a restore's input size. A 3D
// reconstruction ends with the error of a helper that has no such operation.
// With FAKE_HELPER_LOG set, it appends "start <pid>", "job <capability>" and "shutdown" lines
// to that file; a submit's "preview" is logged as "preview <mode>".
//
// `--serve --socket PATH [--idle-exit SECONDS]` is the helper's socket mode (helper/src/main.cpp serveSocket): the same protocol
// on a Unix socket, one client at a time (the others wait in the backlog), a client that hangs up has its jobs cancelled and
// forgotten, and the helper ends, removing the socket, after SECONDS with no client and no job, or on shutdown. "client" is
// logged for each client served, "cancelled <capability>" for a running job its client left, "idle exit" and "shutdown".
// The stderr line `fake helper: serving unix:PATH` says it listens. As the real helper does, it flocks `PATH.live` for as long as it
// serves (and does not start when another holds it), logs "cwd <folder>", and ends itself ("stuck exit") when a job its client left
// (ignore_cancel) is still there FAKE_HELPER_STUCK_MS (30000) later. FAKE_HELPER_VANISH_ONCE=<marker file>: the first helper that is
// given a client while the marker does not exist makes it and ends at once, saying nothing, as a helper whose idle exit came in the
// instant a call connected ("vanished").

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLocalServer>
#include <QLocalSocket>
#include <QSocketNotifier>
#include <QTimer>

#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace {

// A 1x1 PNG.
const QByteArray kPng = QByteArray::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==");

// A quarter second of a 16-bit mono 8 kHz tone as a WAV file.
QByteArray tone() {
    constexpr int rate = 8000, samples = rate / 4;
    QByteArray data;
    for (int i = 0; i < samples; ++i) {
        const qint16 value = (i / 20) % 2 ? 8000 : -8000;
        data.append(char(value & 0xff)).append(char((value >> 8) & 0xff));
    }
    const auto le = [](quint32 value, int bytes) {
        QByteArray out;
        for (int i = 0; i < bytes; ++i)
            out.append(char((value >> (8 * i)) & 0xff));
        return out;
    };
    return QByteArray("RIFF") + le(36 + quint32(data.size()), 4) + "WAVEfmt " + le(16, 4) + le(1, 2) + le(1, 2) + le(rate, 4) + le(rate * 2, 4) +
           le(2, 2) + le(16, 2) + "data" + le(quint32(data.size()), 4) + data;
}

QByteArray bigEndian(quint32 value) {
    QByteArray bytes(4, 0);
    for (int i = 0; i < 4; ++i)
        bytes[i] = char(value >> (24 - 8 * i));
    return bytes;
}

quint32 crc32(const QByteArray &bytes) {
    quint32 crc = 0xffffffffu;
    for (const char byte : bytes) {
        crc ^= quint8(byte);
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// An 8-bit RGB PNG of one gray (Core only: no image library is linked).
QByteArray grayPng(int width, int height) {
    const auto chunk = [](const QByteArray &type, const QByteArray &data) {
        return bigEndian(quint32(data.size())) + type + data + bigEndian(crc32(type + data));
    };
    const QByteArray row = QByteArray(1, 0) + QByteArray(3 * width, char(128)); // filter 0, then the pixels
    const QByteArray header = bigEndian(quint32(width)) + bigEndian(quint32(height)) + QByteArray("\x08\x02\x00\x00\x00", 5);
    return QByteArray("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", header)
           + chunk("IDAT", qCompress(row.repeated(height)).mid(4)) // qCompress puts the size before the zlib stream
           + chunk("IEND", {});
}

// No side of a stand-in picture is longer, whatever a hostile file's header says.
constexpr quint32 kLargest = 8192;

// The picture a finished job writes: the 1x1 one, or with FAKE_HELPER_SIZED one of the size a real helper would make.
QByteArray picture(const QJsonObject &request) {
    if (qEnvironmentVariableIsEmpty("FAKE_HELPER_SIZED"))
        return kPng;
    const QJsonObject params = request.value("params").toObject();
    int width = params.value("width").toInt(), height = params.value("height").toInt();
    QFile input(request.value("inputs").toObject().value("image").toObject().value("path").toString());
    if ((width <= 0 || height <= 0) && input.open(QIODevice::ReadOnly)) {
        const QByteArray head = input.read(24); // the IHDR's width and height are at 16 and 20
        const auto number = [&head](int at) {
            quint32 value = 0;
            for (int i = 0; i < 4 && at + i < head.size(); ++i)
                value = (value << 8) | quint8(head.at(at + i));
            return int(std::min(value, kLargest));
        };
        const int factor = request.value("capability").toString() == QLatin1String("image.upscale") ? 4 : 1;
        width = number(16) * factor;
        height = number(20) * factor;
    }
    width = std::min(width, int(kLargest));
    height = std::min(height, int(kLargest));
    return width > 0 && height > 0 ? grayPng(width, height) : kPng;
}

void log(const QByteArray &text) {
    const QByteArray path = qgetenv("FAKE_HELPER_LOG");
    if (path.isEmpty())
        return;
    QFile file(QString::fromLocal8Bit(path));
    if (file.open(QIODevice::Append))
        file.write(text + '\n');
}

QLocalSocket *g_client = nullptr; // socket mode: where the protocol goes (none: nowhere, as a helper whose client left)
bool g_onSocket = false;

void say(const QJsonObject &message) {
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (g_onSocket) {
        if (g_client)
            g_client->write(line);
        return;
    }
    std::fwrite(line.constData(), 1, size_t(line.size()), stdout);
    std::fflush(stdout);
}

struct Job {
    QString id;
    QJsonObject request;
    QString state = QStringLiteral("queued");
    QJsonObject outputs;
    int step = 0;
    bool cancel = false;
    bool abandoned = false; // its client left while it ran, and it does not stop (ignore_cancel)
};

class Helper : public QObject {
public:
    Helper() {
        log("start " + QByteArray::number(qint64(::getpid())));
        m_input = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
        connect(m_input, &QSocketNotifier::activated, this, [this] { read(); });
        m_tick.setInterval(20);
        connect(&m_tick, &QTimer::timeout, this, [this] { tick(); });
    }

    // Socket mode: listens on `path` and ends after `idleSeconds` with no client and no job (0: never).
    bool listenOn(const QString &path, int idleSeconds) {
        g_onSocket = true;
        delete m_input; // stdin is not the protocol here
        m_input = nullptr;
        m_idleSeconds = idleSeconds;
        // Held until the process ends.
        const int life = ::open(QFile::encodeName(path + ".live").constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (life < 0 || ::flock(life, LOCK_EX | LOCK_NB) != 0) {
            std::fprintf(stderr, "fake helper: another helper serves %s\n", qPrintable(path));
            return false;
        }
        m_server.setSocketOptions(QLocalServer::UserAccessOption);
        QLocalServer::removeServer(path);
        if (!m_server.listen(path)) {
            std::fprintf(stderr, "fake helper: cannot listen on %s: %s\n", qPrintable(path), qPrintable(m_server.errorString()));
            return false;
        }
        connect(&m_server, &QLocalServer::newConnection, this, [this] { takeClient(); });
        log("cwd " + QDir::currentPath().toUtf8());
        m_quiet.start();
        m_idleCheck.setInterval(50);
        const int stuckMs = qEnvironmentVariableIsSet("FAKE_HELPER_STUCK_MS") ? qEnvironmentVariableIntValue("FAKE_HELPER_STUCK_MS") : 30000;
        connect(&m_idleCheck, &QTimer::timeout, this, [this, stuckMs] {
            bool stuck = false;
            for (const Job &job : m_jobs)
                stuck = stuck || (job.abandoned && job.state == QLatin1String("running"));
            if (!stuck)
                m_stuck.invalidate();
            else if (!m_stuck.isValid())
                m_stuck.start();
            else if (m_stuck.elapsed() >= stuckMs) {
                log("stuck exit");
                QCoreApplication::exit(0);
                return;
            }
            if (g_client || m_server.hasPendingConnections() || busy())
                m_quiet.restart();
            else if (m_idleSeconds > 0 && m_quiet.elapsed() >= m_idleSeconds * 1000) {
                log("idle exit");
                QCoreApplication::exit(0);
            }
        });
        m_idleCheck.start();
        std::fprintf(stderr, "fake helper: serving unix:%s\n", qPrintable(path));
        std::fflush(stderr);
        return true;
    }

private:
    bool busy() const {
        for (const Job &job : m_jobs)
            if (job.state == QLatin1String("queued") || job.state == QLatin1String("running"))
                return true;
        return false;
    }

    // The next client that waits, when none is being served.
    void takeClient() {
        if (g_client || !m_server.hasPendingConnections())
            return;
        if (const QByteArray marker = qgetenv("FAKE_HELPER_VANISH_ONCE"); !marker.isEmpty() && !QFile::exists(QString::fromLocal8Bit(marker))) {
            QFile made(QString::fromLocal8Bit(marker));
            if (made.open(QIODevice::WriteOnly))
                made.close();
            log("vanished");
            m_server.close(); // the socket file goes, as the real helper's finish() removes it
            ::_exit(0);
        }
        g_client = m_server.nextPendingConnection();
        log("client");
        connect(g_client, &QLocalSocket::readyRead, this, [this] { readSocket(); });
        connect(g_client, &QLocalSocket::disconnected, this, [this] { clientLeft(); });
        readSocket(); // what arrived while it waited
    }

    void readSocket() {
        if (!g_client)
            return;
        m_in.append(g_client->readAll());
        feed();
    }

    // The client hung up: what it had is cancelled (a running job as asked to stop) and forgotten.
    void clientLeft() {
        QLocalSocket *left = std::exchange(g_client, nullptr);
        left->deleteLater();
        m_in.clear();
        QList<Job> kept;
        for (Job &job : m_jobs)
            if (job.state == QLatin1String("running")) {
                log("cancelled " + job.request.value("capability").toString().toUtf8());
                if (job.request.value("params").toObject().value("fake").toObject().value("ignore_cancel").toBool()) {
                    job.abandoned = true; // it goes on, and so does everything behind it
                    kept.append(job);
                }
            }
        m_jobs = kept;
        if (m_jobs.isEmpty())
            m_tick.stop();
        takeClient();
    }

    void read() {
        char buffer[4096];
        const ssize_t got = ::read(STDIN_FILENO, buffer, sizeof buffer);
        if (got <= 0) { // Fugue went away
            QCoreApplication::exit(0);
            return;
        }
        m_in.append(buffer, got);
        feed();
    }

    void feed() {
        qsizetype end;
        while ((end = m_in.indexOf('\n')) >= 0) {
            const QJsonObject message = QJsonDocument::fromJson(m_in.left(end)).object();
            m_in.remove(0, end + 1);
            handle(message);
        }
    }

    Job *find(const QString &id) {
        for (Job &job : m_jobs)
            if (job.id == id)
                return &job;
        return nullptr;
    }

    void handle(const QJsonObject &message) {
        const QString op = message.value("op").toString();
        QJsonObject reply{{"id", message.value("id")}};
        if (op == QLatin1String("submit")) {
            Job job;
            job.id = QString::number(++m_count);
            job.request = message;
            if (message.contains("preview"))
                log("preview " + message.value("preview").toString().toUtf8());
            m_jobs.append(job);
            reply.insert("job", job.id);
            say(reply);
            if (!m_tick.isActive())
                m_tick.start();
            return;
        }
        if (op == QLatin1String("shutdown")) {
            log("shutdown");
            say(reply);
            if (g_client)
                g_client->waitForBytesWritten(1000); // the reply goes out before the event loop ends
            QCoreApplication::exit(0);
            return;
        }
        Job *job = find(message.value("job").toString());
        if (!job) {
            reply.insert("error", QJsonObject{{"code", "input_invalid"}, {"message", "no such job"}});
        } else if (op == QLatin1String("status")) {
            reply.insert("state", job->state);
        } else if (op == QLatin1String("cancel")) {
            const QJsonObject fake = job->request.value("params").toObject().value("fake").toObject();
            if (job->state == QLatin1String("queued")) {
                job->state = QStringLiteral("cancelled");
                say({{"op", "status"}, {"job", job->id}, {"state", job->state}});
            } else if (!fake.value("ignore_cancel").toBool()) {
                job->cancel = true;
            }
            reply.insert("state", job->state);
        } else if (op == QLatin1String("result")) {
            reply.insert("outputs", job->outputs);
            reply.insert("used", QJsonObject{{"seed", job->request.value("params").toObject().value("seed")}});
        } else {
            reply.insert("error", QJsonObject{{"code", "input_invalid"}, {"message", "unknown op " + op}});
        }
        say(reply);
    }

    // Moves the first job that is not over by one step.
    void tick() {
        Job *job = nullptr;
        for (Job &each : m_jobs)
            if (each.state == QLatin1String("queued") || each.state == QLatin1String("running")) {
                job = &each;
                break;
            }
        if (!job) {
            m_tick.stop();
            return;
        }
        const QJsonObject params = job->request.value("params").toObject();
        const QJsonObject fake = params.value("fake").toObject();
        if (job->state == QLatin1String("queued")) {
            job->state = QStringLiteral("running");
            log("job " + job->request.value("capability").toString().toUtf8());
            if (fake.contains("stderr")) {
                std::fprintf(stderr, "%s\n", qPrintable(fake.value("stderr").toString()));
                std::fflush(stderr);
            }
        }
        if (fake.value("crash_oom").toBool()) { // what stable-diffusion.cpp does when a device allocation fails
            std::fputs("ggml: ggml_backend_cuda_buffer_type_alloc_buffer: allocating 2003.00 MiB on device 0: "
                       "cudaMalloc failed: out of memory\n"
                       "conditioner.hpp:1600: GGML_ASSERT(!chunk_hidden_states.empty()) failed\n",
                       stderr);
            std::fflush(stderr);
            ::_exit(134);
        }
        if (fake.value("crash").toBool()) {
            std::fputs("fake helper: crashing as asked\n", stderr);
            std::fflush(stderr);
            ::_exit(3);
        }
        const auto over = [&](const QString &state, const QJsonObject &extra = {}) {
            job->state = state;
            QJsonObject status{{"op", "status"}, {"job", job->id}, {"state", state}};
            for (auto it = extra.begin(); it != extra.end(); ++it)
                status.insert(it.key(), it.value());
            if (fake.contains("held_vram_mb")) // what the real helper says its models take once a job ended (#602)
                status.insert("held_vram_mb", fake.value("held_vram_mb"));
            say(status);
        };
        if (job->cancel)
            return over(QStringLiteral("cancelled"));
        const int steps = fake.value("steps").toInt(2);
        if (fake.value("hold").toBool() || job->step < steps) {
            ++job->step;
            QJsonObject status{{"op", "status"},
                               {"job", job->id},
                               {"state", "running"},
                               {"stage", "sample"},
                               {"progress", steps > 0 ? double(std::min(job->step, steps)) / steps : 0.0}};
            if (fake.value("frames").toBool() && job->request.contains("preview")) {
                const QString file = QDir(job->request.value("output_dir").toString()).filePath("preview.png");
                QFile frame(file + ".tmp");
                if (frame.open(QIODevice::WriteOnly)) {
                    frame.write(kPng);
                    frame.close();
                    QFile::remove(file);
                    QFile::rename(file + ".tmp", file);
                }
                status.insert("preview", file);
            }
            say(status);
            return;
        }
        if (fake.value("fail") == QLatin1String("no_capability")) // what a helper without the operation answers
            return over(QStringLiteral("error"), {{"error", QJsonObject{{"code", "input_invalid"}, {"message", "no capability \"image.reconstruct\""}}}});
        if (fake.contains("fail"))
            return over(QStringLiteral("error"),
                        {{"error", QJsonObject{{"code", fake.value("fail")}, {"message", "the fake failed as asked"}}}});
        const QString capability = job->request.value("capability").toString();
        if (!qEnvironmentVariableIsEmpty("FAKE_HELPER_SIZED")) {
            if (capability == QLatin1String("image.reconstruct"))
                return over(QStringLiteral("error"), {{"error", QJsonObject{{"code", "input_invalid"}, {"message", "no capability \"image.reconstruct\""}}}});
            if (const QString frames = job->request.value("inputs").toObject().value("frames").toObject().value("path").toString(); !frames.isEmpty()) {
                const QDir out(QDir(job->request.value("output_dir").toString()).filePath("frames-out"));
                out.mkpath(".");
                for (const QString &name : QDir(frames).entryList({"*.png"}, QDir::Files)) {
                    QJsonObject one = job->request;
                    one.insert("inputs", QJsonObject{{"image", QJsonObject{{"path", QDir(frames).filePath(name)}}}});
                    QFile file(out.filePath(name));
                    if (file.open(QIODevice::WriteOnly))
                        file.write(picture(one));
                }
                return over(QStringLiteral("done"));
            }
        }
        const bool video = capability == QLatin1String("latent.decode") && params.contains("video_frames");
        const QString name = capability == QLatin1String("text.encode") ? QStringLiteral("conditioning")
                             : video                                      ? QStringLiteral("video")
                             : capability == QLatin1String("latent.decode") || capability == QLatin1String("image.upscale") || capability == QLatin1String("image.restore") ? QStringLiteral("image")
                                                                            : QStringLiteral("latent");
        const QString file = QDir(job->request.value("output_dir").toString())
                                 .filePath(name + (video ? ".y4m" : name == QLatin1String("image") ? ".png" : ".bin"));
        QFile out(file);
        if (!out.open(QIODevice::WriteOnly))
            return over(QStringLiteral("error"),
                        {{"error", QJsonObject{{"code", "helper_failed"}, {"message", "cannot write " + file}}}});
        if (video) {
            out.write("YUV4MPEG2 W16 H16 F8:1 Ip A1:1 C420jpeg\n");
            for (int frame = 0; frame < 2; ++frame) {
                out.write("FRAME\n");
                out.write(QByteArray(16 * 16 + 2 * 8 * 8, char(128)));
            }
        } else if (name == QLatin1String("image")) {
            out.write(picture(job->request));
        } else {
            QJsonObject made = params;
            made.remove(QStringLiteral("fake"));
            out.write(QJsonDocument(made).toJson(QJsonDocument::Compact));
        }
        out.close();
        job->outputs = QJsonObject{{name, QJsonObject{{"path", file}}}};
        if (video && (fake.value("audio").toBool() || !qEnvironmentVariableIsEmpty("FAKE_HELPER_AUDIO"))) {
            const QString sound = QDir(job->request.value("output_dir").toString()).filePath("audio.wav");
            QFile wav(sound);
            if (!wav.open(QIODevice::WriteOnly))
                return over(QStringLiteral("error"),
                            {{"error", QJsonObject{{"code", "helper_failed"}, {"message", "cannot write " + sound}}}});
            wav.write(tone());
            wav.close();
            job->outputs.insert("audio", QJsonObject{{"path", sound}});
        }
        over(QStringLiteral("done"));
    }

    QSocketNotifier *m_input = nullptr;
    QLocalServer m_server;
    QTimer m_idleCheck;
    QElapsedTimer m_quiet;
    QElapsedTimer m_stuck; // since when a job its client left has been there
    int m_idleSeconds = 0;
    QByteArray m_in;
    QList<Job> m_jobs;
    int m_count = 0;
    QTimer m_tick;
};

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.value(1) != QLatin1String("--serve")) {
        std::fputs("usage: fake_fugue_helper --serve [--socket PATH [--idle-exit SECONDS]]\n", stderr);
        return 2;
    }
    QString socket;
    int idle = 0;
    for (qsizetype i = 2; i < args.size(); i += 2) {
        if (i + 1 >= args.size()) {
            std::fputs("fake_fugue_helper: an option without its value\n", stderr);
            return 2;
        }
        if (args.at(i) == QLatin1String("--socket"))
            socket = args.at(i + 1);
        else if (args.at(i) == QLatin1String("--idle-exit"))
            idle = args.at(i + 1).toInt();
        else {
            std::fprintf(stderr, "fake_fugue_helper: unknown option %s\n", qPrintable(args.at(i)));
            return 2;
        }
    }
    Helper helper;
    if (!socket.isEmpty() && !helper.listenOn(socket, idle))
        return 1;
    return app.exec();
}
