// The ssh host provider (spec 8.7 "An SSH host", epic #735): SshSession and the `ssh` provider type, offscreen, in milliseconds.
//
// Seam: FUGUE_SSH names a fake ssh (fake_ssh.sh) that links the local end of the tunnel to a test server's Unix socket and runs the real
// remote script (sshScript) in a scratch home against a fake helper (fake_ssh_helper.sh). Nothing here runs a real ssh or touches ~/.ssh.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

#include "engine/addon_install.h"
#include "engine/host_fetch.h"
#include "engine/pairing.h"
#include "engine/providers.h"
#include "engine/remote_consent.h"
#include "engine/remote_helper_provider.h"
#include "engine/run_targets.h"
#include "engine/ssh_check.h"
#include "engine/ssh_session.h"
#include "fake_http.h"
#include "fugue_version.h"
#include "provider_support.h"
#include "../test_shard.h"

using namespace fugue;
using fugue::test::await;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

template <typename T> QString why(const Result<T> &result) { return result.ok() ? QString() : result.error().message + QStringLiteral(" / ") + result.error().hint; }

// The logs of the fake ssh and helper: a file per start (ssh.*.log), read in the order they were made.
QString readLogs(const QString &root, const QString &prefix) {
    QString text;
    QStringList names = QDir(root).entryList(QStringList{prefix + QStringLiteral(".*.log")}, QDir::Files);
    names.sort();
    for (const QString &name : std::as_const(names)) {
        QFile file(root + QLatin1Char('/') + name);
        if (file.open(QIODevice::ReadOnly))
            text += QString::fromUtf8(file.readAll());
    }
    return text;
}

QString readText(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

bool hasMarker(const QString &program, const QString &marker) { return readText(program).contains(marker); }

void writeText(const QString &path, const QString &text) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write(text.toUtf8());
}

QJsonObject describeBody() {
    return QJsonObject{{"protocol", 1}, {"engine", "sdcpp"}, {"shares_filesystem", false}, {"backend", "cuda"},
                       {"capabilities", QJsonArray{"text.encode", "latent.sample", "latent.decode", "latent.encode"}},
                       {"host", "gx10"}, {"gpu", "NVIDIA GB10"},
                       {"build", QJsonObject{{"helper", "0.1.0"}, {"fork", QStringLiteral(FUGUE_ENGINE_FORK)}, {"ggml", QStringLiteral(FUGUE_ENGINE_GGML)}, {"cutlass", QJsonValue::Null}, {"backend", "cuda"}}},
                       {"operations", QJsonArray{"models", "upload", "blob", "job_refs"}}};
}

} // namespace

class TestSshSession : public QObject {
    Q_OBJECT

    // One host as a test sees it: its fake ssh folder and the server behind its tunnel.
    struct Host {
        QString dest;
        QString sock;
        FakeHttpServer server;
        int early = 0;     // requests that came before the helper said it was serving
        int rejected = 0;  // requests with another key than the one the helper was given
        QString root;
    };

    QTemporaryDir m_dir;
    QString m_root;
    QStringList m_oldEnv;
    std::vector<std::unique_ptr<Host>> m_hosts;

    QString path(const QString &relative) const { return m_root + QLatin1Char('/') + relative; }

    // The key the helper of `dest` was given (the last start).
    QString keyOf(const QString &dest) const {
        QString key;
        const QStringList lines = readLogs(m_root, QStringLiteral("helper")).split(QLatin1Char('\n'));
        QString current;
        for (const QString &line : lines) {
            if (line.startsWith(QLatin1String("args:")))
                current = line.contains(QStringLiteral("/%1/tmp/").arg(dest)) ? dest : QString();
            else if (line.startsWith(QLatin1String("key: ")) && current == dest)
                key = line.mid(5);
        }
        return key;
    }
    int starts(const QString &dest) const {
        int count = 0;
        for (int n = 0;; ++n) {
            if (argumentsOf(dest, n).isEmpty())
                return count;
            ++count;
        }
    }
    // The arguments of the n-th start of ssh (n from 0) for `dest`.
    QStringList argumentsOf(const QString &dest, int n = 0) const {
        const QStringList lines = readLogs(m_root, QStringLiteral("ssh")).split(QLatin1Char('\n'));
        int seen = 0;
        for (qsizetype i = 0; i < lines.size(); ++i) {
            if (lines.at(i) != QLatin1String("ssh"))
                continue;
            QStringList arguments;
            qsizetype j = i + 1;
            for (; j < lines.size() && lines.at(j) != QLatin1String("end"); ++j)
                arguments << lines.at(j).mid(4);
            if (arguments.contains(QStringLiteral("-L")) && arguments.contains(dest) && seen++ == n)
                return arguments;
            i = j;
        }
        return {};
    }

    Host &addHost(const QString &dest) {
        auto host = std::make_unique<Host>();
        host->dest = dest;
        host->root = path(dest);
        host->sock = path(QStringLiteral("srv-%1.sock").arg(dest));
        if (!host->server.listenLocal(host->sock))
            qFatal("cannot listen on %s", qPrintable(host->sock));
        writeText(path(dest + QStringLiteral("/target")), host->sock);
        Host *raw = host.get();
        const auto guarded = [this, raw](std::function<HttpResponse(const HttpRequest &)> inner) {
            return [this, raw, inner](const HttpRequest &request) {
                if (!QFile::exists(path(QStringLiteral("served"))) && readText(path(QStringLiteral("helper-mode"))).trimmed() == QLatin1String("slow"))
                    ++raw->early;
                if (request.headers.value("authorization") != "Bearer " + keyOf(raw->dest).toLatin1()) {
                    ++raw->rejected;
                    return HttpResponse{401, json({{"error", QJsonObject{{"code", "unauthorized"}, {"message", "Bad key."}}}})};
                }
                return inner(request);
            };
        };
        QJsonObject body = describeBody();
        body.insert("host", dest);
        raw->server.on("POST", "/fugue/v1/describe", guarded([body](const HttpRequest &) { return HttpResponse{200, json(body)}; }));
        raw->server.on("POST", "/fugue/v1/submit", guarded([](const HttpRequest &) { return HttpResponse{200, json({{"job", "j1"}})}; }));
        raw->server.on("POST", "/fugue/v1/status", guarded([](const HttpRequest &) { return HttpResponse{200, json({{"state", "running"}, {"progress", 0.1}})}; }));
        raw->server.on("GET", "/fugue/v1/blob/" + QByteArray(64, 'a'), guarded([](const HttpRequest &) { return HttpResponse{200, QByteArray(3 << 20, 'b'), "application/octet-stream"}; }));
        m_hosts.push_back(std::move(host));
        return *m_hosts.back();
    }

    ProviderInstance instanceFor(const QString &dest, const QString &name = {}) const {
        ProviderInstance instance;
        instance.name = name.isEmpty() ? dest : name;
        instance.type = QStringLiteral("ssh");
        instance.address = QStringLiteral("ssh://") + dest;
        instance.settings.insert("helper", QString::fromUtf8(QFINDTESTDATA("fake_ssh_helper.sh").toUtf8()));
        instance.settings.insert("models", path(QStringLiteral("models")));
        return instance;
    }

    std::shared_ptr<Provider> providerFor(const ProviderInstance &instance) const {
        const Result<std::shared_ptr<Provider>> made = createProvider(instance);
        return made ? made.value() : nullptr;
    }

    JobRequest sample() const {
        JobRequest request;
        request.capability = QStringLiteral("latent.sample");
        request.params = QJsonObject{{"seed", 7}};
        request.outputDir = path(QStringLiteral("out"));
        QDir().mkpath(request.outputDir);
        return request;
    }

    // The fake helpers that still run. One that ended after its shell was killed is a zombie until PID 1 reaps it, and a container's PID 1
    // (`sleep infinity` in the aarch64 job, no --init) never does: its /proc entry stays, with the state Z after the name.
    int helperPids() const {
        int alive = 0;
        for (const QString &line : readLogs(m_root, QStringLiteral("helper")).split(QLatin1Char('\n'))) {
            if (!line.startsWith(QLatin1String("pid: ")))
                continue;
            const QString stat = readText(QStringLiteral("/proc/%1/stat").arg(line.mid(5).trimmed()));
            if (!stat.isEmpty() && !stat.mid(stat.lastIndexOf(QLatin1Char(')')) + 2).startsWith(QLatin1Char('Z')))
                ++alive;
        }
        return alive;
    }

    // --- `fugue pair --ssh` (spec 13.1): the install over the fake ssh, then a real session as the check ---

    // The asset of the fake host, a DGX Spark whatever machine runs the test: prepareHost gives it its own uname and nvidia-smi.
    static QString assetName() { return QStringLiteral("fugue-helper-cuda-aarch64-linux"); }

    // A release folder whose helper is the fake one, with `marker` appended so a rerun can tell it from the first. Returns the asset's sha256.
    QString makeRelease(const QString &marker) {
        const QString name = assetName();
        const QString stage = path(QStringLiteral("stage"));
        QDir(stage).removeRecursively();
        QDir().mkpath(stage + QLatin1Char('/') + name);
        const QString program = stage + QLatin1Char('/') + name + QStringLiteral("/fugue-helper-cuda");
        QFile::copy(QFINDTESTDATA("fake_ssh_helper.sh"), program);
        QFile file(program);
        if (!file.open(QIODevice::Append))
            return {};
        file.write("\n# " + marker.toUtf8() + "\n");
        file.close();
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QDir().mkpath(path(QStringLiteral("release")));
        const QString asset = path(QStringLiteral("release/")) + name + QStringLiteral(".tar.zst");
        QFile::remove(asset);
        if (QProcess::execute(QStringLiteral("tar"), {QStringLiteral("--zstd"), QStringLiteral("-cf"), asset, QStringLiteral("-C"), stage, name}) != 0)
            return {};
        QProcess sum;
        sum.start(QStringLiteral("sha256sum"), {asset});
        sum.waitForFinished();
        return QString::fromUtf8(sum.readAllStandardOutput()).split(QLatin1Char(' ')).value(0);
    }

    PairOptions pairOptions(const QString &dest, const QString &sha) const {
        PairOptions options;
        options.ssh = true;
        options.host = dest;
        options.releaseBase = QStringLiteral("file://") + path(QStringLiteral("release"));
        options.assetSha256.insert(assetName() + QStringLiteral(".tar.zst"), sha);
        return options;
    }

    struct PairRun {
        PairPlan plan;
        PairOutcome outcome;
        bool verified = false;
        SshCheck check;
        QStringList said;
    };

    // What `fugue pair --ssh` does, minus the question: read the host, plan, run, and check with a real session.
    PairRun pairSsh(PairOptions options) {
        PairRun run;
        SshShell shell(options.host, {}, options.jump);
        const Result<RemoteState> state = detectRemote(shell, options.models);
        if (!state) {
            run.outcome.errors = state.errors();
            return run;
        }
        run.plan = planPairing(options, *state);
        PairCallbacks callbacks;
        callbacks.line = [&run](const QString &line) { run.said << line; };
        callbacks.verify = [&run](const ProviderInstance &candidate) {
            run.verified = true;
            bool done = false;
            checkSshHost(candidate, [&](const SshCheck &got) {
                run.check = got;
                done = true;
            });
            if (!fugue::test::waitUntil([&] { return done; }, 30000))
                run.check.text = QStringLiteral("the check never answered");
            return run.check.ok ? Errors() : Errors{makeError(QStringLiteral("provider_unreachable"), run.check.text)};
        };
        run.outcome = runPairing(run.plan, shell, path(QStringLiteral("providers.json")), callbacks);
        return run;
    }

    QList<ProviderInstance> entries() const {
        const Result<QList<ProviderInstance>> loaded = loadProviderInstances(path(QStringLiteral("providers.json")));
        return loaded ? loaded.value() : QList<ProviderInstance>();
    }
    ProviderInstance entry(const QString &name) const {
        for (const ProviderInstance &each : entries())
            if (each.name == name)
                return each;
        return {};
    }
    void emptyProviders(const QJsonArray &extra = {}) {
        QJsonArray list{QJsonObject{{"name", "This computer"}, {"type", "omarchy"}}};
        for (const QJsonValue &value : extra)
            list.append(value);
        writeText(path(QStringLiteral("providers.json")), QString::fromUtf8(QJsonDocument(QJsonObject{{"providers", list}}).toJson()));
    }
    // A host `dest`: a folder of model files, a systemctl that says whether a fugue-helper service runs, and the uname and nvidia-smi of a
    // DGX Spark (aarch64, an NVIDIA GPU), so the plan never depends on the machine that runs the test (a runner has no GPU).
    void prepareHost(const QString &dest, bool serviceActive = false) {
        QDir().mkpath(path(dest + QStringLiteral("/home/fugue-models")));
        const auto program = [&](const QString &name, const QString &body) {
            const QString file = path(dest + QStringLiteral("/bin/") + name);
            writeText(file, QStringLiteral("#!/bin/sh\n") + body + QLatin1Char('\n'));
            QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        };
        program(QStringLiteral("systemctl"), QStringLiteral("exit %1").arg(serviceActive ? 0 : 3));
        program(QStringLiteral("uname"), QStringLiteral("case \"$1\" in -m) echo aarch64 ;; *) echo Linux ;; esac"));
        program(QStringLiteral("nvidia-smi"), QStringLiteral("case \"$*\" in *query-gpu*) echo 'NVIDIA GB10' ;; *) echo '| NVIDIA-SMI 580 Driver 580 CUDA Version: 13.0 |' ;; esac"));
    }
    QString installedHelper(const QString &dest) const { return path(dest + QStringLiteral("/home/.local/lib/fugue/fugue-helper-cuda")); }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        RemoteHelperProvider::setTimingForTest(20, 50); // a status poll every 20 ms, a lost chunk resumed after 50 ms
        setSshWatchPeriodForTest(50); // the host's watcher looks for the ended helper every 50 ms, not every second
        for (const char *name : {"FUGUE_SSH", "FAKE_SSH_DIR", "XDG_RUNTIME_DIR", "FUGUE_SSH_REMOTE_TMP"})
            m_oldEnv << qEnvironmentVariable(name);
    }

    void init() {
        m_root = m_dir.filePath(QString::number(QRandomGenerator::global()->generate(), 16));
        QDir().mkpath(m_root + QStringLiteral("/run"));
        QDir().mkpath(m_root + QStringLiteral("/models"));
        ::chmod(QFile::encodeName(m_root + QStringLiteral("/run")).constData(), 0700);
        qputenv("FUGUE_SSH", QFINDTESTDATA("fake_ssh.sh").toUtf8());
        qputenv("FAKE_SSH_DIR", m_root.toUtf8());
        qputenv("XDG_RUNTIME_DIR", (m_root + QStringLiteral("/run")).toUtf8());
        QDir().mkpath(m_root + QStringLiteral("/rtmp"));
        qputenv("FUGUE_SSH_REMOTE_TMP", (m_root + QStringLiteral("/rtmp")).toUtf8()); // where the Unix socket's folder on the "host" is made (not the real /tmp)
    }

    void cleanup() {
        SshSession::stopAll();
        m_hosts.clear();
        FUGUE_WAIT_COMPARE(helperPids(), 0, 3000); // the remote script ended every helper, as it does when ssh ends
    }

    void cleanupTestCase() {
        const char *names[] = {"FUGUE_SSH", "FAKE_SSH_DIR", "XDG_RUNTIME_DIR", "FUGUE_SSH_REMOTE_TMP"};
        for (int i = 0; i < 4; ++i)
            m_oldEnv.at(i).isEmpty() ? qunsetenv(names[i]) : qputenv(names[i], m_oldEnv.at(i).toUtf8());
    }

    // --- connect, and what the command is ---

    void connectsDescribesAndKeepsTheKeyOutOfEveryArgument() {
        writeText(path(QStringLiteral("helper-prev")), QStringLiteral("1")); // the TCP path, as before the session options; the newer helper's is tested below
        Host &host = addHost(QStringLiteral("gx10"));
        const ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        const auto provider = providerFor(instance);
        QVERIFY(provider);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        QCOMPARE(described->gpu, QStringLiteral("NVIDIA GB10"));
        QCOMPARE(described->engine.left(6), QStringLiteral("sdcpp-")); // per the build, "@gx10" for the host
        QVERIFY(described->engine.endsWith(QStringLiteral("@gx10")));
        QCOMPARE(host.rejected, 0);
        QCOMPARE(starts(QStringLiteral("gx10")), 1);

        const QString key = keyOf(QStringLiteral("gx10"));
        QCOMPARE(key.size(), 64);
        for (const QString &argument : argumentsOf(QStringLiteral("gx10")))
            QVERIFY2(!argument.contains(key), "the key is in ssh's arguments");
        QVERIFY(instance.key.isEmpty());

        const QStringList arguments = argumentsOf(QStringLiteral("gx10"));
        QVERIFY(arguments.contains(QStringLiteral("BatchMode=yes")));
        QVERIFY(arguments.contains(QStringLiteral("ExitOnForwardFailure=yes")));
        QVERIFY(arguments.contains(QStringLiteral("ControlPath=none")));
        QVERIFY(arguments.contains(QStringLiteral("ForwardAgent=no")));
        QVERIFY(!arguments.contains(QStringLiteral("-J")));
        const qsizetype dashes = arguments.indexOf(QStringLiteral("--"));
        QVERIFY(dashes > 0);
        QCOMPARE(arguments.at(dashes + 1), QStringLiteral("gx10")); // after `--`: a destination can never be read as an option
        QCOMPARE(arguments.at(dashes + 2), QStringLiteral("/bin/sh -s"));
        const QString forward = arguments.at(arguments.indexOf(QStringLiteral("-L")) + 1);
        const QRegularExpression pattern(QStringLiteral("^(%1/run/fugue/ssh-[0-9a-f]{16}/s):127\\.0\\.0\\.1:(\\d+)$").arg(QRegularExpression::escape(m_root)));
        const QRegularExpressionMatch match = pattern.match(forward);
        QVERIFY2(match.hasMatch(), qPrintable(forward));
        const int port = match.captured(2).toInt();
        QVERIFY(port >= 20000 && port <= 60999 && port != 8765);
        // The socket's folders are the person's alone.
        struct stat info {};
        QCOMPARE(::stat(QFile::encodeName(QFileInfo(match.captured(1)).path()).constData(), &info), 0);
        QCOMPARE(int(info.st_mode & 0777), 0700);
        QCOMPARE(::stat(QFile::encodeName(path(QStringLiteral("run/fugue"))).constData(), &info), 0);
        QCOMPARE(int(info.st_mode & 0777), 0700);

        // The helper was started as the design says: loopback, a 0600 key file, the models, a per-session upload folder.
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--serve-http --listen 127.0.0.1 --port %1 --key-file ").arg(port)), qPrintable(log));
        QVERIFY(log.contains(QStringLiteral("--models %1").arg(path(QStringLiteral("models")))));
        QVERIFY(log.contains(QStringLiteral("--upload-dir ")));
        QVERIFY(log.contains(QStringLiteral("key-mode: 600")));
        QVERIFY(!log.contains(QStringLiteral("--cache")));
    }

    void nothingIsSentBeforeTheHelperSaysItServes() {
        writeText(path(QStringLiteral("helper-mode")), QStringLiteral("slow"));
        Host &host = addHost(QStringLiteral("slowbox"));
        const auto provider = providerFor(instanceFor(QStringLiteral("slowbox")));
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        QVERIFY(QFile::exists(path(QStringLiteral("served"))));
        QCOMPARE(host.early, 0);
        QCOMPARE(host.rejected, 0);
        QCOMPARE(host.server.requests().size(), 2); // the probe of the Unix forward (no key, after the serving line), and the describe
    }

    void providersOfOneHostShareOneSession() {
        addHost(QStringLiteral("gx10"));
        const auto a = providerFor(instanceFor(QStringLiteral("gx10")));
        const auto b = providerFor(instanceFor(QStringLiteral("gx10"), QStringLiteral("gx10 again"))); // another name, the same host: a throwaway provider
        int answered = 0;
        a->describe([&](const Result<Description> &r) { answered += r.ok(); });
        b->describe([&](const Result<Description> &r) { answered += r.ok(); });
        FUGUE_WAIT_COMPARE(answered, 2, 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 1);
        QCOMPARE(helperPids(), 1);
    }

    void twoHostsAtOnceHaveTheirOwnSessionsAndKeys() {
        Host &one = addHost(QStringLiteral("alpha"));
        Host &two = addHost(QStringLiteral("beta"));
        const auto a = providerFor(instanceFor(QStringLiteral("alpha")));
        const auto b = providerFor(instanceFor(QStringLiteral("beta")));
        QString engineA, engineB;
        a->describe([&](const Result<Description> &r) { engineA = r.ok() ? r->engine : QStringLiteral("failed"); });
        b->describe([&](const Result<Description> &r) { engineB = r.ok() ? r->engine : QStringLiteral("failed"); });
        FUGUE_WAIT_VERIFY(!engineA.isEmpty() && !engineB.isEmpty(), 5000);
        QVERIFY(engineA.endsWith(QStringLiteral("@alpha")) && engineB.endsWith(QStringLiteral("@beta")));
        QCOMPARE(one.rejected + two.rejected, 0);
        QCOMPARE(one.server.requests().size(), 2); // each: the probe of the Unix forward, and the describe
        QCOMPARE(two.server.requests().size(), 2);
        QVERIFY(keyOf(QStringLiteral("alpha")) != keyOf(QStringLiteral("beta")));
        QVERIFY2(starts(QStringLiteral("alpha")) + starts(QStringLiteral("beta")) == 2, qPrintable(readLogs(m_root, QStringLiteral("ssh"))));
    }

    void aJumpHostIsPassedAsMinusJ() {
        addHost(QStringLiteral("inner"));
        ProviderInstance instance = instanceFor(QStringLiteral("inner"));
        instance.settings.insert("jump", QStringLiteral("me@bastion,second"));
        instance.settings.insert("cache", path(QStringLiteral("cache dir")));
        instance.settings.insert("cache_max_gb", QStringLiteral("50"));
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        const QStringList arguments = argumentsOf(QStringLiteral("inner"));
        const qsizetype jump = arguments.indexOf(QStringLiteral("-J"));
        QVERIFY(jump > 0);
        QCOMPARE(arguments.at(jump + 1), QStringLiteral("me@bastion,second"));
        QVERIFY(jump < arguments.indexOf(QStringLiteral("--")));
        // A cache folder with a space reaches the helper as one argument, with its limit.
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--cache %1 --cache-max 50").arg(path(QStringLiteral("cache dir")))), qPrintable(log));
    }

    void anSshInstancesArgumentsAreExactlyWhatTheyWere() {
        // Pinned: the ssh target's fields are empty for an `ssh` instance, so its argv, its install shell's argv and its script do not change.
        SshHost host;
        host.destination = QStringLiteral("gx10");
        host.jump = QStringLiteral("me@bastion");
        host.hostName = QStringLiteral("10.0.0.9");
        QStringList expected{QStringLiteral("-T"), QStringLiteral("-e"), QStringLiteral("none")};
        for (const char *option : {"BatchMode=yes", "ConnectTimeout=15", "ServerAliveInterval=15", "ServerAliveCountMax=4", "ExitOnForwardFailure=yes",
                                   "StreamLocalBindUnlink=yes", "StreamLocalBindMask=0177", "ControlPath=none", "RemoteCommand=none", "ForwardAgent=no",
                                   "ForwardX11=no", "LogLevel=ERROR"})
            expected << QStringLiteral("-o") << QLatin1String(option);
        expected << QStringLiteral("-o") << QStringLiteral("HostName=10.0.0.9") << QStringLiteral("-J") << QStringLiteral("me@bastion")
                 << QStringLiteral("-L") << QStringLiteral("/s:127.0.0.1:20001") << QStringLiteral("--") << QStringLiteral("gx10") << QStringLiteral("/bin/sh -s");
        QCOMPARE(sshArguments(host, QStringLiteral("/s"), 20001), expected);
        QCOMPARE(SshShell(QStringLiteral("gx10"), {}, QStringLiteral("me@bastion")).arguments(),
                 (QStringList{QStringLiteral("-o"), QStringLiteral("BatchMode=yes"), QStringLiteral("-o"), QStringLiteral("ConnectTimeout=15"),
                              QStringLiteral("-o"), QStringLiteral("ServerAliveInterval=30"), QStringLiteral("-J"), QStringLiteral("me@bastion"),
                              QStringLiteral("--"), QStringLiteral("gx10"), QStringLiteral("/bin/sh -s")}));
        QVERIFY(!QString::fromUtf8(sshScript(host, "k", 20001)).contains(QLatin1String("XDG_STATE_HOME")));
    }

    void aPodTargetReachesBothTheSessionAndTheInstallBeforeTheDashes() {
        SshHost host;
        host.destination = QStringLiteral("root@203.0.113.7");
        host.port = 40022;
        host.identityFile = QStringLiteral("/k/pod/id_ed25519");
        host.knownHostsFile = QStringLiteral("/k/pod/known_hosts");
        host.hostKeyAlias = QStringLiteral("fugue-pod-abc123");
        host.noUserConfig = true;
        host.strictHostKey = true;
        QVERIFY(validSshTarget(host));
        const QList<QStringList> both{sshArguments(host, QStringLiteral("/s"), 20001), SshShell(host).arguments()};
        for (const QStringList &arguments : both) {
            const qsizetype dashes = arguments.indexOf(QStringLiteral("--"));
            QVERIFY(dashes > 0);
            const QStringList before = arguments.mid(0, dashes);
            QCOMPARE(arguments.at(dashes + 1), host.destination);
            const auto pair = [&](const QString &flag, const QString &value) {
                for (qsizetype at = before.indexOf(flag); at >= 0 && at + 1 < before.size(); at = before.indexOf(flag, at + 1))
                    if (before.at(at + 1) == value)
                        return true;
                return false;
            };
            QVERIFY(pair(QStringLiteral("-F"), QStringLiteral("none")));
            QVERIFY(pair(QStringLiteral("-p"), QStringLiteral("40022")));
            QVERIFY(pair(QStringLiteral("-i"), host.identityFile));
            for (const char *option : {"IdentitiesOnly=yes", "IdentityAgent=none", "UserKnownHostsFile=/k/pod/known_hosts", "GlobalKnownHostsFile=/dev/null",
                                       "HostKeyAlias=fugue-pod-abc123", "CheckHostIP=no", "StrictHostKeyChecking=yes"})
                QVERIFY2(pair(QStringLiteral("-o"), QLatin1String(option)), option);
        }
        host.strictHostKey = false;
        QVERIFY(SshShell(host).arguments().contains(QStringLiteral("StrictHostKeyChecking=accept-new")));
        // The same options, in the same order, for both: one builder.
        QCOMPARE(sshTargetArguments(host), sshTargetArguments(host));
    }

    void aPodTargetsFieldsAreChecked() {
        SshHost host;
        host.destination = QStringLiteral("root@h");
        QVERIFY(validSshTarget(host));
        const auto bad = [&](const std::function<void(SshHost &)> &change) {
            SshHost copy = host;
            change(copy);
            return !validSshTarget(copy);
        };
        QVERIFY(bad([](SshHost &h) { h.port = 70000; }));
        QVERIFY(bad([](SshHost &h) { h.port = -1; }));
        QVERIFY(bad([](SshHost &h) { h.identityFile = QStringLiteral("relative/key"); }));
        QVERIFY(bad([](SshHost &h) { h.knownHostsFile = QStringLiteral("/k/known\nhosts"); }));
        QVERIFY(bad([](SshHost &h) { h.stateHome = QStringLiteral("state"); }));
        QVERIFY(bad([](SshHost &h) { h.hostKeyAlias = QStringLiteral("Bad Alias"); }));
    }

    void aPodTargetChangesTheFingerprintAndExportsTheStateHome() {
        SshHost base;
        base.destination = QStringLiteral("root@h");
        base.port = 22;
        base.identityFile = QStringLiteral("/k/a");
        SshHost otherPort = base;
        otherPort.port = 23;
        SshHost otherKey = base;
        otherKey.identityFile = QStringLiteral("/k/b");
        QVERIFY(base.fingerprint() != otherPort.fingerprint());
        QVERIFY(base.fingerprint() != otherKey.fingerprint());
        base.stateHome = QStringLiteral("/workspace/state");
        const QString script = QString::fromUtf8(sshScript(base, "k", 20001));
        QVERIFY(script.contains(QStringLiteral("XDG_STATE_HOME='/workspace/state' \"$helper\"")));
    }

    void anOptionLookingJumpOrDestinationNeverReachesSsh() {
        for (const QString &bad : {QStringLiteral("-oProxyCommand=touch x"), QStringLiteral("a b"), QStringLiteral("")}) {
            ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
            instance.address = QStringLiteral("ssh://") + bad;
            const auto provider = providerFor(instance);
            if (!provider)
                continue; // an empty destination is refused at once
            const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
            QVERIFY(!described.ok());
            QCOMPARE(described.error().code, QStringLiteral("provider_unreachable"));
        }
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("jump", QStringLiteral("-oProxyCommand=x"));
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY(!described.ok());
        QCOMPARE(readLogs(m_root, QStringLiteral("ssh")), QString()); // ssh was never started
    }

    // --- ssh dies, and comes back ---

    void sshDyingMidJobFailsTheJobAndTheNextOneReconnects() {
        Host &host = addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        const Result<QString> job = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(job.ok(), qPrintable(why(job)));
        JobStatus last;
        QObject::connect(provider.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { last = status; });
        FUGUE_WAIT_VERIFY(host.server.requestsTo("POST", "/fugue/v1/status").size() >= 1, 5000);
        const QStringList pids = readText(path(QStringLiteral("gx10/ssh.pids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QCOMPARE(pids.size(), 1);
        ::kill(pids.first().toInt(), SIGKILL); // the network goes
        FUGUE_WAIT_VERIFY(last.isTerminal(), 5000);
        QCOMPARE(last.state, QStringLiteral("error"));
        QCOMPARE(last.error.code, QStringLiteral("provider_unreachable"));
        QVERIFY2(last.error.message.contains(QStringLiteral("ssh session")), qPrintable(last.error.message));
        QVERIFY2(last.error.message.contains(QStringLiteral("gx10")), qPrintable(last.error.message));
        // The remote script ended the helper and removed its key and uploads when its stdin closed.
        FUGUE_WAIT_COMPARE(helperPids(), 0, 3000);
        FUGUE_WAIT_VERIFY(QDir(path(QStringLiteral("gx10/tmp"))).entryList(QStringList{QStringLiteral("fugue-ssh.*")}, QDir::Dirs).isEmpty(), 3000);

        // A job's operation of the ended generation is refused at once; it does not start a session (only describe, submit, models and fetch do).
        const Result<QStringList> kept = await<QStringList>([&](Reply<QStringList> r) { provider->keepBlobs({QString(64, QLatin1Char('a'))}, r); });
        QVERIFY(!kept.ok());
        QCOMPARE(kept.error().code, QStringLiteral("provider_unreachable"));
        QCOMPARE(starts(QStringLiteral("gx10")), 1);

        // The next job starts a second session: another key, another socket.
        const QString firstKey = keyOf(QStringLiteral("gx10"));
        const Result<QString> again = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(again.ok(), qPrintable(why(again)));
        FUGUE_WAIT_COMPARE(starts(QStringLiteral("gx10")), 2, 5000); // a job of a cold host has its id at once; the session starts behind it
        FUGUE_WAIT_VERIFY(keyOf(QStringLiteral("gx10")) != firstKey, 5000);
        QVERIFY(argumentsOf(QStringLiteral("gx10"), 0).at(argumentsOf(QStringLiteral("gx10"), 0).indexOf(QStringLiteral("-L")) + 1) !=
                argumentsOf(QStringLiteral("gx10"), 1).at(argumentsOf(QStringLiteral("gx10"), 1).indexOf(QStringLiteral("-L")) + 1));
        QCOMPARE(host.rejected, 0);
    }

    // A cold session says what it waits for, and a restart says the models load again (spec 8.7).
    void aColdStartSaysConnectingAndARestartSaysReloadingModels() {
        Host &host = addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QStringList messages;
        QObject::connect(provider.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { messages << status.message; });
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(first.ok(), qPrintable(why(first)));
        FUGUE_WAIT_VERIFY(host.server.requestsTo("POST", "/fugue/v1/status").size() >= 1, 5000);
        QVERIFY2(messages.contains(QStringLiteral("Connecting to gx10…")), qPrintable(messages.join('|')));
        QVERIFY(!messages.contains(QStringLiteral("Reloading models…"))); // the first session loads nothing again
        const QStringList pids = readText(path(QStringLiteral("gx10/ssh.pids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        ::kill(pids.first().toInt(), SIGKILL);
        FUGUE_WAIT_VERIFY(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(first.value(), r); }).value().isTerminal(), 5000);
        messages.clear();
        const Result<QString> second = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(second.ok(), qPrintable(why(second)));
        FUGUE_WAIT_VERIFY(messages.contains(QStringLiteral("Reloading models…")), 5000);
        QVERIFY(messages.contains(QStringLiteral("Connecting to gx10…")));
    }

    // A job made for a cold host while the end of the old session is still on its way (`ended` is queued) waits for its own session: the
    // late end of the old one does not fail it.
    void aColdJobIsNotFailedByTheLateEndOfTheSessionBeforeIt() {
        Host &host = addHost(QStringLiteral("gx10"));
        host.server.on("POST", "/fugue/v1/status", [](const HttpRequest &) { return HttpResponse{200, json({{"state", "done"}})}; });
        host.server.on("POST", "/fugue/v1/result", [](const HttpRequest &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("idle_timeout_s", QStringLiteral("1"));
        const auto provider = providerFor(instance);
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY(first.ok());
        FUGUE_WAIT_COMPARE(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(first.value(), r); }).value().state, QStringLiteral("done"), 5000);
        // With this thread not running events, the session's idle stop ends the session and queues `ended` for it; the next job meets the
        // session already gone, then the old session's end arrives.
        QThread::msleep(2200);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(job.ok(), qPrintable(why(job)));
        QVERIFY2(job.value().startsWith(QStringLiteral("start-")), qPrintable(job.value()));
        JobStatus status;
        FUGUE_WAIT_VERIFY((status = await<JobStatus>([&](Reply<JobStatus> r) { provider->status(job.value(), r); }).value()).state == QLatin1String("done"), 5000);
        QVERIFY(status.error.code.isEmpty());
    }

    // An add-on installed while a helper runs (#997): an ONNX Runtime never takes a new provider, so the session is restarted before the next
    // job, never under one in flight. The job out when it finished goes on and ends on the old helper; the job after it gets a new one.
    void anAddonInstallRestartsTheSessionBeforeTheNextJobNotUnderOne() {
        Host &host = addHost(QStringLiteral("gx10"));
        auto hold = std::make_shared<std::atomic<bool>>(true);
        host.server.on("POST", "/fugue/v1/status", [hold](const HttpRequest &) {
            return HttpResponse{200, json({{"state", hold->load() ? "running" : "done"}})};
        });
        host.server.on("POST", "/fugue/v1/result", [](const HttpRequest &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        const ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        const auto provider = providerFor(instance);
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok()); // its operations: a job may read another's output
        const auto stateOf = [&](const QString &id) { return await<JobStatus>([&](Reply<JobStatus> r) { provider->status(id, r); }).value().state; };
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(first.ok(), qPrintable(why(first)));
        FUGUE_WAIT_VERIFY(host.server.requestsTo("POST", "/fugue/v1/status").size() >= 1, 5000);
        const auto session = SshSession::forHost(sshHostOf(instance));
        const quint64 before = session->current().value().generation;

        AddonInstallJob job; // no steps: an install that succeeds at once
        job.host = sshHostOf(instance);
        struct NoShell : RemoteShell { // nothing is run: there are no steps
            RemoteResult run(const QString &, const QByteArray &, const std::function<void(const QString &)> &) override { return {}; }
        };
        job.shell = [](const SshHost &, std::function<bool()>) -> std::unique_ptr<RemoteShell> { return std::make_unique<NoShell>(); };
        const auto addon = std::make_shared<HostAddon>();
        startAddonInstall(addon, job, [](std::function<void()> work) { work(); });
        QCOMPARE(addon->state(), HostAddon::State::Installed);
        FUGUE_WAIT_VERIFY(session->isStale(before), 5000);

        // A job while the first is out goes to the same helper: the first is never ended for the restart.
        const Result<QString> second = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(second.ok(), qPrintable(why(second)));
        hold->store(false);
        FUGUE_WAIT_COMPARE(stateOf(first.value()), QStringLiteral("done"), 5000);
        FUGUE_WAIT_COMPARE(stateOf(second.value()), QStringLiteral("done"), 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 1);

        // None out: the next job restarts the session first and runs on the new helper. A job that reads it, made before the restart, waits
        // with it: the end of the stale session does not fail it.
        QString third, reader;
        provider->submit(sample(), [&](const Result<QString> &sent) {
            third = sent.ok() ? sent.value() : why(sent);
            JobRequest reads = sample();
            reads.inputs.insert(QStringLiteral("image"), QJsonObject{{"job", third}, {"output", "image"}});
            provider->submit(reads, [&](const Result<QString> &linked) { reader = linked.ok() ? linked.value() : why(linked); });
        });
        FUGUE_WAIT_VERIFY(!reader.isEmpty(), 5000);
        QVERIFY2(third.startsWith(QStringLiteral("start-")) && reader.startsWith(QStringLiteral("link-")), qPrintable(third + QLatin1Char(' ') + reader));
        FUGUE_WAIT_COMPARE(stateOf(third), QStringLiteral("done"), 5000);
        FUGUE_WAIT_COMPARE(stateOf(reader), QStringLiteral("done"), 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 2);
        QVERIFY(session->current().value().generation > before);
        QVERIFY(!session->isStale(session->current().value().generation));
        QCOMPARE(stateOf(first.value()), QStringLiteral("done")); // the restart failed nothing that had ended
    }

    // A provider whose session ended (the idle stop) meets a stale helper another provider started: its cold job restarts it too, rather than
    // join it (#997).
    void aColdJobRestartsTheStaleSessionItWouldJoin() {
        Host &host = addHost(QStringLiteral("gx10"));
        host.server.on("POST", "/fugue/v1/status", [](const HttpRequest &) { return HttpResponse{200, json({{"state", "done"}})}; });
        host.server.on("POST", "/fugue/v1/result", [](const HttpRequest &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        const ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        const auto provider = providerFor(instance);
        const auto other = providerFor(instanceFor(QStringLiteral("gx10"), QStringLiteral("gx10 again")));
        const auto stateOf = [&](const QString &id) { return await<JobStatus>([&](Reply<JobStatus> r) { provider->status(id, r); }).value().state; };
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(first.ok(), qPrintable(why(first)));
        FUGUE_WAIT_COMPARE(stateOf(first.value()), QStringLiteral("done"), 5000);
        const auto session = SshSession::forHost(sshHostOf(instance));
        session->restart(); // as the idle stop: this provider's generation is over
        FUGUE_WAIT_VERIFY(!session->current(), 5000);
        bool described = false;
        other->describe([&](const Result<Description> &r) { described = r.ok(); }); // the other starts the next one
        FUGUE_WAIT_VERIFY(described, 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 2);
        const quint64 up = session->current().value().generation;
        session->markStale();
        FUGUE_WAIT_VERIFY(session->isStale(up), 5000);

        const Result<QString> next = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(next.ok(), qPrintable(why(next)));
        FUGUE_WAIT_COMPARE(stateOf(next.value()), QStringLiteral("done"), 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 3);
        QVERIFY(session->current().value().generation > up);
    }

    // A stale session is not restarted under work no job of the provider shows: a fetch on the host (fetchOnHost, its own provider) holds it.
    // The job meanwhile goes to the old helper; the job after the fetch ended gets a new one.
    void aStaleSessionWithAFetchOutIsRestartedOnlyAfterTheFetch() {
        Host &host = addHost(QStringLiteral("gx10"));
        auto fetching = std::make_shared<std::atomic<bool>>(true);
        host.server.on("POST", "/fugue/v1/status", [](const HttpRequest &) { return HttpResponse{200, json({{"state", "done"}})}; });
        host.server.on("POST", "/fugue/v1/result", [](const HttpRequest &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        host.server.on("POST", "/fugue/v1/fetch", [](const HttpRequest &) { return HttpResponse{200, json({{"name", "m/a.gguf"}, {"state", "running"}})}; });
        host.server.on("POST", "/fugue/v1/fetch_status", [fetching](const HttpRequest &) {
            return HttpResponse{200, json({{"name", "m/a.gguf"}, {"state", fetching->load() ? "running" : "done"}, {"received", 1}, {"size", 2}})};
        });
        host.server.on("POST", "/fugue/v1/models", [](const HttpRequest &) { return HttpResponse{200, json({{"models", QJsonArray()}})}; });
        const ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        const auto provider = providerFor(instance);
        const auto stateOf = [&](const QString &id) { return await<JobStatus>([&](Reply<JobStatus> r) { provider->status(id, r); }).value().state; };
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(first.ok(), qPrintable(why(first)));
        FUGUE_WAIT_COMPARE(stateOf(first.value()), QStringLiteral("done"), 5000);

        HostFetchJob job;
        job.name = QStringLiteral("m/a.gguf");
        job.sha256 = QString(64, QLatin1Char('a'));
        job.size = 2;
        job.source = QUrl(QStringLiteral("https://example.invalid/a.gguf"));
        Errors fetched{makeError(QStringLiteral("unfinished"), QStringLiteral("the fetch did not end"))};
        std::unique_ptr<QThread> worker(QThread::create([&] { fetched = fetchOnHost(instance, job, {}, {}, {}, 50); }));
        worker->start();
        FUGUE_WAIT_VERIFY(!host.server.requestsTo("POST", "/fugue/v1/fetch_status").isEmpty(), 5000);
        const auto session = SshSession::forHost(sshHostOf(instance));
        const quint64 before = session->current().value().generation;
        session->markStale();
        FUGUE_WAIT_VERIFY(session->isStale(before), 5000);

        const Result<QString> second = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(second.ok(), qPrintable(why(second)));
        FUGUE_WAIT_COMPARE(stateOf(second.value()), QStringLiteral("done"), 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 1); // the fetch is still going on the old helper
        QVERIFY(session->isCurrent(before));

        fetching->store(false);
        FUGUE_WAIT_VERIFY(worker->isFinished(), 5000);
        QVERIFY2(fetched.isEmpty(), qPrintable(fetched.value(0).message));
        const Result<QString> third = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(third.ok(), qPrintable(why(third)));
        FUGUE_WAIT_COMPARE(stateOf(third.value()), QStringLiteral("done"), 5000);
        QCOMPARE(starts(QStringLiteral("gx10")), 2);
        QVERIFY(!session->isStale(session->current().value().generation));
    }

    // A cold job cancelled before its session is up leaves the session usable: the next job does not claim to connect again.
    void aCancelledColdJobStillLetsTheNextJoinTheSession() {
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY(first.ok());
        QVERIFY(await<QString>([&](Reply<QString> r) { provider->cancel(first.value(), r); }).ok());
        QStringList messages;
        QObject::connect(provider.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { messages << status.message; });
        const auto session = SshSession::forHost(sshHostOf(instanceFor(QStringLiteral("gx10"))));
        FUGUE_WAIT_VERIFY(session->current().has_value(), 5000); // its session came up although nobody wanted it
        const Result<QString> second = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY(second.ok());
        QVERIFY2(!second.value().startsWith(QStringLiteral("start-")), qPrintable(second.value()));
        QTest::qWait(100);
        QVERIFY2(!messages.contains(QStringLiteral("Connecting to gx10…")), qPrintable(messages.join('|')));
    }

    void aJobFromAnEndedGenerationIsNeverPolledOnTheNewOne() {
        Host &host = addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        const Result<QString> job = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY(job.ok());
        FUGUE_WAIT_VERIFY(host.server.requestsTo("POST", "/fugue/v1/status").size() >= 1, 5000); // the session starts behind the job's id
        const QStringList pids = readText(path(QStringLiteral("gx10/ssh.pids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        ::kill(pids.first().toInt(), SIGKILL);
        FUGUE_WAIT_VERIFY(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(job.value(), r); }).value().isTerminal(), 5000);
        // Another provider of the host starts generation 2; this one's old job stays failed, and its status is not asked of the new helper.
        const auto other = providerFor(instanceFor(QStringLiteral("gx10"), QStringLiteral("other")));
        QVERIFY(await<Description>([&](Reply<Description> r) { other->describe(r); }).ok());
        const int before = int(host.server.requestsTo("POST", "/fugue/v1/status").size());
        QTest::qWait(150); // several poll periods (20 ms): the old job is terminal, nothing is sent for it
        QCOMPARE(int(host.server.requestsTo("POST", "/fugue/v1/status").size()), before);
        QCOMPARE(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(job.value(), r); }).value().state, QStringLiteral("error"));
    }

    // The helper numbers its jobs from 1 in each process: a finished job of the first session and a new job of the second are both "1" on their
    // hosts. The provider's ids name the generation, so the new one never takes the old one's place, and a job that reads the old one is refused.
    void idsNeverCollideAcrossSessionsAndALinkToAnEndedSessionIsRefused() {
        Host &host = addHost(QStringLiteral("gx10"));
        host.server.on("POST", "/fugue/v1/submit", [](const HttpRequest &) { return HttpResponse{200, json({{"job", "1"}})}; });
        host.server.on("POST", "/fugue/v1/status", [](const HttpRequest &) { return HttpResponse{200, json({{"state", "done"}})}; });
        host.server.on("POST", "/fugue/v1/result", [](const HttpRequest &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        const Result<QString> first = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(first.ok(), qPrintable(why(first)));
        QCOMPARE(first.value(), QStringLiteral("s1-1"));
        FUGUE_WAIT_COMPARE(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(first.value(), r); }).value().state, QStringLiteral("done"), 5000);

        const QStringList pids = readText(path(QStringLiteral("gx10/ssh.pids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        ::kill(pids.first().toInt(), SIGKILL);
        FUGUE_WAIT_COMPARE(helperPids(), 0, 10000); // a bound, not a wait: a loaded suite took over 3 s
        FUGUE_WAIT_VERIFY(!await<QStringList>([&](Reply<QStringList> r) { provider->keepBlobs({QString(64, QLatin1Char('a'))}, r); }).ok(), 3000); // it knows
        const Result<QString> second = await<QString>([&](Reply<QString> r) { provider->submit(sample(), r); });
        QVERIFY2(second.ok(), qPrintable(why(second)));
        QVERIFY(second.value() != first.value()); // the host's "1" again, another job: a cold host's job has an id of its own (start-N)
        QVERIFY(second.value().startsWith(QStringLiteral("start-")));
        FUGUE_WAIT_COMPARE(host.server.requestsTo("POST", "/fugue/v1/submit").size(), qsizetype(2), 5000);
        QCOMPARE(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(first.value(), r); }).value().state, QStringLiteral("done")); // not replaced

        JobRequest reads = sample();
        reads.inputs.insert("latent", QJsonObject{{"job", first.value()}, {"output", "latent"}});
        const Result<QString> linked = await<QString>([&](Reply<QString> r) { provider->submit(reads, r); });
        QVERIFY2(linked.ok(), qPrintable(why(linked)));
        QVERIFY(linked->startsWith(QStringLiteral("link-")));
        FUGUE_WAIT_VERIFY(await<JobStatus>([&](Reply<JobStatus> r) { provider->status(linked.value(), r); }).value().isTerminal(), 3000);
        const JobStatus refused = await<JobStatus>([&](Reply<JobStatus> r) { provider->status(linked.value(), r); }).value();
        QCOMPARE(refused.state, QStringLiteral("error"));
        QCOMPARE(refused.error.code, QStringLiteral("blob_missing"));
        QCOMPARE(host.server.requestsTo("POST", "/fugue/v1/submit").size(), qsizetype(2)); // the link never reached the host
    }

    // A request of a job whose session ended goes nowhere: it fails as unreachable at once (a blob download, a chunk, a result file).
    void aBlobDownloadAfterTheSessionEndedFailsAtOnce() {
        Host &host = addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        const QStringList pids = readText(path(QStringLiteral("gx10/ssh.pids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        ::kill(pids.first().toInt(), SIGKILL);
        FUGUE_WAIT_COMPARE(helperPids(), 0, 3000);
        // The helper being gone is not the session being seen as ended: wait for the condition the test is about.
        const auto session = SshSession::forHost(sshHostOf(instanceFor(QStringLiteral("gx10"))));
        FUGUE_WAIT_VERIFY(!session->current().has_value(), 3000);
        const int before = int(host.server.requests().size());
        const Result<QString> got = await<QString>([&](Reply<QString> r) { provider->downloadBlob(QString(64, QLatin1Char('a')), 10, path(QStringLiteral("out/x")), r); });
        QVERIFY(!got.ok());
        QCOMPARE(got.error().code, QStringLiteral("provider_unreachable"));
        QVERIFY2(got.error().message.contains(QStringLiteral("ssh session ended")), qPrintable(got.error().message));
        QCOMPARE(int(host.server.requests().size()), before);
        QCOMPARE(starts(QStringLiteral("gx10")), 1); // it did not start another session
    }

    // --- folders: a planted link, a killed Fugue, a session that is still up, leftovers on the host ---

    void aPlantedSymlinkInTheRuntimeFolderIsNeverFollowedOrSwept() {
        QDir().mkpath(path(QStringLiteral("victim/ssh-old")));
        ::symlink(QFile::encodeName(path(QStringLiteral("victim"))).constData(), QFile::encodeName(path(QStringLiteral("run/fugue"))).constData());
        QProcess::execute(QStringLiteral("touch"), {QStringLiteral("-d"), QStringLiteral("10 days ago"), path(QStringLiteral("victim/ssh-old"))});
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY2(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok(), "it still works, with a folder of mkdtemp");
        QVERIFY(QFileInfo::exists(path(QStringLiteral("victim/ssh-old")))); // not swept
        QCOMPARE(QDir(path(QStringLiteral("victim"))).entryList(QStringList{QStringLiteral("ssh-*")}, QDir::Dirs).size(), 1); // and nothing made there
        const QStringList arguments = argumentsOf(QStringLiteral("gx10"));
        const QString forward = arguments.at(arguments.indexOf(QStringLiteral("-L")) + 1);
        QVERIFY2(forward.startsWith(QDir::tempPath() + QStringLiteral("/fugue-ssh-")), qPrintable(forward));
    }

    void aFolderOfAKilledFugueIsSweptButNotOneWhoseSocketIsListening() {
        QDir().mkpath(path(QStringLiteral("run/fugue")));
        ::chmod(QFile::encodeName(path(QStringLiteral("run/fugue"))).constData(), 0700);
        QDir().mkpath(path(QStringLiteral("run/fugue/ssh-dead")));
        QDir().mkpath(path(QStringLiteral("run/fugue/ssh-live")));
        QDir().mkpath(path(QStringLiteral("run/fugue/ssh-fresh")));
        QLocalServer live; // a session of another process (idle time 0, up for days)
        QVERIFY(live.listen(path(QStringLiteral("run/fugue/ssh-live/s"))));
        for (const char *name : {"ssh-dead", "ssh-live"})
            QProcess::execute(QStringLiteral("touch"), {QStringLiteral("-d"), QStringLiteral("10 days ago"), path(QStringLiteral("run/fugue/") + QLatin1String(name))});
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        QVERIFY(!QFileInfo::exists(path(QStringLiteral("run/fugue/ssh-dead"))));
        QVERIFY(QFileInfo::exists(path(QStringLiteral("run/fugue/ssh-live"))));
        QVERIFY(QFileInfo::exists(path(QStringLiteral("run/fugue/ssh-fresh")))); // less than a day old
    }

    void theHostSweepsItsLeftoversButNotAFolderWhoseShellIsAlive() {
        addHost(QStringLiteral("gx10"));
        const QString home = path(QStringLiteral("gx10/home"));
        const QString tmp = path(QStringLiteral("gx10/tmp"));
        const QString me = QString::number(QCoreApplication::applicationPid()); // a process that is alive
        for (const QString &folder : {home + QStringLiteral("/.cache/fugue/ssh-uploads/dead"), home + QStringLiteral("/.cache/fugue/ssh-uploads/live"),
                                      tmp + QStringLiteral("/fugue-ssh.dead"), tmp + QStringLiteral("/fugue-ssh.live"), tmp + QStringLiteral("/fugue-ssh.new")})
            QDir().mkpath(folder);
        for (const QString &folder : {home + QStringLiteral("/.cache/fugue/ssh-uploads/live"), tmp + QStringLiteral("/fugue-ssh.live")})
            writeText(folder + QStringLiteral("/pid"), me);
        for (const QString &folder : {home + QStringLiteral("/.cache/fugue/ssh-uploads/dead"), tmp + QStringLiteral("/fugue-ssh.dead")})
            writeText(folder + QStringLiteral("/pid"), QStringLiteral("999999999"));
        for (const QString &folder : {home + QStringLiteral("/.cache/fugue/ssh-uploads/dead"), home + QStringLiteral("/.cache/fugue/ssh-uploads/live"), tmp + QStringLiteral("/fugue-ssh.dead"),
                                      tmp + QStringLiteral("/fugue-ssh.live")})
            QProcess::execute(QStringLiteral("touch"), {QStringLiteral("-d"), QStringLiteral("5 days ago"), folder});
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        QVERIFY(!QFileInfo::exists(home + QStringLiteral("/.cache/fugue/ssh-uploads/dead")));
        QVERIFY(!QFileInfo::exists(tmp + QStringLiteral("/fugue-ssh.dead")));
        QVERIFY(QFileInfo::exists(home + QStringLiteral("/.cache/fugue/ssh-uploads/live")));
        QVERIFY(QFileInfo::exists(tmp + QStringLiteral("/fugue-ssh.live")));
        QVERIFY(QFileInfo::exists(tmp + QStringLiteral("/fugue-ssh.new"))); // under a day
    }

    // --- the idle stop ---

    void aSessionThatRanNoJobStopsEarlyAndStartsAgainOnDemand() {
        addHost(QStringLiteral("gx10"));
        SshHost host = sshHostOf(instanceFor(QStringLiteral("gx10")));
        host.firstIdleMs = 250;
        host.idleMs = 5000;
        const auto session = SshSession::forHost(host);
        QList<quint64> ended;
        QObject listener;
        QObject::connect(session.get(), &SshSession::ended, &listener, [&](quint64 generation, const QString &) { ended << generation; });
        std::optional<SshTunnel> first, second;
        session->acquire(&listener, [&](const SshTunnel &tunnel, const Error &error) { QVERIFY(error.code.isEmpty()); first = tunnel; });
        FUGUE_WAIT_VERIFY(first.has_value(), 5000);
        QVERIFY(session->isCurrent(first->generation));
        FUGUE_WAIT_COMPARE(ended.size(), 1, 5000); // the idle stop: stdin closed, the helper ended on the host
        QCOMPARE(ended.first(), first->generation);
        QVERIFY(!session->isCurrent(first->generation));
        FUGUE_WAIT_COMPARE(helperPids(), 0, 3000);
        FUGUE_WAIT_VERIFY(!QFile::exists(QFileInfo(first->socket).path()), 3000); // Fugue's socket folder is gone
        session->acquire(&listener, [&](const SshTunnel &tunnel, const Error &) { second = tunnel; });
        FUGUE_WAIT_VERIFY(second.has_value(), 5000);
        QCOMPARE(second->generation, first->generation + 1);
        QVERIFY(second->key != first->key);
    }

    void activityKeepsASessionAliveAndStopsItAfterTheIdleTime() {
        addHost(QStringLiteral("gx10"));
        SshHost host = sshHostOf(instanceFor(QStringLiteral("gx10")));
        host.firstIdleMs = 250; // 5 times the 50 ms between touches: a loaded machine's late wake-up must not end the session early
        host.idleMs = 400;
        const auto session = SshSession::forHost(host);
        QObject listener;
        int ended = 0;
        QObject::connect(session.get(), &SshSession::ended, &listener, [&](quint64, const QString &) { ++ended; });
        bool up = false;
        session->acquire(&listener, [&](const SshTunnel &, const Error &) { up = true; });
        FUGUE_WAIT_VERIFY(up, 5000);
        for (int i = 0; i < 10; ++i) { // 10 x 50 ms of activity: longer than firstIdleMs, and longer than idleMs in all
            session->touch();
            QTest::qWait(50);
        }
        QCOMPARE(ended, 0);
        FUGUE_WAIT_COMPARE(ended, 1, 5000);
    }

    void aSessionThatNeverServesTimesOutWithItsOutput() {
        writeText(path(QStringLiteral("helper-mode")), QStringLiteral("silent"));
        addHost(QStringLiteral("gx10"));
        SshHost host = sshHostOf(instanceFor(QStringLiteral("gx10")));
        host.startTimeoutMs = 200;
        const auto session = SshSession::forHost(host);
        QObject listener;
        Error error;
        bool done = false;
        session->acquire(&listener, [&](const SshTunnel &, const Error &e) { error = e; done = true; });
        FUGUE_WAIT_VERIFY(done, 5000);
        QCOMPARE(error.code, QStringLiteral("provider_unreachable"));
        QVERIFY2(error.message.contains(QStringLiteral("did not answer")), qPrintable(error.message));
    }

    // --- errors: what ssh and the script say, in plain words ---

    void everyStartupErrorSaysWhatToDo_data() {
        QTest::addColumn<QString>("said");
        QTest::addColumn<QString>("message");
        QTest::addColumn<QString>("hint");
        QTest::newRow("unknown host key") << QStringLiteral("No ED25519 host key is known for gx10 and you have requested strict checking.\nHost key verification failed.")
                                          << QStringLiteral("host key of gx10 is not known") << QStringLiteral("ssh gx10");
        QTest::newRow("changed host key") << QStringLiteral("@@@ WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED! @@@\nHost key verification failed.")
                                          << QStringLiteral("host key of gx10 has changed") << QStringLiteral("known_hosts");
        QTest::newRow("passphrase and no agent") << QStringLiteral("bernard@gx10: Permission denied (publickey,password).")
                                                 << QStringLiteral("could not log in") << QStringLiteral("ssh-add");
        QTest::newRow("the forward fails") << QStringLiteral("channel 0: open failed: administratively prohibited: open failed")
                                           << QStringLiteral("would not let ssh forward") << QStringLiteral("AllowTcpForwarding");
        QTest::newRow("not reachable") << QStringLiteral("ssh: Could not resolve hostname gx10: Name or service not known")
                                       << QStringLiteral("cannot reach gx10") << QStringLiteral("works in a terminal");
    }

    void everyStartupErrorSaysWhatToDo() {
        QFETCH(QString, said);
        QFETCH(QString, message);
        QFETCH(QString, hint);
        addHost(QStringLiteral("gx10"));
        writeText(path(QStringLiteral("gx10/fail")), said + QLatin1Char('\n'));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY(!described.ok());
        const Error error = described.error();
        QCOMPARE(error.code, QStringLiteral("provider_unreachable"));
        QVERIFY2(error.message.contains(message), qPrintable(error.message));
        QVERIFY2(error.message.contains(QStringLiteral("ssh said: ")), qPrintable(error.message)); // ssh's own line, trimmed
        QVERIFY2(error.hint.contains(hint), qPrintable(error.hint));
    }

    void aHelperMissingAtThePathIsSaidByTheScript() {
        addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("helper", QStringLiteral("~/nowhere/fugue-helper"));
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY(!described.ok());
        QVERIFY2(described.error().message.contains(QStringLiteral("no Fugue helper on gx10")), qPrintable(why(described)));
        QVERIFY2(described.error().message.contains(path(QStringLiteral("gx10/home/nowhere/fugue-helper"))), qPrintable(why(described))); // ~ is the host's home
        QVERIFY2(described.error().hint.contains(QStringLiteral("Helper path")), qPrintable(why(described)));
    }

    // Install helper is for a host with no helper at the path, not for an old build or any other failure: the check says which.
    void theCheckSaysWhenTheHelperIsMissingAndOnlyThen() {
        addHost(QStringLiteral("gx10"));
        ProviderInstance missing = instanceFor(QStringLiteral("gx10"));
        missing.settings.insert("helper", QStringLiteral("~/nowhere/fugue-helper"));
        SshCheck got;
        bool done = false;
        checkSshHost(missing, [&](const SshCheck &check) { got = check; done = true; });
        QVERIFY(fugue::test::waitUntil([&] { return done; }, 30000));
        QVERIFY(!got.ok);
        QVERIFY2(got.helperMissing, qPrintable(got.text + got.hint));
        // A host with no model folders fails too, but that is not a missing helper.
        ProviderInstance folders = instanceFor(QStringLiteral("gx10"));
        folders.settings.remove("models");
        done = false;
        checkSshHost(folders, [&](const SshCheck &check) { got = check; done = true; });
        QVERIFY(fugue::test::waitUntil([&] { return done; }, 30000));
        QVERIFY(!got.ok);
        QVERIFY(!got.helperMissing);
        QVERIFY(got.noModelFolders); // so the window lets the person add the first folder
        // A later attempt does not carry the earlier one's finding: the helper missing now, the folders no longer.
        folders.settings.insert("helper", QStringLiteral("~/nowhere/fugue-helper"));
        folders.settings.insert("models", path(QStringLiteral("gx10/home/ComfyUI/models")));
        done = false;
        checkSshHost(folders, [&](const SshCheck &check) { got = check; done = true; });
        QVERIFY(fugue::test::waitUntil([&] { return done; }, 30000));
        QVERIFY(got.helperMissing);
        QVERIFY(!got.noModelFolders);
    }

    void noModelFoldersIsSaidByTheScript() {
        addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.remove("models");
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY(!described.ok());
        QVERIFY2(described.error().message.contains(QStringLiteral("none of the usual model folders")), qPrintable(why(described)));
        // With one of the usual folders on the host it starts.
        QDir().mkpath(path(QStringLiteral("gx10/home/ComfyUI/models")));
        const Result<Description> second = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(second.ok(), qPrintable(why(second)));
        QVERIFY(readLogs(m_root, QStringLiteral("helper")).contains(QStringLiteral("--models %1").arg(path(QStringLiteral("gx10/home/ComfyUI/models")))));
    }

    // A fresh host (no usual model folder) with a fetch cache is not broken: the helper starts on an empty ~/fugue-models, which the script makes.
    void aFreshHostWithACacheStartsOnAnEmptyModelsFolder() {
        addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.remove("models");
        instance.settings.insert("cache", path(QStringLiteral("cache")));
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        QVERIFY(QFileInfo(path(QStringLiteral("gx10/home/fugue-models"))).isDir());
        QVERIFY(readLogs(m_root, QStringLiteral("helper")).contains(QStringLiteral("--models %1").arg(path(QStringLiteral("gx10/home/fugue-models")))));
    }

    // A helper installed before --upload-dir existed refuses it as an unknown option: the script asks the usage and gives only what is listed, so
    // that helper works as it is. It keeps its default uploads folder, which this session neither makes nor removes.
    void anOlderHelperThatRefusesUploadDirIsStartedWithoutIt() {
        writeText(path(QStringLiteral("helper-old")), QStringLiteral("1"));
        addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("cache", path(QStringLiteral("cache")));
        const auto provider = providerFor(instance);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--serve-http --listen 127.0.0.1")), qPrintable(log));
        QVERIFY2(!log.contains(QStringLiteral("--upload-dir")), qPrintable(log));
        QVERIFY(log.contains(QStringLiteral("--cache %1").arg(path(QStringLiteral("cache"))))); // the options it lists are still given
        QVERIFY(!QFileInfo::exists(path(QStringLiteral("gx10/home/.cache/fugue/ssh-uploads")))); // no per-session folder, so nothing of the default one is removed
        QCOMPARE(starts(QStringLiteral("gx10")), 1);
    }

    // A helper that lists --socket, --exit-on-stdin-eof and --idle-exit is given them: a Unix socket in a 0700 folder the script makes (reached by a
    // Unix-to-Unix forward beside the TCP one), the session's stdin, and an idle exit a minute after Fugue's own idle stop.
    void aNewHelperGetsTheUnixSocketTheStdinExitAndTheIdleExit() {
        Host &host = addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("idle_timeout_s", QStringLiteral("300"));
        // The session itself, to see which forward carries it: the Unix one (a socket named u), not the TCP one (s).
        const auto session = SshSession::forHost(sshHostOf(instance));
        QObject listener;
        std::optional<SshTunnel> tunnel;
        session->acquire(&listener, [&](const SshTunnel &t, const Error &error) { QVERIFY2(error.code.isEmpty(), qPrintable(error.message)); tunnel = t; });
        FUGUE_WAIT_VERIFY(tunnel.has_value(), 5000);
        QVERIFY2(tunnel->socket.endsWith(QStringLiteral("/u")), qPrintable(tunnel->socket));
        QVERIFY(session->notice().isEmpty());
        const auto provider = providerFor(instance); // the same session (the same settings)
        const Result<Description> described = await<Description>([&](Reply<Description> r) { provider->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        QCOMPARE(starts(QStringLiteral("gx10")), 1);
        const QStringList arguments = argumentsOf(QStringLiteral("gx10"));
        QStringList forwards;
        for (qsizetype i = 0; i + 1 < arguments.size(); ++i)
            if (arguments.at(i) == QLatin1String("-L"))
                forwards << arguments.at(i + 1);
        QCOMPARE(forwards.size(), 2); // the TCP one stays (it is the forward before the helper is known), then the Unix one
        QVERIFY(arguments.contains(QStringLiteral("ExitOnForwardFailure=yes")) && arguments.contains(QStringLiteral("BatchMode=yes")));
        const QRegularExpression unixForward(QStringLiteral("^(%1/run/fugue/ssh-[0-9a-f]{16})/u:(%2/rtmp/fugue-ssh-[0-9a-f]{32})/sock$")
                                                 .arg(QRegularExpression::escape(m_root), QRegularExpression::escape(m_root)));
        const QRegularExpressionMatch match = unixForward.match(forwards.at(1));
        QVERIFY2(match.hasMatch(), qPrintable(forwards.join(QLatin1Char(' '))));
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--serve-http --socket %1/sock --key-file ").arg(match.captured(2))), qPrintable(log));
        QVERIFY2(!log.contains(QStringLiteral("--listen")) && !log.contains(QStringLiteral("--port")), qPrintable(log));
        QVERIFY2(log.contains(QStringLiteral(" --idle-exit 360 --exit-on-stdin-eof")), qPrintable(log)); // 300 s + a minute
        QVERIFY(log.contains(QStringLiteral("socket-folder-mode: 700")));
        QVERIFY(QFileInfo::exists(match.captured(2)));
        // The tunnel is the Unix forward's local socket, and it reaches the test server.
        QVERIFY(host.server.requests().size() >= 2); // the probe of the forward, and the describe
        SshSession::stopAll();
        FUGUE_WAIT_VERIFY(QFile::exists(path(QStringLiteral("helper-stdin-closed"))), 5000); // the helper had the stdin and saw it close
        FUGUE_WAIT_VERIFY(!QFileInfo::exists(match.captured(2)), 5000); // and the folder of its socket is gone
    }

    // The same host with an idle time of 0 (never) is given no --idle-exit, and the session still works.
    void noIdleExitIsGivenWhenTheSessionNeverIdles() {
        addHost(QStringLiteral("gx10"));
        ProviderInstance instance = instanceFor(QStringLiteral("gx10"));
        instance.settings.insert("idle_timeout_s", QStringLiteral("0"));
        const auto provider = providerFor(instance);
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(!log.contains(QStringLiteral("--idle-exit")) && log.contains(QStringLiteral("--exit-on-stdin-eof")), qPrintable(log));
    }

    // A helper of the release before those options lists none of them: it gets TCP on loopback and no stdin, and the fd-3 watcher ends it.
    void aHelperThatListsNoneOfTheSessionOptionsKeepsTheOldPath() {
        writeText(path(QStringLiteral("helper-prev")), QStringLiteral("1"));
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--serve-http --listen 127.0.0.1 --port ")), qPrintable(log));
        QVERIFY2(!log.contains(QStringLiteral("--socket")) && !log.contains(QStringLiteral("--idle-exit")) && !log.contains(QStringLiteral("--exit-on-stdin-eof")), qPrintable(log));
        QVERIFY(!QDir(path(QStringLiteral("rtmp"))).entryList(QStringList{QStringLiteral("fugue-ssh-*")}, QDir::Dirs).size()); // no Unix folder was made
        SshSession::stopAll();
        FUGUE_WAIT_COMPARE(helperPids(), 0, 5000); // the watcher read fd 3, saw it close and ended the helper
    }

    // A folder name that is taken on the host (the name is Fugue's, so only a squatter has it) is never used: the helper serves on TCP instead.
    void aTakenSocketFolderFallsBackToTcp() {
        addHost(QStringLiteral("gx10"));
        const auto session = SshSession::forHost(sshHostOf(instanceFor(QStringLiteral("gx10"))));
        QObject listener;
        std::optional<SshTunnel> tunnel;
        // Every folder name is taken: the remote base is a file, so mkdir of anything in it fails.
        QDir().rmdir(path(QStringLiteral("rtmp")));
        writeText(path(QStringLiteral("rtmp")), QStringLiteral("not a folder"));
        session->acquire(&listener, [&](const SshTunnel &t, const Error &error) { QVERIFY2(error.code.isEmpty(), qPrintable(error.message)); tunnel = t; });
        FUGUE_WAIT_VERIFY(tunnel.has_value(), 5000);
        QVERIFY(tunnel->socket.endsWith(QStringLiteral("/s")));
        QVERIFY2(readLogs(m_root, QStringLiteral("helper")).contains(QStringLiteral("--listen 127.0.0.1 --port ")), qPrintable(readLogs(m_root, QStringLiteral("helper"))));
    }

    // sshd with AllowStreamLocalForwarding no (or Dropbear): the helper serves on its socket but the forward to it leads nowhere. Fugue sees it
    // before it says the session is up, starts again on TCP, says so once, and does not try the Unix socket on that host again.
    void aHostThatRefusesTheUnixForwardIsUsedOverTcp() {
        Host &host = addHost(QStringLiteral("gx10"));
        writeText(path(QStringLiteral("gx10/nounix")), QStringLiteral("1"));
        const auto session = SshSession::forHost(sshHostOf(instanceFor(QStringLiteral("gx10"))));
        QObject listener;
        std::optional<SshTunnel> tunnel;
        session->acquire(&listener, [&](const SshTunnel &t, const Error &error) { QVERIFY2(error.code.isEmpty(), qPrintable(error.message)); tunnel = t; });
        FUGUE_WAIT_VERIFY(tunnel.has_value(), 15000);
        QVERIFY2(tunnel->socket.endsWith(QStringLiteral("/s")), qPrintable(tunnel->socket));
        QCOMPARE(starts(QStringLiteral("gx10")), 2); // the Unix start, then TCP
        QVERIFY2(session->notice().contains(QStringLiteral("AllowStreamLocalForwarding")), qPrintable(session->notice()));
        const QString log = readLogs(m_root, QStringLiteral("helper"));
        QVERIFY2(log.contains(QStringLiteral("--socket ")) && log.contains(QStringLiteral("--listen 127.0.0.1 --port ")), qPrintable(log));
        QCOMPARE(host.rejected, 0);
        // The same host later (another session: its idle time differs): straight to TCP.
        ProviderInstance other = instanceFor(QStringLiteral("gx10"));
        other.settings.insert("idle_timeout_s", QStringLiteral("500"));
        const auto second = SshSession::forHost(sshHostOf(other));
        std::optional<SshTunnel> again;
        second->acquire(&listener, [&](const SshTunnel &t, const Error &) { again = t; });
        FUGUE_WAIT_VERIFY(again.has_value(), 15000);
        QVERIFY(again->socket.endsWith(QStringLiteral("/s")));
        QCOMPARE(starts(QStringLiteral("gx10")), 3);
    }

    void aBusyPortIsRetriedOnAnotherAndGivenUpAfterThree() {
        writeText(path(QStringLiteral("helper-prev")), QStringLiteral("1"));
        writeText(path(QStringLiteral("helper-mode")), QStringLiteral("busy-once"));
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY2(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok(), "the second port serves");
        QCOMPARE(starts(QStringLiteral("gx10")), 2);

        writeText(path(QStringLiteral("helper-mode")), QStringLiteral("busy"));
        addHost(QStringLiteral("gx11"));
        const auto busy = providerFor(instanceFor(QStringLiteral("gx11")));
        const Result<Description> failed = await<Description>([&](Reply<Description> r) { busy->describe(r); });
        QVERIFY(!failed.ok());
        QCOMPARE(starts(QStringLiteral("gx11")), 3);
        QVERIFY2(failed.error().message.contains(QStringLiteral("could not listen")), qPrintable(why(failed)));
    }

    void theModelListStartsASessionAndAHostWithoutItsRouteIsNotASshError() {
        Host &host = addHost(QStringLiteral("gx10"));
        host.server.on("POST", "/fugue/v1/models", [this](const HttpRequest &request) {
            return request.headers.value("authorization") == "Bearer " + keyOf(QStringLiteral("gx10")).toLatin1() ? HttpResponse{200, json({{"models", QJsonArray()}})}
                                                                                                              : HttpResponse{401, json({})};
        });
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        const Result<QJsonObject> models = await<QJsonObject>([&](Reply<QJsonObject> r) { static_cast<RemoteHelperProvider *>(provider.get())->listModels(false, {}, r); });
        QVERIFY2(models.ok(), qPrintable(why(models)));
        QCOMPARE(starts(QStringLiteral("gx10")), 1);
    }

    void aBlobStreamsDownThroughTheTunnel() {
        addHost(QStringLiteral("gx10"));
        const auto provider = providerFor(instanceFor(QStringLiteral("gx10")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        const QString target = path(QStringLiteral("out/blob.bin"));
        QDir().mkpath(path(QStringLiteral("out")));
        const Result<QString> got = await<QString>([&](Reply<QString> r) { provider->downloadBlob(QString(64, QLatin1Char('a')), qint64(3) << 20, target, r); });
        QVERIFY2(got.ok(), qPrintable(why(got)));
        QCOMPARE(QFileInfo(target).size(), qint64(3) << 20);
    }

    // --- consent, types and placement ---

    void anSshHostIsJudgedByTheHostNameSshResolves_data() {
        QTest::addColumn<QString>("hostname");
        QTest::addColumn<int>("placement");
        QTest::newRow("a private address") << QStringLiteral("192.168.1.20") << int(Placement::OwnHost);
        QTest::newRow("a tailnet address") << QStringLiteral("100.84.169.13") << int(Placement::OwnHost);
        QTest::newRow("a tailnet name") << QStringLiteral("spark.tail1234.ts.net") << int(Placement::OwnHost);
        QTest::newRow("a .local name") << QStringLiteral("gx10.local") << int(Placement::OwnHost);
        QTest::newRow("a public address") << QStringLiteral("203.0.113.9") << int(Placement::OffMachine);
        QTest::newRow("a rented box by name") << QStringLiteral("ssh5.vast.ai") << int(Placement::OffMachine);
        QTest::newRow("this machine") << QStringLiteral("127.0.0.1") << int(Placement::ThisMachine);
    }

    void anSshHostIsJudgedByTheHostNameSshResolves() {
        QFETCH(QString, hostname);
        QFETCH(int, placement);
        const QString dest = QStringLiteral("alias") + QString::number(QRandomGenerator::global()->generate(), 16); // the alias says nothing
        writeText(path(dest + QStringLiteral("/hostname")), hostname);
        const ProviderInstance instance = instanceFor(dest);
        QCOMPARE(int(placementOf(instance)), placement);
        QVERIFY2(consentFingerprint(instance).contains(hostname.toLower()), qPrintable(consentFingerprint(instance)));
        QVERIFY(consentFingerprint(instance).startsWith(QStringLiteral("ssh|ssh://")));
        QVERIFY2(hostOf(instance).contains(hostname) && hostOf(instance).startsWith(dest), qPrintable(hostOf(instance))); // the question names the machine
    }

    // The HostName behind a jump is on the jump's network: a private or loopback one is not the person's own, so a bastion in the cloud in front of
    // 10.0.0.4, or a rented box in front of `localhost`, asks. The jump is the setting, or ProxyJump or ProxyCommand in ssh's configuration.
    void aJumpMakesAPrivateOrLoopbackHostOffMachine() {
        const QString suffix = QString::number(QRandomGenerator::global()->generate(), 16);
        const QString a = QStringLiteral("behind") + suffix, b = QStringLiteral("cmd") + suffix, c = QStringLiteral("none") + suffix, d = QStringLiteral("set") + suffix;
        writeText(path(a + QStringLiteral("/hostname")), QStringLiteral("10.0.0.4"));
        writeText(path(a + QStringLiteral("/proxyjump")), QStringLiteral("root@ssh5.vast.ai"));
        writeText(path(b + QStringLiteral("/hostname")), QStringLiteral("127.0.0.1"));
        writeText(path(b + QStringLiteral("/proxycommand")), QStringLiteral("nc -X 5 proxy %h %p"));
        writeText(path(c + QStringLiteral("/hostname")), QStringLiteral("10.0.0.4"));
        writeText(path(c + QStringLiteral("/proxycommand")), QStringLiteral("none")); // none is no proxy
        writeText(path(d + QStringLiteral("/hostname")), QStringLiteral("localhost"));
        QCOMPARE(int(placementOf(instanceFor(a))), int(Placement::OffMachine));
        QCOMPARE(int(placementOf(instanceFor(b))), int(Placement::OffMachine));
        QCOMPARE(int(placementOf(instanceFor(c))), int(Placement::OwnHost));
        QCOMPARE(int(placementOf(instanceFor(d))), int(Placement::ThisMachine));
        ProviderInstance jumped = instanceFor(d);
        jumped.settings.insert("jump", QStringLiteral("root@ssh5.vast.ai"));
        QCOMPARE(int(placementOf(jumped)), int(Placement::OffMachine));
    }

    // The window never waits on `ssh -G`: it gets nothing at first, asks on a pool thread, and is told when the answer is in.
    void theWindowResolvesOffItsThread() {
        const QString dest = QStringLiteral("bg") + QString::number(QRandomGenerator::global()->generate(), 16);
        writeText(path(dest + QStringLiteral("/hostname")), QStringLiteral("192.168.5.5"));
        sshResolveInBackground(true);
        const auto back = qScopeGuard([] { sshResolveInBackground(false); });
        QSignalSpy arrived(sshResolvedNotifier(), SIGNAL(changed()));
        QVERIFY(sshResolveCached(dest).host.isEmpty()); // asked, not waited for
        FUGUE_WAIT_VERIFY(arrived.size() >= 1, 5000);
        QCOMPARE(sshResolveCached(dest).host, QStringLiteral("192.168.5.5"));
        QCOMPARE(arrived.size(), 1); // and not asked again
    }

    void everyHopOfAJumpIsCheckedAsADestinationIs() {
        QVERIFY(validSshJump(QStringLiteral("me@bastion,second:2222")));
        QVERIFY(!validSshJump(QStringLiteral("a,-Efoo")));
        QVERIFY(!validSshJump(QStringLiteral("a,,b")));
        QVERIFY(!validSshJump(QStringLiteral("-oProxyCommand=x")));
        QVERIFY(!validSshJump(QString()));
    }

    // `-` is no start of the host after a `user@` either: ssh would read it as an option.
    void aHostAfterAUserAtDoesNotStartWithADash() {
        QVERIFY(validSshDestination(QStringLiteral("me@gx10-f5f4")));
        QVERIFY(!validSshDestination(QStringLiteral("-oProxyCommand=x")));
        QVERIFY(!validSshDestination(QStringLiteral("me@-Efoo")));
        QVERIFY(!validSshJump(QStringLiteral("a,me@-Efoo")));
    }

    // Consent judged one host; ssh connects to that one (not whatever the configuration says when ssh reads it).
    void sshIsToldTheHostNameConsentJudged() {
        addHost(QStringLiteral("alias1"));
        writeText(path(QStringLiteral("alias1/hostname")), QStringLiteral("192.168.7.7"));
        const auto provider = providerFor(instanceFor(QStringLiteral("alias1")));
        QVERIFY(await<Description>([&](Reply<Description> r) { provider->describe(r); }).ok());
        QVERIFY(argumentsOf(QStringLiteral("alias1")).contains(QStringLiteral("HostName=192.168.7.7")));
    }

    void aHostSshCannotResolveCountsAsOffMachine() {
        const QString dest = QStringLiteral("nog") + QString::number(QRandomGenerator::global()->generate(), 16);
        writeText(path(dest + QStringLiteral("/nog")), QStringLiteral("1"));
        QCOMPARE(int(placementOf(instanceFor(dest))), int(Placement::OffMachine));
        ProviderInstance empty = instanceFor(dest);
        empty.address.clear();
        QCOMPARE(int(placementOf(empty)), int(Placement::ThisMachine)); // not set up yet: nothing goes anywhere
    }

    void everyInstanceIsAPairedHelperEvenAtLocalhost() {
        QVERIFY(isPairedHelper(instanceFor(QStringLiteral("localhost"))));
        QVERIFY(isPairedHelper(instanceFor(QStringLiteral("gx10"))));
        ProviderInstance none = instanceFor(QStringLiteral("gx10"));
        none.address.clear();
        QVERIFY(!isPairedHelper(none));
        QCOMPARE(targetKind(instanceFor(QStringLiteral("gx10"))), QStringLiteral("host"));
        QCOMPARE(pairedHelperName({instanceFor(QStringLiteral("gx10"), QStringLiteral("one")), instanceFor(QStringLiteral("gx11"), QStringLiteral("two"))}), QStringLiteral("one"));
    }

    void sshHostsShowInRunOnAndPlacement() {
        addHost(QStringLiteral("alpha"));
        addHost(QStringLiteral("beta"));
        const QList<ProviderInstance> instances{instanceFor(QStringLiteral("alpha"), QStringLiteral("alpha (ssh)")), instanceFor(QStringLiteral("beta"), QStringLiteral("beta (ssh)"))};
        QList<Candidate> answered;
        bool done = false;
        describeCandidates(instances, [&](const QList<Candidate> &candidates) { answered = candidates; done = true; });
        FUGUE_WAIT_VERIFY(done, 5000);
        QCOMPARE(answered.size(), 2);
        for (const Candidate &candidate : std::as_const(answered)) {
            QVERIFY2(candidate.description.ok(), qPrintable(why(candidate.description)));
            QCOMPARE(targetState(candidate), QStringLiteral("ready"));
        }
        QStringList names;
        for (const RunTarget &target : workflowTargets(answered))
            if (target.kind == QLatin1String("host"))
                names << target.name;
        QCOMPARE(names, (QStringList{QStringLiteral("alpha (ssh)"), QStringLiteral("beta (ssh)")}));
        QStringList forNode;
        for (const RunTarget &target : nodeTargets(answered, QStringLiteral("latent.sample")))
            forNode << target.name;
        QVERIFY(forNode.contains(QStringLiteral("alpha (ssh)")) && forNode.contains(QStringLiteral("beta (ssh)")));
        // A node whose model files are elsewhere is placed on one of them, never on this machine.
        Requirement requirement;
        requirement.capability = QStringLiteral("latent.sample");
        requirement.modelsElsewhere = true;
        const Result<Selection> chosen = selectProvider(answered, requirement);
        QVERIFY2(chosen.ok(), qPrintable(why(chosen)));
        QVERIFY2(chosen->instance.endsWith(QStringLiteral("(ssh)")), qPrintable(chosen->instance));
        // An instance that was never asked still offers the stage capabilities of a helper.
        Candidate silent;
        silent.instance = instances.first();
        silent.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
        QVERIFY(canRunCapability(silent, QStringLiteral("latent.sample")));
    }

    // --- `fugue pair --ssh` ---

    void aFreshPairSshInstallsTheHelperWritesTheSshEntryAndChecksWithARealSession() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"));
        emptyProviders();
        const QString sha = makeRelease(QStringLiteral("one"));
        QVERIFY(!sha.isEmpty());
        const PairRun run = pairSsh(pairOptions(QStringLiteral("spark"), sha));
        QVERIFY2(run.outcome.ok, qPrintable(run.outcome.errors.value(0).message));
        QCOMPARE(run.plan.mode, QStringLiteral("install"));
        // No unit, key, listen address or tailnet: only the program (and its folders), then the entry.
        for (const PairStep &step : run.plan.steps) {
            QVERIFY2(!step.command.contains(QStringLiteral("systemctl")), qPrintable(step.title));
            QVERIFY2(!step.command.contains(QStringLiteral("helper.key")), qPrintable(step.title));
        }
        QVERIFY(run.plan.unitText.isEmpty());
        QVERIFY(QFileInfo(installedHelper(QStringLiteral("spark"))).isExecutable());
        QVERIFY(!QFileInfo::exists(path(QStringLiteral("spark/home/.config/systemd"))));
        QVERIFY(!QFileInfo::exists(path(QStringLiteral("spark/home/.config/fugue/helper.key"))));
        // The check was a real session that started the installed helper over ssh and described it.
        QVERIFY(run.verified);
        QVERIFY2(run.check.ok, qPrintable(run.check.text));
        QVERIFY2(run.check.text.contains(QStringLiteral("NVIDIA GB10")), qPrintable(run.check.text));
        QVERIFY(run.check.text.contains(QStringLiteral("helper 0.1.0")));
        QVERIFY(run.check.text.contains(QStringLiteral("matches this Fugue")));
        QVERIFY(run.check.warning.isEmpty());
        QVERIFY(readLogs(m_root, QStringLiteral("helper")).contains(QStringLiteral("--serve-http --socket ")));
        const ProviderInstance written = entry(QStringLiteral("spark"));
        QCOMPARE(written.type, QStringLiteral("ssh"));
        QCOMPARE(written.address, QStringLiteral("ssh://spark"));
        QVERIFY(written.key.isEmpty());
        QCOMPARE(written.settings.value("helper").toString(), installedHelper(QStringLiteral("spark")));
        QVERIFY(!written.settings.contains("jump") && !written.settings.contains("models"));
        QCOMPARE(entries().size(), 2);
    }

    void aRerunUpgradesTheHelperAndKeepsTheEntrysSettingsAndTheJumpIsUsed() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"));
        emptyProviders();
        QDir().mkpath(path(QStringLiteral("spark/home/weights")));
        PairOptions first = pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one")));
        first.name = QStringLiteral("DGX");
        first.jump = QStringLiteral("me@bastion");
        first.models = {path(QStringLiteral("spark/home/weights"))};
        first.cache = path(QStringLiteral("spark/home/cache"));
        const PairRun one = pairSsh(first);
        QVERIFY2(one.outcome.ok, qPrintable(one.outcome.errors.value(0).message));
        // The jump host reached ssh for the install itself, before `--`.
        const QString log = readLogs(m_root, QStringLiteral("ssh"));
        QVERIFY2(log.contains(QStringLiteral("arg:-J\narg:me@bastion\narg:--\narg:spark")), qPrintable(log));
        ProviderInstance written = entry(QStringLiteral("DGX"));
        QCOMPARE(written.settings.value("jump").toString(), QStringLiteral("me@bastion"));
        QCOMPARE(written.settings.value("models").toString(), path(QStringLiteral("spark/home/weights")));
        QCOMPARE(written.settings.value("cache").toString(), path(QStringLiteral("spark/home/cache")));
        QVERIFY(hasMarker(installedHelper(QStringLiteral("spark")), QStringLiteral("# one")));

        // The rerun: no options, a newer program. The entry keeps its jump, folders and cache, and the session still goes through the jump.
        SshSession::stopAll();
        PairOptions again = pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("two")));
        again.name = QStringLiteral("DGX");
        again.jump = QStringLiteral("me@bastion"); // what the command line reads from the entry
        const PairRun two = pairSsh(again);
        QVERIFY2(two.outcome.ok, qPrintable(two.outcome.errors.value(0).message));
        QCOMPARE(two.plan.mode, QStringLiteral("upgrade"));
        QVERIFY(hasMarker(installedHelper(QStringLiteral("spark")), QStringLiteral("# two")));
        QVERIFY(hasMarker(installedHelper(QStringLiteral("spark")) + QStringLiteral(".prev"), QStringLiteral("# one"))); // kept for the rollback
        written = entry(QStringLiteral("DGX"));
        QCOMPARE(written.settings.value("jump").toString(), QStringLiteral("me@bastion"));
        QCOMPARE(written.settings.value("models").toString(), path(QStringLiteral("spark/home/weights")));
        QCOMPARE(written.settings.value("cache").toString(), path(QStringLiteral("spark/home/cache")));
        QVERIFY(two.check.ok);
        int hosts = 0;
        for (const ProviderInstance &each : entries())
            hosts += each.type == QLatin1String("ssh");
        QCOMPARE(hosts, 1);
        // The session of the check ran through the jump too.
        QVERIFY(argumentsOf(QStringLiteral("spark"), 1).contains(QStringLiteral("me@bastion")));
    }

    void aNameAnotherTypeHoldsIsRefusedAndTheEntryIsLeftAlone() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"));
        emptyProviders({QJsonObject{{"name", "spark"}, {"type", "http"}, {"address", "http://elsewhere:1"}}});
        const PairRun run = pairSsh(pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one"))));
        QVERIFY(!run.outcome.ok);
        QVERIFY2(run.outcome.errors.value(0).message.contains(QStringLiteral("exists and is a http, not a ssh")), qPrintable(run.outcome.errors.value(0).message));
        QVERIFY(!run.verified); // refused before the helper was asked anything
        QCOMPARE(entry(QStringLiteral("spark")).type, QStringLiteral("http"));
        QCOMPARE(entry(QStringLiteral("spark")).address, QStringLiteral("http://elsewhere:1"));
    }

    void removeTakesTheEntryAndTheHelperOnlyWithUninstall() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"));
        emptyProviders();
        QVERIFY(pairSsh(pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one")))).outcome.ok);
        SshSession::stopAll();
        QVERIFY(!entry(QStringLiteral("spark")).name.isEmpty());

        // Without --uninstall the host is not even read: only the entry goes.
        PairOptions remove;
        remove.ssh = true;
        remove.remove = true;
        remove.host = QStringLiteral("spark");
        const PairPlan plan = planPairing(remove, RemoteState());
        QVERIFY(plan.ok());
        QCOMPARE(plan.steps.size(), 1);
        QVERIFY(plan.steps.first().kind == PairStep::Kind::RemoveProvider);
        SshShell shell(QStringLiteral("spark"));
        const qsizetype sshStarts = readLogs(m_root, QStringLiteral("ssh")).count(QStringLiteral("\nend\n"));
        const PairOutcome kept = runPairing(plan, shell, path(QStringLiteral("providers.json")));
        QVERIFY2(kept.ok, qPrintable(kept.errors.value(0).message));
        QVERIFY(kept.removed);
        QCOMPARE(readLogs(m_root, QStringLiteral("ssh")).count(QStringLiteral("\nend\n")), sshStarts); // no ssh for it
        QVERIFY(entry(QStringLiteral("spark")).name.isEmpty());
        QVERIFY(QFileInfo(installedHelper(QStringLiteral("spark"))).isExecutable()); // the helper stays

        // With --uninstall the program, its libraries and the build folder go as well.
        remove.uninstall = true;
        SshShell reading(QStringLiteral("spark"));
        const Result<RemoteState> state = detectRemote(reading, {});
        QVERIFY(state);
        const PairPlan uninstall = planPairing(remove, *state);
        QVERIFY2(uninstall.ok(), qPrintable(uninstall.problems.value(0).message));
        QVERIFY2(runPairing(uninstall, reading, path(QStringLiteral("providers.json"))).ok, "uninstall");
        QVERIFY(!QFileInfo::exists(installedHelper(QStringLiteral("spark"))));
        QVERIFY(!QFileInfo::exists(installedHelper(QStringLiteral("spark")) + QStringLiteral(".prev")));
    }

    void aHostServiceOfTheSameHelperIsWarnedOnceInThePlanAndInTheCheck() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"), true);
        emptyProviders();
        const PairRun run = pairSsh(pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one"))));
        QVERIFY2(run.outcome.ok, qPrintable(run.outcome.errors.value(0).message)); // a warning, not a refusal
        const QString message = QStringLiteral("spark also runs Fugue's helper service; two helpers share its GPU memory");
        int inPlan = 0;
        for (const Error &each : run.plan.problems)
            inPlan += each.message == message && each.severity == Error::Severity::Warning;
        QCOMPARE(inPlan, 1);
        QVERIFY2(run.check.ok, qPrintable(run.check.text));
        QCOMPARE(run.check.warning, message); // the session said so too, for the Test button
        // And on a host without the service there is none.
        SshSession::stopAll();
        prepareHost(QStringLiteral("spark"), false);
        const PairRun quiet = pairSsh(pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one"))));
        QVERIFY(quiet.outcome.ok);
        QVERIFY(quiet.check.warning.isEmpty());
        QVERIFY(quiet.plan.problems.isEmpty());
    }

    void anInstallThatFailsLeavesNoEntryAndNothingOnTheHost() {
        addHost(QStringLiteral("spark"));
        prepareHost(QStringLiteral("spark"));
        emptyProviders();
        // A wrong checksum: nothing is installed.
        makeRelease(QStringLiteral("one"));
        const PairRun bad = pairSsh(pairOptions(QStringLiteral("spark"), QString(64, QLatin1Char('0'))));
        QVERIFY(!bad.outcome.ok);
        QVERIFY(!QFileInfo::exists(installedHelper(QStringLiteral("spark"))));
        QVERIFY(entry(QStringLiteral("spark")).name.isEmpty());
        // A helper that installs but cannot serve (its port stays busy): the check fails, the first install is taken away again, no entry.
        writeText(path(QStringLiteral("helper-mode")), QStringLiteral("busy"));
        const PairRun busy = pairSsh(pairOptions(QStringLiteral("spark"), makeRelease(QStringLiteral("one"))));
        QVERIFY(busy.verified);
        QVERIFY(!busy.outcome.ok);
        QVERIFY2(!QFileInfo::exists(installedHelper(QStringLiteral("spark"))), "a failed first install left the program there");
        QVERIFY(entry(QStringLiteral("spark")).name.isEmpty());
    }
};

FUGUE_TEST_MAIN(TestSshSession, QCoreApplication)
#include "test_ssh_session.moc"
