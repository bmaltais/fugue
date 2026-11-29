// Fakes for `fugue pair` and the host updates (engine/pairing.h, engine/release_signing.h, engine/helper_update.h), shared by
// test_pairing, test_release_signing, test_helper_update and test_host_updates:
//   - ScratchShell: the host is `sh -c` in a scratch HOME with fake tools first on PATH (no ssh is ever started);
//   - FakeGitHub: a loopback http server, on a thread of its own, that serves release files (the host's curl and Fugue's own fetch
//     both reach it while a test blocks in a step);
//   - TestSigner: a test Ed25519 key made in a scratch folder (never the release key), signing with packaging/sign-sums.sh itself,
//     so the CI script and the verifier are checked against each other.
#pragma once

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QMutex>
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>

#include "engine/pairing.h"
#include "test_paths.h"

namespace fugue_test {

class ScratchShell : public fugue::RemoteShell {
public:
    ScratchShell(const QString &home, const QString &bin) : m_home(home), m_bin(bin) {}
    bool failSwitch = false; // the switch step stops right after it has moved the libraries
    // detect's "is the helper running" scan forks `readlink` once per process of this machine (0.5 s with a few hundred), on every detect
    // after an install. Only the test of that scan keeps it whole; the others look at this shell's own /proc entry.
    bool scanProcesses = false;
    bool dropSwitch = false; // ssh dies before the switch step runs: it answers 255 and the command never reaches the host
    fugue::RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) override {
        QString toRun = command;
        if (dropSwitch && toRun.contains(QStringLiteral("chmod 755"))) {
            seen << command;
            fugue::RemoteResult dropped;
            dropped.exitCode = 255;
            dropped.err = QStringLiteral("Connection reset by peer");
            return dropped;
        }
        if (!scanProcesses)
            toRun.replace(QStringLiteral("/proc/[0-9]*/exe"), QStringLiteral("/proc/self/exe"));
        if (failSwitch && toRun.contains(QStringLiteral("chmod 755")))
            toRun.replace(QStringLiteral("chmod 755"), QStringLiteral("false chmod 755"));
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), m_home);
        env.insert(QStringLiteral("PATH"), m_bin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("TMPDIR"), m_home);
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(m_home);
        process.start(QStringLiteral("sh"), {QStringLiteral("-c"), toRun});
        process.write(stdinBytes);
        process.closeWriteChannel();
        process.waitForFinished(60000);
        fugue::RemoteResult result;
        result.exitCode = process.exitCode();
        result.out = process.readAllStandardOutput();
        result.err = QString::fromUtf8(process.readAllStandardError());
        seen << command;
        if (line)
            for (const QString &each : (QString::fromUtf8(result.out) + result.err).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
                line(each);
        return result;
    }
    QStringList seen;

private:
    QString m_home, m_bin;
};

// GET <path> answers the bytes put there, else 404. One request per connection.
class FakeGitHub {
public:
    FakeGitHub() {
        m_server = new Server(this);
        m_server->moveToThread(&m_thread);
        m_thread.start();
        QMetaObject::invokeMethod(m_server, [this] { m_server->listen(QHostAddress::LocalHost, 0); m_port = m_server->serverPort(); }, Qt::BlockingQueuedConnection);
    }
    ~FakeGitHub() {
        QMetaObject::invokeMethod(m_server, [this] { delete m_server; }, Qt::BlockingQueuedConnection);
        m_thread.quit();
        m_thread.wait();
    }
    // http://127.0.0.1:<port>/releases/download/<tag>
    QString base(const QString &tag) const { return QStringLiteral("http://127.0.0.1:%1/releases/download/%2").arg(m_port).arg(tag); }
    void put(const QString &tag, const QString &name, const QByteArray &bytes) {
        QMutexLocker locker(&m_lock);
        m_files.insert(QStringLiteral("/releases/download/%1/%2").arg(tag, name), bytes);
    }
    void remove(const QString &tag, const QString &name) {
        QMutexLocker locker(&m_lock);
        m_files.remove(QStringLiteral("/releases/download/%1/%2").arg(tag, name));
    }
    int requests(const QString &name) const {
        QMutexLocker locker(&m_lock);
        return m_seen.count(name);
    }

private:
    class Server : public QTcpServer {
    public:
        explicit Server(FakeGitHub *owner) : m_owner(owner) {}

    protected:
        void incomingConnection(qintptr descriptor) override {
            auto *socket = new QTcpSocket(this);
            socket->setSocketDescriptor(descriptor);
            auto *pending = new QByteArray;
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, pending] {
                *pending += socket->readAll();
                if (!pending->contains("\r\n\r\n"))
                    return;
                const QString path = QString::fromLatin1(pending->split(' ').value(1));
                pending->clear();
                QByteArray body;
                bool found = false;
                {
                    QMutexLocker locker(&m_owner->m_lock);
                    found = m_owner->m_files.contains(path);
                    body = m_owner->m_files.value(path);
                    m_owner->m_seen << path.section(QLatin1Char('/'), -1);
                }
                socket->write((found ? "HTTP/1.1 200 OK\r\n" : "HTTP/1.1 404 Not Found\r\n") + QByteArray("Content-Length: ") + QByteArray::number(body.size()) +
                              "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, [socket, pending] {
                delete pending;
                socket->deleteLater();
            });
        }

    private:
        FakeGitHub *m_owner;
    };

    QThread m_thread;
    Server *m_server = nullptr;
    quint16 m_port = 0;
    mutable QMutex m_lock;
    QMap<QString, QByteArray> m_files;
    QStringList m_seen;
};

inline QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A test key pair in `dir`, and signatures made the way CI makes them (packaging/sign-sums.sh).
class TestSigner {
public:
    explicit TestSigner(const QString &dir, const QString &name = QStringLiteral("test")) : m_dir(dir) {
        m_key = dir + QLatin1Char('/') + name + QStringLiteral("-key.pem");
        m_public = dir + QLatin1Char('/') + name + QStringLiteral("-public.pem");
        QProcess::execute(QStringLiteral("openssl"), {QStringLiteral("genpkey"), QStringLiteral("-algorithm"), QStringLiteral("ed25519"), QStringLiteral("-out"), m_key});
        QProcess::execute(QStringLiteral("openssl"), {QStringLiteral("pkey"), QStringLiteral("-in"), m_key, QStringLiteral("-pubout"), QStringLiteral("-out"), m_public});
    }
    QByteArray publicPem() const { return readAll(m_public); }
    // The .sig of `sums` as the set of `tag`, as CI writes it, or empty when the script refused.
    QByteArray sign(const QByteArray &sums, const QString &tag) const {
        const QString file = m_dir + QStringLiteral("/SHA256SUMS");
        QFile::remove(file + QStringLiteral(".sig"));
        QFile out(file);
        if (!out.open(QIODevice::WriteOnly))
            return {};
        out.write(sums);
        out.close();
        QProcess script;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("FUGUE_RELEASE_SIGNING_KEY"), QString::fromLatin1(readAll(m_key)));
        env.insert(QStringLiteral("FUGUE_RELEASE_PUBLIC_KEY"), m_public);
        script.setProcessEnvironment(env);
        script.start(QStringLiteral("bash"), {sourceDir() + QStringLiteral("/packaging/sign-sums.sh"), file, tag});
        script.waitForFinished(30000);
        return script.exitCode() == 0 ? readAll(file + QStringLiteral(".sig")) : QByteArray();
    }

private:
    QString m_dir, m_key, m_public;
};

inline void writeExecutable(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(bytes);
        file.close();
    }
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

// The host's tools in `bin`: an NVIDIA GPU, a tailnet, systemd --user (restart fails once while $HOME/fail-restart exists, so the
// rollback's own restart works), loginctl without lingering, journalctl, nvcc and cmake. Each logs its arguments in $HOME.
inline void writeFakeHostTools(const QString &bin) {
    const auto script = [&](const QString &name, const QString &body) { writeExecutable(bin + QLatin1Char('/') + name, ("#!/bin/sh\n" + body + "\n").toUtf8()); };
    script(QStringLiteral("nvidia-smi"), QStringLiteral("case \"$*\" in *query-gpu*) echo 'Fake GPU 1' ;; *) echo '| NVIDIA-SMI 1 Driver 2 CUDA Version: 12.9 |' ;; esac"));
    script(QStringLiteral("tailscale"), QStringLiteral("echo 100.64.0.9"));
    script(QStringLiteral("loginctl"), QStringLiteral("echo \"$*\" >> \"$HOME/loginctl.log\"; case \"$1\" in show-user) echo Linger=no ;; esac"));
    script(QStringLiteral("journalctl"), QStringLiteral("echo journal"));
    script(QStringLiteral("nvcc"), QStringLiteral("echo nvcc"));
    script(QStringLiteral("cmake"), QStringLiteral("echo cmake"));
    script(QStringLiteral("systemctl"), QStringLiteral("echo \"$*\" >> \"$HOME/systemctl.log\"\n"
                                                         "if [ \"$2\" = restart ] && [ -e \"$HOME/fail-restart\" ]; then rm \"$HOME/fail-restart\"; exit 1; fi\n"
                                                         "true"));
}

// The asset the scratch host asks for: detectRemote reads `uname -m` of this machine, so it is aarch64 on an arm64 runner.
inline QString helperAssetName() {
    QProcess uname;
    uname.start(QStringLiteral("uname"), {QStringLiteral("-m")});
    uname.waitForFinished();
    return QStringLiteral("fugue-helper-cuda-%1-linux").arg(QString::fromUtf8(uname.readAllStandardOutput()).trimmed());
}

// A helper tarball (helperAssetName().tar.zst) whose program prints `version`, made under `work`; its bytes.
inline QByteArray helperTarball(const QString &work, const QString &version) {
    const QString name = helperAssetName();
    const QString stage = work + QStringLiteral("/tarball-stage");
    QDir(stage).removeRecursively();
    writeExecutable(stage + QLatin1Char('/') + name + QStringLiteral("/fugue-helper-cuda"), ("#!/bin/sh\necho " + version + "\n").toUtf8());
    writeExecutable(stage + QLatin1Char('/') + name + QStringLiteral("/lib/libfake.so"), "lib " + version.toUtf8());
    const QString out = work + QStringLiteral("/tarball.tar.zst");
    QFile::remove(out);
    QProcess::execute(QStringLiteral("tar"), {QStringLiteral("--zstd"), QStringLiteral("-cf"), out, QStringLiteral("-C"), stage, name});
    return readAll(out);
}

// A helper-main.json.
inline QByteArray manifestJson(const QString &commit, const QString &fork, const QString &ggml) {
    return QJsonDocument(QJsonObject{{"commit", commit}, {"fork", fork}, {"ggml", ggml}, {"date", "2026-11-29T00:00:00Z"}}).toJson(QJsonDocument::Compact);
}

// sha256sum's line for `bytes` named `name`.
inline QByteArray sumLine(const QByteArray &bytes, const QString &name) {
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() + "  " + name.toUtf8() + "\n";
}

} // namespace fugue_test
