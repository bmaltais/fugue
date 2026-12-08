#include "engine/runpod.h"
#include "engine/addon_install.h"

#include <QCoreApplication>
#include <QPointer>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QCryptographicHash>
#include <QIODevice>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSemaphore>
#include <QSet>
#include <QStandardPaths>
#include <QThread>
#include <QUrlQuery>

#include <algorithm>
#include <cerrno>
#include <csignal>

#include "engine/helper_provider.h"
#include "engine/helper_update.h"
#include "engine/json.h"
#include "engine/pack_secrets.h"
#include "engine/paths.h"
#include "engine/remote_helper_provider.h"
#include "engine/remote_request.h"

namespace fugue {

namespace {

constexpr int kRequestTimeoutMs = 30000;
constexpr int kRunPodMaxPages = 20; // pages of GET /pods followed before giving up
const QString kApiDefault = QStringLiteral("https://api.runpod.io/v2");
const QString kSecretGroup = QStringLiteral("runpod");

QString trimmedSlash(QString text) {
    while (text.endsWith(QLatin1Char('/')))
        text.chop(1);
    return text;
}

// An address from the environment, for a test: only at a loopback host, so a stray variable never sends a key anywhere.
QString loopbackEnv(const char *name) {
    const QString value = trimmedSlash(qEnvironmentVariable(name));
    const QString host = QUrl(value).host();
    return !value.isEmpty() && (host == QLatin1String("127.0.0.1") || host == QLatin1String("::1") || host == QLatin1String("localhost")) ? value : QString();
}

double numberOf(const QJsonValue &value, double fallback) {
    if (value.isDouble())
        return value.toDouble();
    bool ok = false;
    const double parsed = value.toString().trimmed().toDouble(&ok);
    return ok ? parsed : fallback;
}

QStringList listOf(const QJsonValue &value) {
    QStringList list;
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray())
            list << item.toString().trimmed();
    } else {
        for (const QString &part : value.toString().split(QLatin1Char(','), Qt::SkipEmptyParts))
            list << part.trimmed();
    }
    list.removeAll(QString());
    return list;
}

QString secretName(const QString &podId) {
    QString name = QStringLiteral("pod_");
    for (const QChar c : podId.toLower())
        name += (c.isLetterOrNumber() && c.unicode() < 128) ? c : QLatin1Char('_');
    return name;
}

QJsonObject readAll(const QString &path) {
    const Result<QJsonObject> read = readJsonObject(path);
    return read ? read.value() : QJsonObject();
}

// Why runpod.json cannot be trusted: it is there and does not read (`read`: as it was read). The first time, it is copied aside (never overwritten).
QString fileProblem(const QString &path, const Result<QJsonObject> &read) {
    if (read || !QFileInfo::exists(path))
        return {};
    const QString backup = path + QStringLiteral(".corrupt");
    if (!QFileInfo::exists(backup))
        QFile::copy(path, backup);
    return QStringLiteral("%1 does not read (%2); a copy is in %3. Fix or remove it.").arg(path, read.errors().first().message, backup);
}

QString fileProblem(const QString &path) { return QFileInfo::exists(path) ? fileProblem(path, readJsonObject(path)) : QString(); }

bool processAlive(qint64 pid) { return pid > 0 && (::kill(pid_t(pid), 0) == 0 || errno == EPERM); }

bool validPodId(const QString &id) {
    static const QRegularExpression pattern(QStringLiteral("^[a-z0-9]{6,32}$"));
    return pattern.match(id).hasMatch();
}

QString textOf(const QDateTime &time) { return time.isValid() ? isoTime(time) : QString(); }
QDateTime timeOf(const QString &text) { return QDateTime::fromString(text, Qt::ISODateWithMs).toUTC(); }

// What RunPod says about a failure: application/problem+json has `detail`, else `title`, else the start of the body.
QString detailOf(const RunPodReply &reply) {
    const QJsonObject object = QJsonDocument::fromJson(reply.body).object();
    for (const char *name : {"detail", "title", "message", "error"})
        if (object.value(QLatin1String(name)).isString() && !object.value(QLatin1String(name)).toString().isEmpty())
            return object.value(QLatin1String(name)).toString();
    return reply.status == 0 ? reply.error : QString::fromUtf8(reply.body.left(200)).simplified();
}

QString hexKey() {
    QByteArray bytes(24, 0);
    for (char &c : bytes)
        c = char(QRandomGenerator::system()->bounded(256));
    return QString::fromLatin1(bytes.toHex());
}

// A request body Qt can read once and cannot rewind: with it (and no buffering) Qt cannot send a create a second time when the
// connection breaks, which would make a second pod (a create is not idempotent).
class OneShotBody : public QIODevice {
public:
    explicit OneShotBody(QByteArray bytes, QObject *parent) : QIODevice(parent), m_bytes(std::move(bytes)) { open(QIODevice::ReadOnly); }
    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return m_bytes.size() - m_at + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 max) override {
        const qint64 n = std::min<qint64>(max, m_bytes.size() - m_at);
        if (n <= 0)
            return -1;
        memcpy(data, m_bytes.constData() + m_at, size_t(n));
        m_at += n;
        return n;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QByteArray m_bytes;
    qint64 m_at = 0;
};

class QtRunPodHttp : public QObject, public RunPodHttp {
public:
    void send(const QByteArray &method, const QUrl &url, const QByteArray &body, const QByteArray &bearer, Done done) override {
        if (!remote::keyTransportOk(url)) {
            done({0, {}, QStringLiteral("%1 is not https").arg(url.toString())});
            return;
        }
        QNetworkRequest request(url);
        request.setTransferTimeout(method == "POST" ? 120000 : kRequestTimeoutMs); // a create is slow, and a wrong 'no' costs a pod
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        if (!bearer.isEmpty())
            request.setRawHeader("Authorization", "Bearer " + bearer);
        if (!body.isEmpty())
            request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
        QNetworkReply *reply = nullptr;
        if (method == "POST" && !body.isEmpty() && url.path().endsWith(QLatin1String("/pods"))) { // only the create (it is not idempotent)
            request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
            request.setHeader(QNetworkRequest::ContentLengthHeader, body.size());
            auto *device = new OneShotBody(body, this);
            reply = m_network.sendCustomRequest(request, method, device);
            device->setParent(reply);
        } else {
            reply = m_network.sendCustomRequest(request, method, body);
        }
        QObject::connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
            RunPodReply answer;
            answer.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            answer.body = reply->readAll();
            answer.error = reply->errorString();
            reply->deleteLater();
            done(answer);
        });
    }

private:
    QNetworkAccessManager m_network{this};
    bool m_direct = (remote::noProxyForClearText(m_network), true); // a clear-text (loopback) address never goes through a proxy
};


// A word for a POSIX shell.
QString shellQuote(const QString &text) { return QLatin1Char('\'') + QString(text).replace(QLatin1Char('\''), QStringLiteral("'\\''")) + QLatin1Char('\''); }

QString keygenProgram() {
    const QString program = qEnvironmentVariable("FUGUE_SSH_KEYGEN");
    return program.isEmpty() ? QStringLiteral("ssh-keygen") : program;
}

// The pod's own key pair in `folder` (0700; the key 0600): ed25519, no passphrase. Answers the public line. A failure leaves no folder.
Result<QString> makePodKey(const QString &folder) {
    const auto fail = [&folder](const QString &message) {
        QDir(folder).removeRecursively();
        return Result<QString>(makeError(QStringLiteral("permission_denied"), message, QStringLiteral("Nothing was rented.")));
    };
    const QString root = QFileInfo(folder).path();
    const QFileDevice::Permissions ownerOnly = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    if (!QDir().mkpath(root) || !QFile::setPermissions(root, ownerOnly) || !QDir().mkpath(folder) || !QFile::setPermissions(folder, ownerOnly))
        return fail(QStringLiteral("The folder for the pod's ssh key could not be made."));
    const QString key = folder + QStringLiteral("/id_ed25519");
    QProcess keygen;
    keygen.start(keygenProgram(), {QStringLiteral("-q"), QStringLiteral("-t"), QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-C"), QStringLiteral("fugue-pod"),
                                   QStringLiteral("-f"), key});
    if (!keygen.waitForFinished(15000) || keygen.exitStatus() != QProcess::NormalExit || keygen.exitCode() != 0) {
        keygen.kill();
        return fail(QStringLiteral("ssh-keygen could not make the pod's ssh key: %1").arg(QString::fromUtf8(keygen.readAllStandardError()).simplified()));
    }
    QFile::setPermissions(key, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    QFile pub(key + QStringLiteral(".pub"));
    const QString line = pub.open(QIODevice::ReadOnly) ? QString::fromUtf8(pub.readAll()).trimmed() : QString();
    if (!line.startsWith(QLatin1String("ssh-ed25519 ")) || line.contains(QLatin1Char('\n')))
        return fail(QStringLiteral("ssh-keygen made no public key."));
    return Result<QString>(line);
}

// What the helper says through a session on the pod, asked from a worker thread (the session and the provider live on the main one). With `restart`
// the session is restarted first (with `note`, which a job that fails by it says), so the helper that answers is the one just installed; the session
// is shared with the pod's jobs, so it is never restarted for a look alone.
Result<Description> describeOnPod(QObject *context, const QString &name, const SshHost &host, const std::function<bool()> &cancelled, bool restart, const QString &note = {}) {
    auto answer = std::make_shared<std::optional<Result<Description>>>();
    auto done = std::make_shared<QSemaphore>();
    QMetaObject::invokeMethod(context, [name, host, answer, done, restart, note] {
        const std::shared_ptr<SshSession> session = SshSession::forHost(host);
        if (restart)
            session->restart(note);
        RemoteProviderOptions options;
        options.defaultCapabilities = helperCapabilities();
        options.where = QStringLiteral("the pod");
        options.ssh = session;
        ProviderInstance instance;
        instance.name = name;
        instance.type = QStringLiteral("runpod");
        instance.address = QStringLiteral("ssh://") + host.destination;
        const auto provider = std::make_shared<RemoteHelperProvider>(instance, options);
        provider->describe([provider, answer, done](const Result<Description> &described) {
            *answer = described;
            QTimer::singleShot(0, [provider] {}); // the provider goes after its own reply handler has returned
            done->release();
        });
    }, Qt::QueuedConnection);
    while (!done->tryAcquire(1, 100))
        if (cancelled())
            return Result<Description>(makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped before the helper answered.")));
    return **answer;
}

// The one script of the bootstrap (design 2.4), run as `sh -s` through SshShell with the watchdog on its stdin. Everything it writes goes to
// the container disk (<home>/.fugue-pod), never the volume. It prints "fugue-pod: <name>=<value>" lines.
QString bootstrapScript(const RunPodLayout &layout, const QString &home, int idleSeconds, qint64 deadline, int graceSeconds) {
    QStringList folders{layout.lib, layout.models, layout.cache};
    if (!layout.stateHome.isEmpty())
        folders << layout.stateHome;
    QStringList quoted;
    for (const QString &folder : std::as_const(folders))
        quoted << shellQuote(folder);
    return QStringLiteral(R"sh(umask 077
d=%1
mkdir -p "$d" %2 || { echo "fugue-pod: could not make the folders" >&2; exit 11; }
cat >"$d/watch.sh" && chmod 700 "$d/watch.sh" || exit 12
environ=${FUGUE_POD_WATCH_ENVIRON:-/proc/1/environ}
vars=$(tr '\0' '\n' <"$environ" 2>/dev/null)
if printf '%s\n' "$vars" | grep -q '^RUNPOD_API_KEY=.' && printf '%s\n' "$vars" | grep -q '^RUNPOD_POD_ID=.'; then
  if [ -f "$d/watch.pid" ] && kill -0 "$(cat "$d/watch.pid" 2>/dev/null)" 2>/dev/null; then :
  else
    export FUGUE_POD_WATCH_STATUS="$d/watch.status"
    if command -v setsid >/dev/null 2>&1; then
      setsid nohup /bin/sh "$d/watch.sh" --idle-s %3 --deadline %4 --grace-s %6 </dev/null >"$d/watch.log" 2>&1 &
    else
      nohup /bin/sh "$d/watch.sh" --idle-s %3 --deadline %4 --grace-s %6 </dev/null >"$d/watch.log" 2>&1 &
    fi
    echo $! >"$d/watch.pid"
  fi
  echo "fugue-pod: watch=ok"
else
  echo "fugue-pod: watch=nokey"
fi
if [ -x %5 ]; then echo "fugue-pod: helper=present"; else echo "fugue-pod: helper=none"; fi
)sh")
        .arg(shellQuote(home + QStringLiteral("/.fugue-pod")), quoted.join(QLatin1Char(' ')))
        .arg(idleSeconds)
        .arg(deadline)
        .arg(shellQuote(layout.lib + QStringLiteral("/fugue-helper-cuda")))
        .arg(graceSeconds);
}

} // namespace

QString runPodDetail(const RunPodReply &reply) { return detailOf(reply); }

std::unique_ptr<RunPodHttp> makeRunPodHttp() { return std::make_unique<QtRunPodHttp>(); }

QString moneyText(double usd) { return QStringLiteral("$") + QString::number(usd, 'f', usd < 0.1 ? 3 : 2); }

// RunPod's system lines are Docker's pull output ("<layer> Downloading", "2.1.1-cuda1290-ubuntu2404 Pulling from runpod/base",
// "Digest: sha256:...", "Status: Downloaded newer image for ...") and its own "create container <image>" / "start container".
RunPodPullStage runPodPullStage(const RunPodLogLine &line) {
    if (line.source != QLatin1String("system"))
        return RunPodPullStage::None;
    static const QRegularExpression container(QStringLiteral(R"(\b(create|start)\s+container\b)"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression pull(QStringLiteral(R"(\b(Pulling|Downloading|Extracting|Pull complete|Download complete|Verifying Checksum|Waiting|Already exists|Digest:|Status: Downloaded)(?!\w))"),
                                         QRegularExpression::CaseInsensitiveOption);
    if (container.match(line.text).hasMatch())
        return RunPodPullStage::Container;
    return pull.match(line.text).hasMatch() ? RunPodPullStage::Pull : RunPodPullStage::None;
}

// --- settings and secrets ------------------------------------------------------------

QString RunPodSettings::problem() const {
    if (!volumeId.isEmpty() && cloud != QLatin1String("SECURE"))
        return QStringLiteral("A network volume needs the SECURE cloud.");
    if (!volumeId.isEmpty() && dataCenter.isEmpty())
        return QStringLiteral("A network volume needs its data center (the pod must be placed there).");
    return {};
}

RunPodSettings RunPodSettings::fromInstance(const ProviderInstance &instance) {
    RunPodSettings settings;
    const QJsonObject &o = instance.settings;
    settings.image = o.value("image").toString().trimmed();
    // The Fugue helper image is no longer used (a pod starts from the base image and the helper is installed over ssh): a stored one reads as unset.
    if (settings.image.isEmpty() || settings.image.startsWith(QLatin1String("ghcr.io/bmaltais/fugue-helper")))
        settings.image = defaultImage();
    settings.gpus = listOf(o.value("gpus"));
    const QString cloud = o.value("cloud").toString().trimmed().toUpper();
    if (cloud == QLatin1String("COMMUNITY"))
        settings.cloud = cloud;
    settings.volumeId = o.value("volume_id").toString().trimmed();
    settings.dataCenter = o.value("datacenter").toString().trimmed();
    const RunPodSettings defaults;
    settings.containerDiskGb = std::clamp(int(numberOf(o.value("container_disk_gb"), defaults.containerDiskGb)), 5, 500);
    settings.idleMinutes = std::clamp(int(numberOf(o.value("idle_minutes"), defaults.idleMinutes)), 1, 24 * 60);
    settings.budgetUsd = std::max(0.0, numberOf(o.value("budget_usd"), defaults.budgetUsd));
    return settings;
}

QString RunPodSecrets::defaultPath() { return configDir() + QStringLiteral("/runpod-secrets.json"); }

RunPodSecrets::RunPodSecrets(QString path) : m_path(std::move(path)) {}

QString RunPodSecrets::apiKey() const {
    const Result<QMap<QString, StoredSecret>> values = PackSecretStore(m_path).values(kSecretGroup, {QStringLiteral("api_key")});
    return values ? values.value().value(QStringLiteral("api_key")).value : QString();
}

Errors RunPodSecrets::setApiKey(const QString &key) {
    QDir().mkpath(QFileInfo(m_path).path());
    QLockFile lock(m_path + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000))
        return {makeError(QStringLiteral("permission_denied"), QStringLiteral("The RunPod secrets file is locked by another process."), QStringLiteral("Try again in a moment."))};
    PackSecretStore store(m_path);
    return key.trimmed().isEmpty() ? store.clear(kSecretGroup, QStringLiteral("api_key")) : store.set(kSecretGroup, QStringLiteral("api_key"), key.trimmed());
}

QString runPodAccountOf(const ProviderInstance &instance) { return instance.settings.value(QStringLiteral("account")).toString(); }

QString runPodKeyFor(const ProviderInstance &instance, const QString &secretsPath) {
    Q_UNUSED(instance) // one account for now: every entry has its key (S-M reads the entry's account here)
    return RunPodSecrets(secretsPath).apiKey();
}

Errors RunPodSecrets::clearPodKey(const QString &podId) {
    QDir().mkpath(QFileInfo(m_path).path());
    QLockFile lock(m_path + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000))
        return {makeError(QStringLiteral("permission_denied"), QStringLiteral("The RunPod secrets file is locked by another process."), QStringLiteral("Try again in a moment."))};
    return PackSecretStore(m_path).clear(kSecretGroup, secretName(podId));
}

// --- state ---------------------------------------------------------------------------

QString runPodStatePath() { return stateDir() + QStringLiteral("/runpod.json"); }

namespace {
// The pod's two locks on this computer: its add-on install's, and its helper's (runPodInstall's, which the add-on install takes too).
QString addonLock(const QString &podId) { return QStringLiteral("runpod-addon-") + podId; }
QString helperLock(const QString &podId) { return QStringLiteral("runpod-") + podId; }
// The longest a live holder keeps each (the add-on's own cap; a helper install's ready limit, then its add-on), and a margin. A lock held
// longer is a stuck holder's (a stopped CLI, a hung ssh): it no longer keeps the pod from its idle stop, nor a run waiting.
constexpr qint64 kLockMarginMs = 120000;
qint64 addonLockCapMs() { return qint64(PairOptions().addonMaxSeconds) * 1000 + kLockMarginMs; }
qint64 helperLockCapMs() {
    static const qint64 cap = qint64(RunPod::Options().readyTimeoutMs) + addonLockCapMs(); // once: Options() reads the paths
    return cap;
}
} // namespace

bool podAddonInstallingElsewhere(const QString &podId) {
    if (!validPodId(podId))
        return false;
    // Looks that never take a lock: the installer's own try stays free. This process's own helper update is not "elsewhere": it installs the
    // add-on itself after the switch.
    const qint64 updater = PairHostLock::holder(helperLock(podId), helperLockCapMs());
    return PairHostLock::heldByAnyone(addonLock(podId), addonLockCapMs()) || (updater != 0 && updater != QCoreApplication::applicationPid());
}

void noteRecordedAddon(HostAddon &addon, const RunPodState &state, const std::function<bool(const QString &)> &elsewhere) {
    addon.follow(state.active() ? state.podId : QString());
    if (state.state != QLatin1String("ready"))
        return;
    const bool ssh = state.transport == QLatin1String("ssh") && !state.podId.isEmpty();
    if (addon.elsewhere()) {
        if (elsewhere && ssh && elsewhere(state.podId))
            return; // still going there
        addon.elsewhereOver(); // over: what it left is in the record
    }
    // Installing (this process's own install) and Installed stand. Failed and Skipped are this process's last word, not the pod's: another
    // Fugue's install that is going, or that has put it there since, is followed too. Only an Idle add-on takes the record's failure, so this
    // process's own reason is not replaced by an older one.
    const HostAddon::State known = addon.state();
    if (known == HostAddon::State::Installing || known == HostAddon::State::Installed)
        return;
    if (state.addon == QLatin1String("installed"))
        return addon.markInstalled();
    if (state.addon != QLatin1String("unusable") && ssh && elsewhere && elsewhere(state.podId))
        return addon.installingElsewhere(); // the record is of before that install: it is not the verdict
    if (known == HostAddon::State::Idle && (state.addon == QLatin1String("failed") || state.addon == QLatin1String("unusable")))
        addon.skip(state.addonNote.isEmpty() ? QStringLiteral("it did not install") : state.addonNote, state.addon == QLatin1String("failed"));
}

void noteRecordedPodAddons(HostAddons &addons, const QString &statePath, const std::function<bool(const QString &)> &elsewhere) {
    const QJsonObject all = readAll(statePath);
    for (auto it = all.begin(); it != all.end(); ++it) {
        const RunPodState recorded = RunPodState::fromJson(it.value().toObject());
        if (const std::shared_ptr<HostAddon> known = addons.find(it.key()))
            noteRecordedAddon(*known, recorded, elsewhere);
        else if (!recorded.addon.isEmpty() || recorded.state == QLatin1String("ready"))
            noteRecordedAddon(*addons.get(it.key()), recorded, elsewhere);
    }
}

QString recordedAddonWord(const HostAddon &addon) {
    switch (addon.state()) {
    case HostAddon::State::Installed:
        return QStringLiteral("installed");
    case HostAddon::State::Failed:
        return QStringLiteral("failed");
    case HostAddon::State::Skipped:
        return addon.offerable() ? QStringLiteral("failed") : QStringLiteral("unusable");
    default:
        return {};
    }
}

QJsonObject RunPodState::toJson() const {
    QJsonObject o{{"state", state}, {"pod_id", podId}, {"gpu_id", gpuId}, {"gpu", gpuName}, {"price_per_hour", pricePerHour},
                  {"started_at", textOf(startedAt)}, {"last_activity", textOf(lastActivity)}, {"ended_at", textOf(endedAt)},
                  {"nonce", nonce}, {"budget_usd", budgetUsd}, {"idle_minutes", idleMinutes}, {"volume_id", volumeId}, {"end_reason", endReason},
                  {"last_cost_usd", lastCostUsd}, {"account", account}};
    if (!describe.isEmpty())
        o.insert("describe", describe);
    if (!transport.isEmpty()) {
        o.insert("transport", transport);
        o.insert("ssh_host", sshHost);
        o.insert("ssh_port", sshPort);
        o.insert("ssh_user", sshUser);
        o.insert("layout", layout);
        o.insert("helper_build", helperBuild);
        if (!helperEngine.isEmpty())
            o.insert("helper_engine", helperEngine);
        o.insert("watch", watch);
        if (!addon.isEmpty()) {
            o.insert("addon", addon);
            o.insert("addon_note", addonNote);
        }
    }
    if (ownerPid > 0) {
        o.insert("owner_pid", double(ownerPid));
        o.insert("heartbeat", textOf(heartbeat));
    }
    return o;
}

RunPodState RunPodState::fromJson(const QJsonObject &o) {
    RunPodState s;
    s.state = o.value("state").toString();
    s.podId = o.value("pod_id").toString();
    s.gpuId = o.value("gpu_id").toString();
    s.gpuName = o.value("gpu").toString();
    s.pricePerHour = o.value("price_per_hour").toDouble();
    s.startedAt = timeOf(o.value("started_at").toString());
    s.lastActivity = timeOf(o.value("last_activity").toString());
    s.endedAt = timeOf(o.value("ended_at").toString());
    s.nonce = o.value("nonce").toString();
    s.budgetUsd = o.value("budget_usd").toDouble();
    s.idleMinutes = o.value("idle_minutes").toInt(10);
    s.volumeId = o.value("volume_id").toString();
    s.endReason = o.value("end_reason").toString();
    s.lastCostUsd = o.value("last_cost_usd").toDouble();
    s.account = o.value("account").toString(); // a file from before accounts has none: the default account
    s.describe = o.value("describe").toObject();
    s.transport = o.value("transport").toString();
    s.sshHost = o.value("ssh_host").toString();
    s.sshPort = o.value("ssh_port").toInt();
    s.sshUser = o.value("ssh_user").toString();
    s.layout = o.value("layout").toString();
    s.helperBuild = o.value("helper_build").toString();
    s.helperEngine = o.value("helper_engine").toString();
    s.watch = o.value("watch").toString();
    s.addon = o.value("addon").toString();
    s.addonNote = o.value("addon_note").toString();
    s.ownerPid = qint64(o.value("owner_pid").toDouble());
    s.heartbeat = timeOf(o.value("heartbeat").toString());
    if (!s.podId.isEmpty() && !validPodId(s.podId)) { // never trust an id from a file to build a URL
        s.podId.clear();
        if (s.state == QLatin1String("starting") || s.state == QLatin1String("ready"))
            s.state = QStringLiteral("stopped");
    }
    return s;
}

RunPodState loadRunPodState(const QString &instance, const QString &path) { return RunPodState::fromJson(readAll(path).value(instance).toObject()); }

QString runPodAddress(const RunPodState &state) {
    if (state.state != QLatin1String("ready") || state.transport != QLatin1String("ssh") || state.sshHost.isEmpty())
        return {};
    return QStringLiteral("ssh://%1@%2:%3").arg(state.sshUser, state.sshHost).arg(state.sshPort);
}

QString runPodKeysRoot() { return configDir() + QStringLiteral("/runpod-pods"); }

RunPodLayout runPodLayout(bool volume, const QString &workspace, const QString &home) {
    if (volume)
        return {workspace + QStringLiteral("/fugue/lib"), workspace + QStringLiteral("/models"), workspace + QStringLiteral("/cache"), workspace + QStringLiteral("/state")};
    return {home + QStringLiteral("/.local/lib/fugue"), home + QStringLiteral("/fugue/models"), home + QStringLiteral("/fugue/cache"), QString()};
}

SshHost runPodSshHostOf(const QString &instanceName, const RunPodState &state, const QString &keysRoot, bool firstConnect) {
    SshHost host;
    host.name = instanceName;
    static const QRegularExpression user(QStringLiteral("^[a-z_][a-z0-9_-]*$"));
    if (!validPodId(state.podId) || !user.match(state.sshUser).hasMatch() || !SshShell::validHost(state.sshHost) || state.sshPort < 1 || state.sshPort > 65535)
        return host;
    host.destination = state.sshUser + QLatin1Char('@') + state.sshHost;
    host.port = state.sshPort;
    const QString folder = keysRoot + QLatin1Char('/') + state.podId;
    host.identityFile = folder + QStringLiteral("/id_ed25519");
    host.knownHostsFile = folder + QStringLiteral("/known_hosts");
    host.hostKeyAlias = QStringLiteral("fugue-pod-") + state.podId.toLower();
    host.noUserConfig = true;
    host.strictHostKey = !firstConnect;
    const RunPodLayout layout = runPodLayout(state.layout == QLatin1String("volume"));
    host.helper = layout.lib + QStringLiteral("/fugue-helper-cuda");
    host.models = layout.models;
    host.cache = layout.cache;
    host.stateHome = layout.stateHome;
    host.idleMs = std::max(1, state.idleMinutes) * 60000;
    host.firstIdleMs = 120000;
    return host;
}

std::optional<SshHost> runPodSshHost(const ProviderInstance &instance, const QString &statePath, const QString &keysRoot) {
    const RunPodState state = loadRunPodState(instance.name, statePath);
    if (runPodAddress(state).isEmpty())
        return std::nullopt;
    const SshHost host = runPodSshHostOf(instance.name, state, keysRoot);
    if (host.destination.isEmpty() || !QFileInfo::exists(host.identityFile))
        return std::nullopt;
    return host;
}

QList<ProviderInstance> resolveRunPodInstances(QList<ProviderInstance> instances, const QString &statePath, const QString &keysRoot) {
    for (ProviderInstance &instance : instances)
        if (instance.type == QLatin1String("runpod")) {
            instance.key.clear(); // no bearer key: each session makes its own
            instance.address.clear();
            instance.pod.clear();
            if (runPodSshHost(instance, statePath, keysRoot)) {
                const RunPodState state = loadRunPodState(instance.name, statePath);
                instance.address = runPodAddress(state);
                instance.pod = state.podId;
            }
        }
    return instances;
}

bool runPodIsLegacy(const QString &instanceName, const QString &statePath) {
    const RunPodState state = loadRunPodState(instanceName, statePath);
    return state.active() && state.transport != QLatin1String("ssh");
}

// --- the manager ---------------------------------------------------------------------

RunPod::RunPod(const ProviderInstance &instance, RunPodHttp *http, QObject *parent) : RunPod(instance, http, Options(), parent) {}

RunPod::RunPod(const ProviderInstance &instance, RunPodHttp *http, Options options, QObject *parent)
    : QObject(parent), m_instance(instance), m_settings(RunPodSettings::fromInstance(instance)), m_http(http), m_options(std::move(options)) {
    if (!m_http) {
        m_ownHttp = makeRunPodHttp();
        m_http = m_ownHttp.get();
    }
    connect(&m_tick, &QTimer::timeout, this, [this] {
        if (!m_busy)
            reap([](const QString &) {});
        if (m_updateWaits) // another process's install held the pod: no signal here says when it is over
            updateHelper(m_updateBusy);
    });
    connect(&m_beat, &QTimer::timeout, this, &RunPod::beat);
    // An update that gave way to this process's add-on install (it holds the pod) is looked at again once that is over.
    connect(this, &RunPod::addonSettled, this, [this] { updateHelper(m_updateBusy); });
    followRecord();
}

std::shared_ptr<HostAddon> RunPod::addonOf(const QString &podId) const {
    const std::shared_ptr<HostAddon> podAddon = addon();
    podAddon->follow(podId);
    return podAddon;
}

// A pod another process started (or this window before a restart), or one another process replaced this one's with: its add-on as that process
// left it. One that did not install is offered to a run that needs it, and a yes runs this pod's own look and install (as `fugue runpod start`
// on a ready pod does).
void RunPod::followRecord(const RunPodState &recorded) {
    const std::shared_ptr<HostAddon> podAddon = addon();
    noteRecordedAddon(*podAddon, recorded);
    if (!podAddon->offerable() || podAddon->hasRetry() || recorded.transport != QLatin1String("ssh"))
        return;
    const QPointer<RunPod> self(this);
    const std::weak_ptr<HostAddon> weak = podAddon; // the retry lives in the HostAddon: no cycle
    podAddon->setRetry([self, weak] {
        const std::shared_ptr<HostAddon> host = weak.lock();
        if (!host || !self)
            return;
        host->expectInstall(); // at once: a run that looks before this object's thread gets to it waits
        QMetaObject::invokeMethod(self.data(), [self] {
            if (self)
                self->lookForAddon([](const Result<QJsonObject> &) {}, true);
        }, Qt::QueuedConnection);
    });
}

RunPod::~RunPod() {
    m_cancel->store(true);
    for (QThread *worker : std::as_const(m_workers)) {
        worker->wait();
        delete worker;
    }
    m_workers.clear();
    endStartingPod();
}

// A start that is still provisioning when its manager goes (the window quits, a command is interrupted) must not leave the pod billing: the
// workers are stopped, then RunPod is asked to end the pod, for a few seconds at most. A hard crash cannot do this; the next reap() covers that.
void RunPod::endStartingPod() {
    m_closing = true;
    m_beat.stop();
    m_tick.stop();
    m_waitStep.reset();
    m_pullLog.reset();
    const RunPodState s = state();
    if (!m_busy || s.state != QLatin1String("starting") || !validPodId(s.podId) || apiKey().isEmpty())
        return;
    if (QCoreApplication::instance())
        QCoreApplication::removePostedEvents(this); // the worker's last words and the poll's next step are not wanted any more
    QEventLoop loop;
    auto status = std::make_shared<int>(-1); // -1: no answer yet; the reply may come after this function has returned
    QTimer limit;
    limit.setSingleShot(true);
    connect(&limit, &QTimer::timeout, &loop, &QEventLoop::quit);
    api("POST", QStringLiteral("/pods/") + s.podId + QStringLiteral("/action"), compactJson(QJsonObject{{"action", "terminate"}}), [status, &loop](const RunPodReply &reply) {
        *status = reply.status;
        if (loop.isRunning())
            loop.quit();
    });
    limit.start(m_options.quitEndMs);
    if (*status < 0)
        loop.exec();
    if (*status == 200 || *status == 202 || *status == 204 || *status == 404)
        ended(s, QStringLiteral("stopped"));
}

void RunPod::beat() {
    const QDateTime time = now();
    const qint64 pid = QCoreApplication::applicationPid();
    update([&](RunPodState &st) {
        if (st.state != QLatin1String("starting"))
            return false;
        st.ownerPid = pid;
        st.heartbeat = time;
        return true;
    });
}

void RunPod::setInstance(const ProviderInstance &instance) {
    m_instance = instance;
    if (!m_busy)
        m_settings = RunPodSettings::fromInstance(instance);
}

QString runPodSlug(const QString &instanceName) {
    QString slug;
    for (const QChar c : instanceName.toLower())
        if (c.unicode() < 128 && c.isLetterOrNumber())
            slug += c;
    // The hash tells apart two instances that squash to the same letters ("Run Pod", "RunPod").
    return slug.left(12) + QLatin1Char('-') + QString::fromLatin1(QCryptographicHash::hash(instanceName.toUtf8(), QCryptographicHash::Sha1).toHex().left(6));
}

QString RunPod::apiBase() {
    const QString base = loopbackEnv("FUGUE_RUNPOD_API");
    return base.isEmpty() ? kApiDefault : base;
}

QDateTime RunPod::now() const { return utcNow(m_options.clock); }

RunPodState RunPod::state() const { return loadRunPodState(m_instance.name, m_options.statePath); }

QString RunPod::apiKey() const {
    ProviderInstance owner = m_instance;
    if (const RunPodState s = state(); s.recorded())
        owner.settings.insert(QStringLiteral("account"), s.account); // empty (a file from before accounts too): the default account
    return runPodKeyFor(owner, m_options.secretsPath);
}

bool RunPod::save(const RunPodState &state) {
    QDir().mkpath(QFileInfo(m_options.statePath).path());
    QLockFile lock(m_options.statePath + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000) || !fileProblem(m_options.statePath).isEmpty())
        return false;
    QJsonObject all = readAll(m_options.statePath);
    all.insert(m_instance.name, state.toJson());
    const bool ok = writeJsonFile(m_options.statePath, all).isEmpty();
    lock.unlock();
    if (ok)
        emit changed();
    return ok;
}

QString RunPod::stateProblem() const { return fileProblem(m_options.statePath); }

double RunPod::costOf(const RunPodState &state) const {
    if (!state.active() || !state.startedAt.isValid())
        return state.lastCostUsd;
    return state.pricePerHour * std::max<qint64>(0, state.startedAt.secsTo(now())) / 3600.0;
}

Result<QJsonObject> RunPod::failure(const QString &code, const QString &message, const QString &hint) const {
    return Result<QJsonObject>(makeError(code, message, hint));
}

Result<QJsonObject> RunPod::keyMissing() const {
    return failure(QStringLiteral("usage"), QStringLiteral("%1 has no RunPod API key.").arg(m_instance.name),
                   QStringLiteral("Make a restricted key at runpod.io/console/user/settings (pods and network volumes read and write, catalog read) and set it in Settings > Providers."));
}

void RunPod::finish(Done done, const Result<QJsonObject> &result) {
    m_busy = false;
    m_waitStep.reset();
    m_pullLog.reset();
    m_beat.stop();
    if (m_closing)
        return;
    done(result);
}

void RunPod::api(const QByteArray &method, const QString &path, const QByteArray &body, RunPodHttp::Done done) {
    m_http->send(method, QUrl(apiBase() + path), body, apiKey().toUtf8(), std::move(done));
}

// GET /v2/pods is cursor-paginated: follow pagination.nextCursor while pagination.hasNextPage, to the end. A list cut short would miss a pod
// (and leave it billing), so a page cap or a bad page is an error, never a partial list.
void RunPod::listPods(std::function<void(const QString &error, const QJsonArray &pods)> done) {
    listPodsPage({}, QJsonArray(), 1, std::move(done));
}

void RunPod::listPodsPage(const QString &cursor, const QJsonArray &sofar, int page, std::function<void(const QString &, const QJsonArray &)> done) {
    const QString path = cursor.isEmpty() ? QStringLiteral("/pods") : QStringLiteral("/pods?cursor=") + QString::fromLatin1(QUrl::toPercentEncoding(cursor));
    api("GET", path, {}, [this, sofar, page, done](const RunPodReply &reply) {
        if (reply.status != 200)
            return done(reply.status ? QStringLiteral("HTTP %1").arg(reply.status) : detailOf(reply), {});
        const QJsonDocument document = QJsonDocument::fromJson(reply.body);
        const QJsonObject object = document.object();
        QJsonArray pods = sofar;
        for (const QJsonValue &item : document.isArray() ? document.array() : object.value("pods").toArray())
            pods.append(item);
        const QJsonObject pagination = object.value("pagination").toObject();
        const QString next = pagination.value("nextCursor").toString();
        if (!pagination.value("hasNextPage").toBool() || next.isEmpty())
            return done(QString(), pods);
        if (page >= kRunPodMaxPages)
            return done(QStringLiteral("the pod list has more than %1 pages, so it was not read to the end").arg(kRunPodMaxPages), {});
        listPodsPage(next, pods, page + 1, done);
    });
}

QString RunPod::costNotice(double pricePerHour) const {
    return QStringLiteral("RunPod rents the GPU at %1 per hour, billed per second until the pod is stopped. RunPod needs at least an hour of credit (%1) on the account before it starts a pod.")
        .arg(moneyText(pricePerHour));
}

QJsonObject RunPod::status() const { return status(readJsonObject(m_options.statePath)); }

QJsonObject RunPod::status(const Result<QJsonObject> &file) const {
    const RunPodState s = RunPodState::fromJson(file ? file.value().value(m_instance.name).toObject() : QJsonObject());
    const qint64 elapsed = s.active() && s.startedAt.isValid() ? std::max<qint64>(0, s.startedAt.secsTo(now())) : 0;
    const bool idleCounts = s.state == QLatin1String("ready") && s.lastActivity.isValid(); // the idle stop counts from the last activity
    const QString state = s.state.isEmpty() ? QStringLiteral("stopped") : s.state;
    QJsonObject status{{"instance", m_instance.name},
                       {"state", state},
                       {"pod_id", s.podId},
                       {"gpu", s.gpuName},
                       {"gpu_id", s.gpuId},
                       {"price_per_hour", s.pricePerHour},
                       {"elapsed_s", double(elapsed)},
                       {"cost_usd", costOf(s)},
                       {"budget_usd", s.active() ? s.budgetUsd : m_settings.budgetUsd},
                       {"idle_minutes", s.active() ? s.idleMinutes : m_settings.idleMinutes},
                       {"ssh", runPodAddress(s)},
                       {"volume_id", s.active() ? s.volumeId : m_settings.volumeId},
                       {"image", m_settings.image},
                       {"end_reason", s.endReason},
                       {"last_cost_usd", s.lastCostUsd},
                       {"state_problem", fileProblem(m_options.statePath, file)},
                       {"helper_warning", s.state != QLatin1String("ready")      ? QString()
                                          : s.watch == QLatin1String("nokey") ? QStringLiteral("RunPod gave this pod no key, so it cannot end itself: it runs until Fugue's window or `fugue runpod stop` ends it")
                                          : s.watch == QLatin1String("moved") ? QStringLiteral("RunPod gave this pod another ssh address, so its container may have restarted and lost its watchdog: it runs until Fugue's window or `fugue runpod stop` ends it")
                                                                              : QString()},
                       {"watch", s.watch},
                       {"pending_cleanup", !s.nonce.isEmpty() && !s.active()}};
    if (idleCounts) // only a countdown that runs: a ready pod with no activity recorded has none
        status.insert(QStringLiteral("idle_in_s"), double(std::max<qint64>(0, qint64(s.idleMinutes) * 60 - s.lastActivity.secsTo(now()))));
    return status;
}

void RunPod::touch() {
    const QDateTime time = now();
    if (m_touched.isValid() && m_touched <= time && m_touched.secsTo(time) < 5)
        return;
    m_touched = time;
    update([time](RunPodState &s) {
        if (s.state != QLatin1String("ready"))
            return false;
        s.lastActivity = time;
        return true;
    });
}

// Read after the lock is taken, changed, written: two Fugue processes never undo each other's change.
namespace {
// One instance's record in the state file, changed under the file's lock: `change` returns false to leave it. Any thread.
bool updateRecord(const QString &statePath, const QString &instance, const std::function<bool(RunPodState &)> &change) {
    QDir().mkpath(QFileInfo(statePath).path());
    QLockFile lock(statePath + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000) || !fileProblem(statePath).isEmpty())
        return false;
    QJsonObject all = readAll(statePath);
    RunPodState s = RunPodState::fromJson(all.value(instance).toObject());
    if (!change(s))
        return false;
    all.insert(instance, s.toJson());
    return writeJsonFile(statePath, all).isEmpty();
}

// Where pod `podId`'s add-on stands, put in its record (unchanged when it says so already). True when it was written. `activity`, when
// valid, is the pod's last activity too (an install that just ended: written with its verdict, while its lock is still held, so no idle
// check between the lock's release and a later touch() finds the pod idle since before the install).
bool recordAddonOf(const QString &statePath, const QString &instance, const QString &podId, const HostAddon &podAddon, const QDateTime &activity = {}) {
    const QString word = recordedAddonWord(podAddon);
    const QString note = word.isEmpty() ? QString() : podAddon.reason();
    return updateRecord(statePath, instance, [&](RunPodState &st) {
        if (st.podId != podId || (st.addon == word && st.addonNote == note && !activity.isValid()))
            return false;
        st.addon = word;
        st.addonNote = note;
        if (activity.isValid() && st.state == QLatin1String("ready"))
            st.lastActivity = activity;
        return true;
    });
}

// What the record keeps of a helper's engine build (its pins), to tell when the helper on the pod became another build.
QString engineOf(const Description &described) { return described.engineFork + QLatin1Char('/') + described.engineGgml; }
} // namespace

bool RunPod::update(const std::function<bool(RunPodState &)> &change) {
    const bool ok = updateRecord(m_options.statePath, m_instance.name, change);
    if (ok)
        emit changed();
    return ok;
}

// --- GPUs and volumes -----------------------------------------------------------------

void RunPod::gpus(std::function<void(const Result<QList<RunPodGpu>> &)> done) {
    if (apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QList<RunPodGpu>>(keyMissing().errors())); });
    const QString cloud = m_settings.cloud;
    api("GET", QStringLiteral("/catalog/gpus?include=AVAILABILITY&product=POD&cloud=") + cloud, {}, [this, done, cloud](const RunPodReply &reply) {
        if (reply.status != 200)
            return done(Result<QList<RunPodGpu>>(makeError(QStringLiteral("provider_unreachable"),
                                                           QStringLiteral("RunPod did not give its GPU list (%1).").arg(reply.status ? QStringLiteral("HTTP %1: %2").arg(reply.status).arg(detailOf(reply)) : detailOf(reply)),
                                                           reply.status == 401 || reply.status == 403 ? QStringLiteral("Check the API key and that it may read the catalog.") : QString())));
        QList<RunPodGpu> list;
        const QJsonDocument document = QJsonDocument::fromJson(reply.body);
        const QJsonArray gpus = document.isArray() ? document.array() : document.object().value("gpus").toArray();
        for (const QJsonValue &item : gpus) {
            const QJsonObject o = item.toObject();
            const QJsonObject price = o.value("price").toObject();
            RunPodGpu gpu;
            gpu.id = o.value("id").toString();
            gpu.name = o.value("name").toString(gpu.id);
            gpu.memoryGb = o.value("memory").toInt();
            gpu.pricePerHour = price.value(cloud == QLatin1String("COMMUNITY") ? "community" : "secure").toDouble();
            gpu.availability = o.value("availability").toString();
            if (!gpu.id.isEmpty() && o.value(cloud == QLatin1String("COMMUNITY") ? "community" : "secure").toBool(true))
                list << gpu;
        }
        std::sort(list.begin(), list.end(), [](const RunPodGpu &a, const RunPodGpu &b) { return a.pricePerHour < b.pricePerHour; });
        done(Result<QList<RunPodGpu>>(list));
    });
}

QString RunPodDataCenter::stockOf(const QString &gpuId) const {
    if (!hasStock)
        return {};
    for (const RunPodGpuStock &gpu : gpus)
        if (gpu.id == gpuId)
            return gpu.availability;
    return QStringLiteral("NONE");
}

QString RunPodDataCenter::regionText() const {
    QString text = region.toLower().replace(QLatin1Char('_'), QLatin1Char(' '));
    if (text.isEmpty() || text == QLatin1String("unknown"))
        return {};
    bool upper = true;
    for (QChar &c : text) {
        if (upper)
            c = c.toUpper();
        upper = c == QLatin1Char(' ');
    }
    return text;
}

const RunPodDataCenter *findDataCenter(const QList<RunPodDataCenter> &list, const QString &id) {
    for (const RunPodDataCenter &dc : list)
        if (dc.id.compare(id.trimmed(), Qt::CaseInsensitive) == 0)
            return &dc;
    return nullptr;
}

QList<RunPodGpu> gpusAt(QList<RunPodGpu> catalog, const RunPodDataCenter *dc) {
    if (!dc || !dc->hasStock)
        return catalog;
    for (RunPodGpu &gpu : catalog)
        gpu.availability = dc->stockOf(gpu.id);
    return catalog;
}

QStringList outOfStock(const RunPodDataCenter *dc, const QStringList &wanted) {
    QStringList none;
    if (dc && dc->hasStock)
        for (const QString &id : wanted)
            if (dc->stockOf(id) == QLatin1String("NONE"))
                none << id;
    return none;
}

void RunPod::dataCenters(std::function<void(const Result<QList<RunPodDataCenter>> &)> done) {
    if (apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QList<RunPodDataCenter>>(keyMissing().errors())); });
    api("GET", QStringLiteral("/catalog/datacenters?include=GPU_AVAILABILITY"), {}, [done](const RunPodReply &reply) {
        if (reply.status != 200)
            return done(Result<QList<RunPodDataCenter>>(makeError(QStringLiteral("provider_unreachable"),
                                                                  QStringLiteral("RunPod did not give its data centers (%1).").arg(reply.status ? QStringLiteral("HTTP %1: %2").arg(reply.status).arg(detailOf(reply)) : detailOf(reply)),
                                                                  reply.status == 401 || reply.status == 403 ? QStringLiteral("Check the API key and that it may read the catalog.") : QString())));
        const QJsonDocument document = QJsonDocument::fromJson(reply.body);
        const QJsonArray items = document.isArray() ? document.array() : document.object().value("dataCenters").toArray();
        const auto strings = [](const QJsonValue &value) {
            QStringList out;
            for (const QJsonValue &item : value.toArray())
                out << item.toString();
            return out;
        };
        QList<RunPodDataCenter> list;
        for (const QJsonValue &item : items) {
            const QJsonObject o = item.toObject();
            RunPodDataCenter dc;
            dc.id = o.value("id").toString();
            if (dc.id.isEmpty())
                continue;
            dc.name = o.value("name").toString(dc.id);
            dc.region = o.value("region").toString();
            dc.compliance = strings(o.value("compliance"));
            dc.networkVolumeTypes = strings(o.value("networkVolumeTypes"));
            dc.globalNetwork = o.value("globalNetwork").toBool();
            dc.hasStock = o.contains("gpuAvailability"); // without the array the stock is unknown: nothing is skipped or reordered by it
            for (const QJsonValue &gpu : o.value("gpuAvailability").toArray()) {
                const QJsonObject g = gpu.toObject();
                dc.gpus.append({g.value("id").toString(), g.value("name").toString(g.value("id").toString()), g.value("availability").toString().toUpper()});
            }
            list << dc;
        }
        std::sort(list.begin(), list.end(), [](const RunPodDataCenter &a, const RunPodDataCenter &b) { return QString::localeAwareCompare(a.id, b.id) < 0; });
        done(Result<QList<RunPodDataCenter>>(list));
    });
}

void RunPod::createVolume(int sizeGb, const QString &dataCenter, Done done) {
    if (apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(keyMissing()); });
    if (sizeGb < 10 || sizeGb > 4096 || dataCenter.trimmed().isEmpty())
        return QTimer::singleShot(0, this, [this, done] {
            done(failure(QStringLiteral("usage"), QStringLiteral("A network volume is 10 to 4096 GB and needs a data center such as EU-RO-1.")));
        });
    const QByteArray body = compactJson(QJsonObject{{"name", "fugue-models"}, {"size", sizeGb}, {"dataCenter", dataCenter.trimmed()}});
    api("POST", QStringLiteral("/network-volumes"), body, [this, done, sizeGb, dataCenter](const RunPodReply &reply) {
        const QJsonObject volume = QJsonDocument::fromJson(reply.body).object();
        if ((reply.status != 200 && reply.status != 201) || volume.value("id").toString().isEmpty())
            return done(failure(QStringLiteral("provider_unreachable"),
                                QStringLiteral("RunPod did not make the volume (%1).").arg(reply.status ? QStringLiteral("HTTP %1: %2").arg(reply.status).arg(detailOf(reply)) : detailOf(reply)),
                                reply.status == 402 ? QStringLiteral("Add credit to the RunPod account.") : QString()));
        done(Result<QJsonObject>(QJsonObject{{"volume_id", volume.value("id").toString()}, {"data_center", dataCenter.trimmed()}, {"size_gb", sizeGb}}));
    });
}

// --- start ---------------------------------------------------------------------------

struct RunPod::Attempt {
    QStringList candidates;
    QMap<QString, double> prices; // the catalog's price per hour of each candidate: what the person was shown and said yes to
    int index = 0;
    QString nonce;
    QString name;
    QString pubKey;    // the per-pod ssh key's public line, given to the pod as PUBLIC_KEY
    QString createdId; // the pod that was made, once it is
    std::optional<SignedRelease> source; // the verified prebuilt helper, fetched before anything is rented
    QStringList refused; // why each GPU was not given
    int pods = 0;        // pods made by this start (a pod without a public ssh port is ended and another is made elsewhere, up to kMaxPodsPerStart)
    QStringList badDataCenters; // data centers whose pod got no public ssh port
    std::optional<QList<RunPodDataCenter>> catalog; // the data centers' stock, fetched when the first pod has to be replaced
    Done done;
};

namespace {
constexpr int kMaxPodsPerStart = 3;
}

QString defaultRunPodGpu(const QList<RunPodGpu> &catalog, int minGb) {
    const RunPodGpu *best = nullptr, *roomy = nullptr;
    for (const RunPodGpu &gpu : catalog) {
        if (gpu.pricePerHour <= 0)
            continue;
        if (!best || gpu.pricePerHour < best->pricePerHour)
            best = &gpu;
        if (gpu.memoryGb >= minGb && gpu.availability != QLatin1String("NONE") && (!roomy || gpu.pricePerHour < roomy->pricePerHour))
            roomy = &gpu;
    }
    return roomy ? roomy->id : best ? best->id : QString();
}

Result<RunPodQuote> makeRunPodQuote(const RunPodSettings &settings, const QList<RunPodGpu> &catalog) {
    RunPodQuote quote;
    QStringList unknown;
    for (const QString &id : settings.gpus) {
        const auto found = std::find_if(catalog.cbegin(), catalog.cend(), [&](const RunPodGpu &gpu) { return gpu.id == id; });
        if (found == catalog.cend() || found->pricePerHour <= 0) {
            unknown << id;
            continue;
        }
        quote.gpus << *found;
        quote.highest = std::max(quote.highest, found->pricePerHour);
    }
    if (!unknown.isEmpty())
        return Result<RunPodQuote>(makeError(QStringLiteral("usage"), QStringLiteral("RunPod lists no price in the %1 cloud for: %2. Nothing is started without a price.").arg(settings.cloud.toLower(), unknown.join(QStringLiteral(", "))),
                                             QStringLiteral("Remove them from the GPU list, or pick GPUs from the catalog.")));
    if (quote.gpus.isEmpty())
        return Result<RunPodQuote>(makeError(QStringLiteral("usage"), QStringLiteral("No GPU is chosen."), QStringLiteral("Choose at least one GPU type.")));
    if (settings.budgetUsd > 0 && settings.budgetUsd < quote.highest * 0.1)
        return Result<RunPodQuote>(makeError(QStringLiteral("usage"), QStringLiteral("The budget (%1) is under six minutes of the dearest GPU (%2 per hour): the pod would be ended before it is ready.").arg(moneyText(settings.budgetUsd), moneyText(quote.highest))));
    QStringList lines;
    for (int i = 0; i < quote.gpus.size(); ++i)
        lines << QStringLiteral("%1. %2 (%3 GB), %4 per hour").arg(i + 1).arg(quote.gpus.at(i).id).arg(quote.gpus.at(i).memoryGb).arg(moneyText(quote.gpus.at(i).pricePerHour));
    quote.text = QStringLiteral("Your prompts and pictures go to RunPod. GPUs, tried in this order until one is free: %1. ").arg(lines.join(QStringLiteral("; ")));
    if (!settings.dataCenter.isEmpty())
        quote.text += QStringLiteral("The pod is placed in data center %1; a GPU RunPod lists no stock of there is tried last. ").arg(settings.dataCenter);
    if (settings.cloud == QLatin1String("COMMUNITY"))
        quote.text += QStringLiteral("Community hosts are third parties. ");
    quote.text += settings.volumeId.isEmpty()
                      ? QStringLiteral("Without a network volume the pod downloads Fugue's helper (about 630 MB) and the ONNX CUDA add-on that runs the ONNX nodes on its GPU (about 1.1 GB) at every start, a few minutes in all, and models fetched on it are lost when it ends. A volume keeps all of them. ")
                      : QStringLiteral("The network volume keeps Fugue's helper, the ONNX CUDA add-on and the models fetched on the pod. ");
    quote.text += QStringLiteral("Billed per second until the pod is stopped. RunPod needs at least an hour of credit (up to %1) on the account. ").arg(moneyText(quote.highest));
    quote.text += settings.budgetUsd > 0 ? QStringLiteral("The pod is ended when it has cost %1. ").arg(moneyText(settings.budgetUsd)) : QStringLiteral("No budget is set. ");
    quote.text += QStringLiteral("An idle pod is ended by the open Fugue window and, with no window open, by a watchdog on the pod itself after the idle time; stop it yourself when you are done.");
    return Result<RunPodQuote>(quote);
}

void RunPod::quote(std::function<void(const Result<RunPodQuote> &)> done) {
    m_settings = RunPodSettings::fromInstance(m_instance);
    gpus([this, done](const Result<QList<RunPodGpu>> &catalog) {
        if (!catalog)
            return done(Result<RunPodQuote>(catalog.errors()));
        done(makeRunPodQuote(m_settings, catalog.value()));
    });
}

void RunPod::start(Done done, std::optional<RunPodQuote> shown) {
    const auto refuse = [this, done](const Result<QJsonObject> &why) { QTimer::singleShot(0, this, [done, why] { done(why); }); };
    if (m_busy)
        return refuse(failure(QStringLiteral("usage"), QStringLiteral("RunPod is already starting or stopping.")));
    if (apiKey().isEmpty())
        return refuse(keyMissing());
    if (const QString bad = stateProblem(); !bad.isEmpty())
        return refuse(failure(QStringLiteral("invalid_document"), bad));
    m_settings = RunPodSettings::fromInstance(m_instance);
    if (const QString bad = m_settings.problem(); !bad.isEmpty())
        return refuse(failure(QStringLiteral("usage"), bad));
    const RunPodState existing = state();
    if (!existing.active() && m_settings.gpus.isEmpty())
        return refuse(failure(QStringLiteral("usage"), QStringLiteral("%1 has no GPU chosen.").arg(m_instance.name), QStringLiteral("Choose at least one GPU type in Settings > Providers.")));
    m_busy = true;
    if (existing.active())
        return adopt(existing, std::move(done));
    quote([this, done, shown](const Result<RunPodQuote> &priced) {
        if (!priced)
            return finish(done, Result<QJsonObject>(priced.errors()));
        // The yes was for the list and prices that were shown: a different one needs asking again.
        if (shown && shown->text != priced->text)
            return finish(done, failure(QStringLiteral("usage"), QStringLiteral("RunPod's prices or your GPU list changed since you were asked."), QStringLiteral("Start again to see the new question.")));
        if (!state().nonce.isEmpty()) { // an earlier start was never settled: clean up after it first, so its pod is not lost
            return sweep(QString(), [this, done, priced](bool ok) {
                if (!ok)
                    return finish(done, failure(QStringLiteral("provider_unreachable"), QStringLiteral("An earlier start left a pod that could not be ended yet. Try again.")));
                m_busy = false;
                start(done, priced.value());
            });
        }
        auto attempt = std::make_shared<Attempt>();
        for (const RunPodGpu &gpu : priced->gpus) {
            attempt->candidates << gpu.id;
            attempt->prices.insert(gpu.id, gpu.pricePerHour);
        }
        attempt->nonce = hexKey().left(12);
        attempt->name = QStringLiteral("fugue-helper-%1-%2").arg(runPodSlug(m_instance.name), attempt->nonce);
        attempt->done = done;
        const auto begin = [this, attempt] { beginCreate(attempt); };
        const auto proceed = [this, done, attempt, begin] {
            if (m_settings.dataCenter.isEmpty())
                return begin();
            // A data center was chosen: the global catalog's stock says nothing about it, so its own is asked and decides the order only: a GPU with
            // stock first, the others after, never a refusal (RunPod's answer to the create is the one that says no).
            emit progress(QStringLiteral("Checking the stock in %1.").arg(m_settings.dataCenter));
            dataCenters([this, done, attempt, begin](const Result<QList<RunPodDataCenter>> &list) {
                const QString where = m_settings.dataCenter;
                if (!list) {
                    emit progress(QStringLiteral("Could not check the stock in %1 (%2); the GPUs are tried in order.").arg(where, list.errors().first().message));
                    return begin();
                }
                const RunPodDataCenter *dc = findDataCenter(list.value(), where);
                if (!dc) {
                    emit progress(QStringLiteral("RunPod lists no data center %1; asking for it anyway.").arg(where));
                    return begin();
                }
                // The data center's own stock decides the order, never whether to try: a GPU with stock goes first, one with none (or that its list
                // does not name) goes last, each group in the person's order. RunPod's answer, not this list, says no.
                m_settings.dataCenter = dc->id; // the id as RunPod lists it
                const QStringList none = outOfStock(dc, attempt->candidates);
                if (!none.isEmpty()) {
                    QStringList first;
                    for (const QString &id : attempt->candidates)
                        if (!none.contains(id))
                            first << id;
                    attempt->candidates = first + none;
                    for (const QString &id : none)
                        emit progress(QStringLiteral("%1 has no stock listed in %2: tried last.").arg(id, dc->id));
                }
                begin();
            });
        };
        // Before anything is rented: ssh and ssh-keygen run, and a prebuilt helper of this build exists (so the pod can be made useful).
        preflight(attempt, [this, done, proceed](const Result<QJsonObject> &ok) {
            if (!ok)
                return finish(done, ok);
            proceed();
        });
    });
}

void RunPod::beginCreate(std::shared_ptr<Attempt> attempt) {
    const Done done = attempt->done;
    // The intent first: a crash between the request and its answer leaves a record that names the pod it may have made.
    RunPodState intent = state();
    intent.state = QStringLiteral("creating");
    intent.podId.clear();
    intent.nonce = attempt->nonce;
    intent.account = runPodAccountOf(m_instance); // the pod is ended with the key of the account that made it (empty: the default one)
    intent.startedAt = now();
    if (!save(intent))
        return finish(done, failure(QStringLiteral("permission_denied"), QStringLiteral("The state could not be saved, so nothing was started."), stateProblem()));
    // The pod's key pair, made under the nonce before the create (the pod id is not known yet); created() renames the folder.
    const Result<QString> pub = makePodKey(m_options.keysRoot + QLatin1Char('/') + attempt->nonce);
    if (!pub)
        return giveUp(attempt, Result<QJsonObject>(pub.errors()));
    attempt->pubKey = pub.value();
    create(attempt);
}

void RunPod::adopt(const RunPodState &existing, Done done) {
    emit progress(QStringLiteral("A pod (%1) is already there; looking at it.").arg(existing.podId));
    m_busy = false;
    refresh([this, done](const Result<QJsonObject> &) {
        const RunPodState found = state();
        if (!found.active()) { // it was gone: begin again
            m_busy = false;
            return start(done);
        }
        m_busy = true;
        if (found.state == QLatin1String("ready")) // up and installed (or a pod an older Fugue started, which this one can only end)
            return finish(done, Result<QJsonObject>(status()));
        // A start that did not finish (its process died): it goes on from the ssh port, if its key pair is still here.
        if (found.transport != QLatin1String("ssh") || !QFileInfo::exists(m_options.keysRoot + QLatin1Char('/') + found.podId + QStringLiteral("/id_ed25519"))) {
            emit progress(QStringLiteral("The unfinished pod has no key kept here; ending it."));
            return stop([this, done](const Result<QJsonObject> &ended) {
                finish(done, ended ? failure(QStringLiteral("provider_unreachable"), QStringLiteral("A start that did not finish left a pod this Fugue cannot reach; it was ended."),
                                             QStringLiteral("Start again."))
                                   : ended);
            }, QStringLiteral("lost"));
        }
        waitUntilReady(found.podId, std::make_shared<Attempt>(), done);
    });
}

void RunPod::giveUp(std::shared_ptr<Attempt> attempt, const Result<QJsonObject> &why, bool keepNonce) {
    RunPodState s = state();
    s.state = QStringLiteral("stopped");
    if (!keepNonce) {
        s.podId.clear(); // a pod that was recorded and then ended
        s.nonce.clear(); // else the sweep (reap) still looks for a pod this start may have made
        for (const QString &name : {attempt->nonce, attempt->createdId})
            if (!name.isEmpty())
                QDir(m_options.keysRoot + QLatin1Char('/') + name).removeRecursively(); // the key pair of a pod that is not
    }
    save(s);
    m_busy = false;
    attempt->done(why);
}

void RunPod::create(std::shared_ptr<Attempt> attempt) {
    if (attempt->index >= attempt->candidates.size())
        return giveUp(attempt, failure(QStringLiteral("provider_unreachable"),
                                       QStringLiteral("RunPod has none of the GPUs you agreed to right now (%1).").arg(attempt->refused.join(QStringLiteral("; "))),
                                       QStringLiteral("Add another GPU type, try the other cloud, or try again later.")));
    const QString gpu = attempt->candidates.at(attempt->index);
    emit progress(QStringLiteral("Asking RunPod for %1 (%2 of %3).").arg(gpu).arg(attempt->index + 1).arg(attempt->candidates.size()));
    // Only sshd listens: 22/tcp is what gives the pod a public ssh port (ssh.direct). The base image starts sshd with PUBLIC_KEY.
    QJsonObject body{{"name", attempt->name},
                     {"image", m_settings.image},
                     {"gpu", QJsonObject{{"id", gpu}, {"count", 1}, {"minCudaVersion", "12.9"}}}, // the helper tarball is built on CUDA 12.9.1
                     {"cloud", m_settings.cloud},
                     {"disk", m_settings.containerDiskGb},
                     {"ports", QJsonArray{QStringLiteral("22/tcp")}},
                     {"env", QJsonObject{{"PUBLIC_KEY", attempt->pubKey}}}};
    if (!m_settings.volumeId.isEmpty())
        body.insert("mounts", QJsonObject{{"network", QJsonArray{QJsonObject{{"volumeId", m_settings.volumeId}, {"path", "/workspace"}}}}});
    if (!m_settings.dataCenter.isEmpty()) {
        body.insert("dataCenterIds", QJsonArray{m_settings.dataCenter});
    } else if (!attempt->badDataCenters.isEmpty()) {
        // A pod here had no public ssh port: only the data centers the catalog lists this GPU in, minus every bad one.
        QJsonArray allowed;
        for (const RunPodDataCenter &dc : attempt->catalog.value_or(QList<RunPodDataCenter>()))
            if ((!dc.hasStock || dc.stockOf(gpu) != QLatin1String("NONE")) && !attempt->badDataCenters.contains(dc.id, Qt::CaseInsensitive))
                allowed.append(dc.id);
        if (allowed.isEmpty()) {
            attempt->refused << QStringLiteral("%1: no other data center lists it").arg(gpu);
            ++attempt->index;
            return create(attempt);
        }
        body.insert("dataCenterIds", allowed);
    }
    api("POST", QStringLiteral("/pods"), compactJson(body), [this, attempt, gpu](const RunPodReply &reply) {
        const QJsonObject pod = QJsonDocument::fromJson(reply.body).object();
        if ((reply.status == 200 || reply.status == 201) && !pod.value("id").toString().isEmpty())
            return created(attempt, pod);
        const QString why = detailOf(reply);
        if (reply.status == 0 || reply.status >= 500) // it may have gone through (a create is not idempotent): look by name
            return findPod(attempt, 3, why);
        if (reply.status == 400 || reply.status == 403 || reply.status == 409) { // no capacity, or the pool is not open to this account: the next GPU
            attempt->refused << QStringLiteral("%1: %2").arg(gpu, why.isEmpty() ? QStringLiteral("HTTP %1").arg(reply.status) : why);
            ++attempt->index;
            return create(attempt);
        }
        const QString hint = reply.status == 401 ? QStringLiteral("RunPod refused the API key. Set a new one in Settings > Providers.")
                             : reply.status == 402 ? QStringLiteral("Add credit to the RunPod account: it must hold at least an hour of the pod's price.")
                             : reply.status == 429 ? QStringLiteral("RunPod asked to slow down. Try again in a minute.") : QString();
        giveUp(attempt, failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod did not start the pod (HTTP %1: %2).").arg(reply.status).arg(why), hint));
    });
}

void RunPod::findPod(std::shared_ptr<Attempt> attempt, int tries, const QString &why) {
    listPods([this, attempt, tries, why](const QString &error, const QJsonArray &pods) { // a failed list counts as "not there yet" and is tried again
        for (const QJsonValue &item : pods)
            if (item.toObject().value("name").toString() == attempt->name)
                return created(attempt, item.toObject());
        if (tries > 1)
            return void(QTimer::singleShot(m_options.pollMs * 2, this, [this, attempt, tries, why] { findPod(attempt, tries - 1, why); }));
        giveUp(attempt, failure(QStringLiteral("provider_unreachable"),
                                QStringLiteral("RunPod did not answer the request (%1). No pod named %2 showed in 3 checks%3.").arg(why, attempt->name, error.isEmpty() ? QString() : QStringLiteral(" (the last list failed: %1)").arg(error)),
                                QStringLiteral("If it appears later it is ended by the next check (the window, or `fugue runpod status`).")), true);
    });
}

void RunPod::created(std::shared_ptr<Attempt> attempt, const QJsonObject &pod) {
    const QString podId = pod.value("id").toString();
    attempt->createdId = podId;
    ++attempt->pods;
    static const QRegularExpression plausible(QStringLiteral("^[A-Za-z0-9_-]{1,64}$"));
    const auto terminateAndFail = [this, attempt, podId](const Result<QJsonObject> &why) {
        api("POST", QStringLiteral("/pods/") + podId + QStringLiteral("/action"), compactJson(QJsonObject{{"action", "terminate"}}), [this, attempt, podId, why](const RunPodReply &reply) {
            if (reply.status == 200 || reply.status == 202 || reply.status == 204 || reply.status == 404)
                return giveUp(attempt, why);
            // It could not be ended: say so, never "it was ended".
            giveUp(attempt, failure(QStringLiteral("provider_unreachable"),
                                    QStringLiteral("%1 Pod %2 could NOT be ended (%3): it may be billing.").arg(why.errors().isEmpty() ? QString() : why.errors().first().message, podId,
                                                                                                          reply.status ? QStringLiteral("HTTP %1").arg(reply.status) : detailOf(reply)),
                                    QStringLiteral("End it in the RunPod console (runpod.io/console/pods).")), true);
        });
    };
    if (!validPodId(podId)) {
        const Result<QJsonObject> why = failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod gave a pod id this Fugue does not accept (%1), so it was not used.").arg(podId.left(40)));
        if (plausible.match(podId).hasMatch()) {
            attempt->createdId.clear(); // not a folder name to touch
            return terminateAndFail(why); // still an id one can end by
        }
        // Not even that: the intent stays, and the sweep ends the pod by its name.
        attempt->createdId.clear();
        giveUp(attempt, failure(QStringLiteral("provider_unreachable"), why.errors().first().message + QStringLiteral(" Check the RunPod console for a pod named %1.").arg(attempt->name)), true);
        return;
    }
    RunPodState s;
    s.state = QStringLiteral("starting");
    s.podId = podId;
    s.gpuId = attempt->candidates.value(attempt->index);
    s.gpuName = pod.value("gpu").toObject().value("name").toString(s.gpuId);
    s.pricePerHour = attempt->prices.value(s.gpuId); // the catalog's price of the GPU actually given, the one the person saw
    s.startedAt = now(); // elapsed time is wall time from here, also after a restart (RunPod's own uptime is not read)
    s.lastActivity = s.startedAt;
    s.nonce = attempt->nonce;
    s.budgetUsd = m_settings.budgetUsd;
    s.idleMinutes = m_settings.idleMinutes;
    s.volumeId = m_settings.volumeId;
    s.describe = state().describe;
    s.account = state().account; // as the intent recorded it
    s.transport = QStringLiteral("ssh");
    s.layout = m_settings.volumeId.isEmpty() ? QStringLiteral("disk") : QStringLiteral("volume");
    s.ownerPid = QCoreApplication::applicationPid();
    s.heartbeat = s.startedAt;
    // The pod is recorded first (its key pair is still under the nonce, which the record names): a crash after the rename never leaves a key folder
    // that nothing records.
    if (!save(s))
        return terminateAndFail(failure(QStringLiteral("permission_denied"), QStringLiteral("The pod's state could not be saved, so the pod was ended."), stateProblem()));
    // The key pair made under the nonce now belongs to the pod. A pod whose key cannot be kept could never be reached again: end it.
    const QString from = m_options.keysRoot + QLatin1Char('/') + attempt->nonce, to = m_options.keysRoot + QLatin1Char('/') + podId;
    QDir(to).removeRecursively();
    if (!QDir().rename(from, to))
        return terminateAndFail(failure(QStringLiteral("permission_denied"), QStringLiteral("The pod's ssh key folder could not be kept, so the pod was ended."), to));
    emit progress(QStringLiteral("RunPod gave pod %1 (%2, %3 per hour). Waiting for it.").arg(podId, s.gpuId, moneyText(s.pricePerHour)));
    waitUntilReady(podId, attempt, attempt->done);
}

// The wait for a running pod's public ssh port. A fresh host first pulls the image (several GB), and the port only comes once the
// container runs: each pull or container line of the pod's log starts the port timeout again, up to a ceiling for the whole wait.
struct RunPod::PortWait {
    QElapsedTimer total; // since the pod first ran without a public ssh port
    QElapsedTimer since; // since then, or since the log's last pull or container line
    RunPodPullStage last = RunPodPullStage::None;
};

// What a start waits for, in order: RUNNING with a public ssh port (ssh.direct), then the bootstrap and the helper install over ssh (provision).
// readyTimeoutMs is the limit of all of it.
void RunPod::waitUntilReady(const QString &podId, std::shared_ptr<Attempt> attempt, Done done) {
    auto clock = std::make_shared<QElapsedTimer>();
    clock->start();
    auto portWait = std::make_shared<PortWait>();
    m_pullLog.reset();
    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weak = step;
    *step = [this, podId, attempt, done, clock, portWait, weak] {
        if (m_closing)
            return;
        const RunPodState s = state();
        if (s.podId != podId || !s.active()) // ended meanwhile (stop, terminate)
            return finish(done, failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before it was ready.")));
        if (clock->elapsed() > m_options.readyTimeoutMs) {
            emit progress(QStringLiteral("The pod did not become ready in time; ending it so it does not bill for nothing."));
            return stop([this, done](const Result<QJsonObject> &ended) {
                if (!ended)
                    return finish(done, ended); // it could not be ended: say that, not that it was
                finish(done, failure(QStringLiteral("provider_unreachable"),
                                     QStringLiteral("The pod did not become ready in %1 minutes, so it was ended.").arg(m_options.readyTimeoutMs / 60000),
                                     QStringLiteral("The image may still be downloading on that machine. Try again, or another GPU.")));
            }, QStringLiteral("stopped"));
        }
        const auto again = [this, weak] {
            QTimer::singleShot(m_options.pollMs, this, [weak] {
                if (const auto next = weak.lock())
                    (*next)();
            });
        };
        api("GET", QStringLiteral("/pods/") + podId, {}, [this, podId, attempt, done, again, clock, portWait](const RunPodReply &reply) {
            if (m_closing)
                return;
            if (reply.status == 404) {
                ended(state(), QStringLiteral("lost"));
                return finish(done, failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod no longer has pod %1.").arg(podId)));
            }
            const QJsonObject pod = QJsonDocument::fromJson(reply.body).object();
            const QString podStatus = pod.value("status").toString();
            if (reply.status == 200 && (podStatus == QLatin1String("ERROR") || podStatus == QLatin1String("TERMINATED") || podStatus == QLatin1String("EXITED"))) {
                const Result<QJsonObject> why = failure(QStringLiteral("provider_unreachable"), QStringLiteral("The pod stopped (RunPod says %1) before it was ready.").arg(podStatus),
                                                        QStringLiteral("The image may not start on that GPU (CUDA version). Try another GPU."));
                if (podStatus == QLatin1String("TERMINATED")) {
                    ended(state(), QStringLiteral("lost"));
                    return finish(done, why);
                }
                // An ERROR or EXITED pod still exists (and may bill): end it, never just forget it.
                return stop([this, done, why](const Result<QJsonObject> &ended) { finish(done, ended ? why : ended); }, QStringLiteral("lost"));
            }
            if (reply.status != 200 || podStatus != QLatin1String("RUNNING")) {
                emit progress(reply.status == 200 ? QStringLiteral("RunPod says the pod is %1.").arg(podStatus.toLower()) : QStringLiteral("Waiting for RunPod."));
                return again();
            }
            const QJsonObject direct = pod.value("ssh").toObject().value("direct").toObject();
            const QString host = direct.value("host").toString().trimmed(), user = direct.value("username").toString().trimmed();
            const int port = int(numberOf(direct.value("port"), 0));
            if (host.isEmpty() || port <= 0 || user.isEmpty()) {
                if (!portWait->total.isValid()) {
                    portWait->total.start();
                    portWait->since.start();
                    watchImagePull(podId, portWait);
                }
                const bool ceiling = portWait->total.elapsed() > m_options.imagePullCeilingMs;
                if (portWait->since.elapsed() <= m_options.sshDirectTimeoutMs && !ceiling) {
                    emit progress(portWait->last == RunPodPullStage::Pull ? QStringLiteral("The pod is still downloading its image; waiting for its public ssh port.")
                                                                         : QStringLiteral("The pod runs; waiting for its public ssh port."));
                    return again();
                }
                m_pullLog.reset();
                // It does not come (some data centers have none), or the image takes too long there. The same data center would give the
                // same: end this pod and ask elsewhere.
                const bool pulling = portWait->last == RunPodPullStage::Pull;
                const qint64 seconds = portWait->total.elapsed() / 1000, quiet = portWait->since.elapsed() / 1000;
                const QString why = pulling && ceiling ? QStringLiteral("The image was still downloading after %1 min").arg((seconds + 30) / 60)
                                    : pulling          ? QStringLiteral("The image download made no progress for %1 s").arg(quiet)
                                    : portWait->last == RunPodPullStage::Container ? QStringLiteral("No public ssh port %1 s after the container started").arg(quiet)
                                                                                   : QStringLiteral("No public ssh port %1 s after the pod ran").arg(quiet);
                const QString where = pod.value("dataCenterId").toString().trimmed();
                const auto giveUpHere = [this, done, seconds, pulling, why] {
                    emit progress(why + QStringLiteral("; ending the pod."));
                    stop([this, done, seconds, pulling, why](const Result<QJsonObject> &ended) {
                        if (!ended)
                            return finish(done, ended);
                        if (pulling)
                            return finish(done, failure(QStringLiteral("provider_unreachable"),
                                                        QStringLiteral("%1 on that machine, so the pod was ended after %2 s (about %3).").arg(why).arg(seconds).arg(moneyText(state().lastCostUsd)),
                                                        QStringLiteral("Try again: another machine may download it faster, or have it already.")));
                        finish(done, failure(QStringLiteral("provider_unreachable"),
                                             QStringLiteral("RunPod gave this pod no public ssh port, which Fugue needs (Community hosts and some data centers have none). The pod was ended after %1 s (about %2).")
                                                 .arg(seconds).arg(moneyText(state().lastCostUsd)),
                                             QStringLiteral("Use the Secure cloud, or another data center.")));
                    }, QStringLiteral("lost"));
                };
                // Only a start that chose no data center can move; an adopted pod (no candidates) is only ended.
                if (!m_settings.dataCenter.isEmpty() || where.isEmpty() || attempt->candidates.isEmpty() || attempt->pods >= kMaxPodsPerStart)
                    return giveUpHere();
                emit progress(QStringLiteral("%1 in %2; ending that pod and trying another data center.").arg(why, where));
                stop([this, attempt, where](const Result<QJsonObject> &ended) {
                    if (!ended)
                        return finish(attempt->done, ended);
                    attempt->badDataCenters << where;
                    attempt->nonce = hexKey().left(12); // a new pod, a new key pair and name
                    attempt->name = QStringLiteral("fugue-helper-%1-%2").arg(runPodSlug(m_instance.name), attempt->nonce);
                    attempt->createdId.clear();
                    const auto again = [this, attempt] { beginCreate(attempt); };
                    if (attempt->catalog)
                        return again();
                    dataCenters([this, attempt, again](const Result<QList<RunPodDataCenter>> &list) {
                        if (!list)
                            return giveUp(attempt, failure(QStringLiteral("provider_unreachable"),
                                                           QStringLiteral("RunPod gave the pod no public ssh port, and the data centers could not be listed to try another (%1). The pod was ended.")
                                                               .arg(list.errors().value(0).message),
                                                           QStringLiteral("Use the Secure cloud, or another data center.")));
                        attempt->catalog = list.value();
                        again();
                    });
                }, QStringLiteral("lost"));
                return;
            }
            m_pullLog.reset();
            provision(podId, attempt, user, host, port, done, clock);
        });
    };
    // The callbacks hold the step weakly (it would own itself); m_waitStep holds it until the wait ends.
    QTimer::singleShot(0, this, [step] { (*step)(); });
    m_waitStep = step;
    beat(); // this process is the one starting the pod: if it goes, the next reap() ends the pod
    m_beat.start(m_options.heartbeatMs);
}

// Reads the starting pod's log while its port is waited for: each image pull or container line restarts the port timeout.
void RunPod::watchImagePull(const QString &podId, std::shared_ptr<PortWait> wait) {
    RunPodLog::Options options;
    options.apiBase = apiBase();
    options.apiKey = [this] { return apiKey(); };
    options.tail = 20; // the pod has just run: its log is the pull so far
    m_pullLog = std::make_unique<RunPodLog>(options, m_options.logTransport);
    connect(m_pullLog.get(), &RunPodLog::line, this, [wait](const RunPodLogLine &line) {
        const RunPodPullStage stage = runPodPullStage(line);
        if (stage == RunPodPullStage::None)
            return;
        wait->last = stage;
        wait->since.restart();
    });
    m_pullLog->start(podId);
}

void RunPod::startWorker(std::function<void()> work) {
    QThread *worker = QThread::create(std::move(work));
    m_workers << worker;
    connect(worker, &QThread::finished, this, [this, worker] {
        m_workers.removeOne(worker);
        worker->deleteLater();
    });
    worker->start();
}

// Before a pod is rented: OpenSSH is here, and a prebuilt helper of this build exists. Either one missing refuses the start, spending nothing.
void RunPod::preflight(std::shared_ptr<Attempt> attempt, std::function<void(const Result<QJsonObject> &)> next) {
    if (QStandardPaths::findExecutable(sshProgram()).isEmpty() || QStandardPaths::findExecutable(keygenProgram()).isEmpty())
        return next(failure(QStringLiteral("usage"), QStringLiteral("RunPod needs OpenSSH (ssh and ssh-keygen) on this computer."), QStringLiteral("Install it and start again. Nothing was rented.")));
    emit progress(QStringLiteral("Checking that a prebuilt Fugue helper of this build exists."));
    const auto cancel = m_cancel;
    const auto source = m_options.helperSource;
    startWorker([this, attempt, next, cancel, source] {
        const Result<SignedRelease> found = source ? source()
                                                   : fetchHelperUpdateSource(thisFugueReleaseTag(), thisFugueEnginePins(), releasePublicKeyPem(), [cancel] { return cancel->load(); });
        QMetaObject::invokeMethod(this, [this, attempt, next, found] {
            if (!found)
                return next(failure(QStringLiteral("usage"),
                                    QStringLiteral("No prebuilt Fugue helper of this build exists yet, and a pod needs one. Use a release build, or wait for helper-main."),
                                    found.errors().first().message));
            attempt->source = found.value();
            next(Result<QJsonObject>(QJsonObject()));
        }, Qt::QueuedConnection);
    });
}

// The pod runs with a public ssh port: bootstrap it over ssh (the watchdog, the folders), install Fugue's helper there, and call it ready.
// A failed step ends the pod (it bills while it is not useful). The ssh work blocks, so it is one worker thread; its progress and its end come
// back to this thread.
void RunPod::provision(const QString &podId, std::shared_ptr<Attempt> attempt, const QString &user, const QString &host, int port, Done done, std::shared_ptr<QElapsedTimer> clock) {
    const auto endPod = [this, done](const Result<QJsonObject> &why) {
        emit progress(why.errors().isEmpty() ? QStringLiteral("The pod is not usable; ending it.") : why.errors().first().message);
        stop([this, done, why](const Result<QJsonObject> &ended) { finish(done, ended ? why : ended); }, QStringLiteral("lost"));
    };
    emit progress(QStringLiteral("The pod runs; ssh at %1:%2.").arg(host).arg(port));
    update([&](RunPodState &st) {
        if (st.podId != podId)
            return false;
        st.transport = QStringLiteral("ssh");
        st.sshHost = host;
        st.sshPort = port;
        st.sshUser = user;
        return true;
    });
    const RunPodState snapshot = state();
    if (snapshot.podId != podId || !snapshot.active())
        return finish(done, failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before it was ready.")));
    const SshHost first = runPodSshHostOf(m_instance.name, snapshot, m_options.keysRoot, true);
    if (first.destination.isEmpty())
        return endPod(failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod's ssh address for the pod (%1@%2:%3) is not one Fugue can use, so the pod was ended.").arg(user, host).arg(port)));
    QFile watchScript(QStringLiteral(":/fugue/pod/runpod_pod_watch.sh"));
    if (!watchScript.open(QIODevice::ReadOnly))
        return endPod(failure(QStringLiteral("internal"), QStringLiteral("Fugue's own pod watchdog script is missing, so the pod was ended.")));
    const QByteArray watchBytes = watchScript.readAll();
    const RunPodLayout layout = runPodLayout(snapshot.layout == QLatin1String("volume"), m_options.workspace, m_options.home);
    const qint64 deadline = snapshot.budgetUsd > 0 && snapshot.pricePerHour > 0 ? snapshot.startedAt.toSecsSinceEpoch() + qint64(snapshot.budgetUsd / snapshot.pricePerHour * 3600) : 0;
    const QString script = bootstrapScript(layout, m_options.home, snapshot.idleMinutes * 60, deadline, std::max(60, m_options.readyTimeoutMs / 1000)); // the install that follows has no session yet: the idle clock waits for it

    auto stopFlag = std::make_shared<std::atomic<bool>>(false);
    m_provisionStop = stopFlag;
    const auto cancel = m_cancel;
    const int limit = m_options.readyTimeoutMs;
    const std::function<bool()> cancelled = [cancel, stopFlag, clock, limit] { return cancel->load() || stopFlag->load() || clock->elapsed() > limit; };
    const Options options = m_options;
    const QString name = m_instance.name;
    const auto say = [this, cancel](const QString &line) {
        if (!cancel->load())
            QMetaObject::invokeMethod(this, [this, line] { emit progress(line); }, Qt::QueuedConnection);
    };
    // A download's one line, rewritten as it goes (the log view replaces the last such line instead of adding one per second).
    const auto sayInPlace = [this, cancel](const QString &line) {
        if (!cancel->load())
            QMetaObject::invokeMethod(this, [this, line] { emit progressInPlace(line); }, Qt::QueuedConnection);
    };
    const std::shared_ptr<HostAddon> podAddon = addonOf(podId); // read here: the worker must not read m_instance
    startWorker([=, this] {
        struct Outcome {
            Errors errors;
            QString watch, helperBuild, helperEngine;
            QList<PairStep> addonSteps; // the ONNX CUDA add-on's, to run in the background once the pod is Ready
            PairOutcome addonSeed;
            SshHost addonHost;
        } out;
        const auto fail = [&out](const QString &message, const QString &hint = {}) { out.errors << makeError(QStringLiteral("provider_unreachable"), message, hint); };
        const auto shellFor = [&](const SshHost &target) -> std::unique_ptr<RemoteShell> {
            return options.shell ? options.shell(target, cancelled) : std::make_unique<SshShell>(target, cancelled);
        };
        QString helper;
        [&] {
            // 1. The bootstrap: the first connect. sshd may lag behind ssh.direct, so a refused connection is tried again for a while.
            const std::unique_ptr<RemoteShell> shell = shellFor(first);
            QElapsedTimer tries;
            tries.start();
            for (;;) {
                const RemoteResult result = shell->run(script, watchBytes, [&](const QString &line) {
                    static const QString prefix = QStringLiteral("fugue-pod: ");
                    if (!line.startsWith(prefix))
                        return;
                    const QString item = line.mid(prefix.size()).trimmed();
                    if (item.startsWith(QLatin1String("watch=")))
                        out.watch = item.mid(6);
                    else if (item.startsWith(QLatin1String("helper=")))
                        helper = item.mid(7);
                });
                if (result.exitCode == 0)
                    break;
                const QString detail = result.err.simplified().right(300);
                if (cancelled() || result.exitCode != 255 || tries.elapsed() > options.bootstrapTimeoutMs) {
                    fail(QStringLiteral("Fugue could not set up the pod over ssh (%1).").arg(detail.isEmpty() ? QStringLiteral("exit %1").arg(result.exitCode) : detail),
                         QStringLiteral("The pod's sshd may not have started. Try again."));
                    return;
                }
                say(QStringLiteral("Waiting for the pod's ssh server."));
                for (int slept = 0; slept < options.bootstrapRetryMs && !cancelled(); slept += 50)
                    QThread::msleep(50);
            }
            if (cancelled())
                return;
            say(out.watch == QLatin1String("ok") ? QStringLiteral("The pod's watchdog runs: it ends the pod when no Fugue is connected.")
                                                 : QStringLiteral("RunPod gave this pod no key, so it cannot end itself."));
            // 2. The helper. Pairing's release plan: nothing for a current helper on the volume, an upgrade for another build, else an install.
            if (!attempt->source) {
                const Result<SignedRelease> fetched = options.helperSource ? options.helperSource()
                                                                          : fetchHelperUpdateSource(thisFugueReleaseTag(), thisFugueEnginePins(), releasePublicKeyPem(), cancelled);
                if (!fetched) {
                    fail(QStringLiteral("No prebuilt Fugue helper of this build exists yet, and the pod needs one."), fetched.errors().first().message);
                    return;
                }
                attempt->source = fetched.value();
            }
            say(helper == QLatin1String("present") ? QStringLiteral("Fugue's helper is already on the pod; checking its build.")
                                                   : QStringLiteral("Installing Fugue's helper on the pod (about 630 MB, then the ONNX CUDA add-on, about 1.1 GB)..."));
            const SshHost later = runPodSshHostOf(name, snapshot, options.keysRoot, false);
            const std::unique_ptr<RemoteShell> installShell = shellFor(later);
            PairCallbacks callbacks;
            callbacks.stepStarted = [say](int, const PairStep &step) { say(step.title); };
            callbacks.progress = sayInPlace;
            callbacks.cancelled = cancelled;
            const auto describe = [&](const ProviderInstance &) -> Result<Description> {
                const Result<Description> described = options.describe ? options.describe(later) : describeOnPod(this, name, later, cancelled, true);
                if (described) {
                    out.helperBuild = described.value().helperVersion;
                    out.helperEngine = engineOf(described.value());
                }
                return described;
            };
            const PairOutcome installed = options.install
                                              ? options.install(podId, podInstallOptions(snapshot, *attempt->source), *installShell, describe, callbacks)
                                              : runPodInstall(podId, podInstallOptions(snapshot, *attempt->source), *installShell, describe, thisFugueEnginePins(), callbacks);
            if (installed.ok && !installed.deferred.isEmpty()) {
                // The ONNX CUDA add-on does not hold the start: the pod is Ready when the helper answers, and the add-on installs afterwards in
                // the background (below, once the start is saved), under its own cap and not under the ready limit.
                out.addonSteps = installed.deferred;
                out.addonSeed = installed;
                out.addonHost = later;
            } else if (installed.ok) {
                noteAddonDecision(*podAddon, installed.onnxAddon); // installed already, or why it cannot be here
            }
            if (!installed.ok)
                out.errors = installed.errors.isEmpty() ? Errors{makeError(QStringLiteral("setup_failed"), QStringLiteral("The helper could not be installed on the pod."))} : installed.errors; else {
                // The install ran over plain ssh, which the watchdog cannot see: tell it the start is done so its grace ends now. Best effort.
                const RemoteResult marked = installShell->run(QStringLiteral("touch %1").arg(fugue::shellQuote(m_options.home + QStringLiteral("/.fugue-pod/ready"))), {}, [](const QString &) {});
                if (marked.exitCode != 0)
                    say(QStringLiteral("The pod's watchdog could not be told the helper is ready; its start grace runs out by itself."));
            }
        }();
        const bool timedOut = clock->elapsed() > limit;
        QMetaObject::invokeMethod(this, [=, this] {
            const RunPodState current = state();
            if (current.podId != podId || !current.active())
                return finish(done, failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before it was ready.")));
            if (timedOut && !out.errors.isEmpty())
                return endPod(failure(QStringLiteral("provider_unreachable"), QStringLiteral("The pod did not become ready in %1 minutes, so it was ended.").arg(limit / 60000),
                                      QStringLiteral("The helper download may be slow. Try again.")));
            if (!out.errors.isEmpty()) {
                const Error &first = out.errors.first();
                return endPod(failure(first.code.isEmpty() ? QStringLiteral("provider_unreachable") : first.code,
                                      first.message + QStringLiteral(" The pod was ended so it does not bill for nothing."), first.hint));
            }
            const bool saved = update([&](RunPodState &st) {
                if (st.podId != podId)
                    return false;
                st.state = QStringLiteral("ready");
                st.watch = out.watch;
                st.helperBuild = out.helperBuild;
                st.helperEngine = out.helperEngine;
                st.addon = out.addonSteps.isEmpty() ? recordedAddonWord(*podAddon) : QString(); // one that installs next is recorded when it is over
                st.addonNote = st.addon.isEmpty() ? QString() : podAddon->reason();
                st.lastActivity = now();
                return true;
            });
            if (!saved)
                return endPod(failure(QStringLiteral("permission_denied"), QStringLiteral("The pod's state could not be saved, so the pod was ended."), stateProblem()));
            if (!out.addonSteps.isEmpty())
                installAddonInBackground(podId, out.addonSteps, out.addonSeed, out.addonHost, say, sayInPlace, cancel, stopFlag);
            emit progress(out.helperBuild.isEmpty() ? QStringLiteral("The helper answers. Ready.") : QStringLiteral("Helper %1 answers. Ready.").arg(out.helperBuild));
            // A create that was sent twice, or whose answer was lost, may have made another pod: end every other one of this start's name.
            sweep(podId, [this, done](bool) { finish(done, Result<QJsonObject>(status())); });
        }, Qt::QueuedConnection);
    });
}

// The ONNX CUDA add-on, after the pod is Ready (#997): its own worker, its own hard cap (PairOptions::addonMaxSeconds), cancelled by the pod's end
// or this object's end and by nothing else. m_addon says where it stands (progress while it goes, why it failed) to the providers list and to a
// run that needs it. A pod that is ended meanwhile stops it: ended() sets `stop`.
void RunPod::installAddonInBackground(const QString &podId, const QList<PairStep> &deferred, const PairOutcome &seed, const SshHost &host,
                                      const std::function<void(const QString &)> &say, const std::function<void(const QString &)> &sayInPlace,
                                      const std::shared_ptr<std::atomic<bool>> &cancel, const std::shared_ptr<std::atomic<bool>> &stop) {
    AddonInstallJob job;
    job.steps = deferred;
    for (PairStep &step : job.steps) // a pod has no update to run again: its retries are these
        step.failNote = QStringLiteral("ONNX ops run on the pod's processor until it is installed; a run that needs it offers it again, and `fugue runpod start` tries again");
    job.seed = seed;
    job.host = host;
    job.shell = m_options.shell;
    job.cancelled = [cancel, stop] { return cancel->load() || stop->load(); };
    job.say = say;
    job.sayInPlace = sayInPlace;
    // From any thread (a run's yes to the offer retries from the run's): the worker is made on this object's thread, and only if it still lives.
    const QPointer<RunPod> self(this);
    const std::shared_ptr<HostAddon> podAddon = addonOf(podId); // read here: the worker must not read m_instance
    startAddonInstall(podAddon, job, [self, podId, podAddon](std::function<void()> work) {
        if (!self)
            return;
        QMetaObject::invokeMethod(self.data(), [self, podId, podAddon, work = std::move(work)] {
            if (!self)
                return;
            // Read here, on this object's thread.
            const QString statePath = self->m_options.statePath, instance = self->m_instance.name;
            const Clock clock = self->m_options.clock;
            const int waitMs = self->m_options.addonLockWaitMs;
            self->startWorker([self, work, podId, podAddon, statePath, instance, clock, waitMs] {
                // One install on a pod at a time on this computer: the window's and a `fugue runpod start` must not unpack into the same folder.
                // A short try (addonLockWaitMs): another process's look never takes it (PairHostLock::heldByAnyone), but an older Fugue's did, for an instant.
                bool recorded = false;
                QString gaveWay; // why this one did not install: the log's line
                {
                    const PairHostLock lock(addonLock(podId), waitMs);
                    if (lock.locked()) {
                        // The helper's lock too (runPodInstall's, one try): an update of the pod's helper must not switch it under this install.
                        // That update installs the add-on for its new helper after the switch, so this one gives way at once and records nothing.
                        const PairHostLock helper(helperLock(podId));
                        if (!helper.locked() && PairHostLock::holder(helperLock(podId)) == QCoreApplication::applicationPid()) {
                            podAddon->cancelExpected(); // this process's own update: it installs the add-on next
                        } else if (!helper.locked()) {
                            podAddon->expectedElsewhere(); // another Fugue's update: its add-on install is waited for, as an install of its own is
                            gaveWay = QStringLiteral("Another Fugue on this computer is updating the pod's helper; the ONNX CUDA add-on waits for it (that update installs it after).");
                        } else {
                            work();
                            // Where it ended is recorded before the lock goes, so a process that sees the lock free (a window's look, a later
                            // `fugue run`) reads this install's verdict, never the record of before it; the idle clock starts now, with it.
                            recorded = recordAddonOf(statePath, instance, podId, *podAddon, utcNow(clock));
                        }
                    } else {
                        // Another Fugue installs it: Installing there, never Idle (Idle lets a waiting run go to a pod whose add-on is half
                        // unpacked) nor Failed (a retry would download it again). A look at the record ends it once that lock is free.
                        podAddon->expectedElsewhere();
                        gaveWay = QStringLiteral("Another Fugue on this computer is installing the ONNX CUDA add-on on this pod; this one goes by what that install records.");
                    }
                }
                if (self)
                    QMetaObject::invokeMethod(self.data(), [self, gaveWay, recorded] {
                        if (!self)
                            return;
                        if (recorded)
                            emit self->changed();
                        if (!gaveWay.isEmpty())
                            emit self->progress(gaveWay);
                        emit self->addonSettled();
                    }, Qt::QueuedConnection);
            });
        }, Qt::QueuedConnection);
    });
}

void RunPod::recordAddon(const QString &podId) {
    if (recordAddonOf(m_options.statePath, m_instance.name, podId, *addon()))
        emit changed();
}

void RunPod::installAddon(Done done) { lookForAddon(std::move(done), false); }

void RunPod::lookForAddon(Done done, bool retrying) {
    const RunPodState s = state();
    const std::shared_ptr<HostAddon> podAddon = addon();
    // A retry's add-on is Installing since the yes: a look that ends here with no install says why, so the run that asked does not wait on it.
    const auto end = [this, done, retrying, podAddon](const Result<QJsonObject> &result) {
        if (retrying && !result)
            podAddon->install([why = result.errors().first().message](const std::function<void(const QString &)> &) { return why; });
        done(result);
    };
    if (s.state != QLatin1String("ready"))
        return QTimer::singleShot(0, this, [this, end] {
            end(failure(QStringLiteral("usage"), QStringLiteral("%1 has no ready pod to put the ONNX CUDA add-on on.").arg(m_instance.name), QStringLiteral("Start one with `fugue runpod start`.")));
        });
    if (s.transport != QLatin1String("ssh")) // an older Fugue's pod: Fugue cannot reach it to put the add-on on
        return QTimer::singleShot(0, this, [this, end, s] {
            emit progress(QStringLiteral("Pod %1 was started by an older Fugue that does not reach it over ssh, so the ONNX CUDA add-on is not put on it: its ONNX steps run on "
                                         "the processor (device cuda fails). A pod started by this Fugue gets the add-on.").arg(s.podId));
            addon()->cancelExpected(); // a retry's: nothing installs
            end(Result<QJsonObject>(status()));
        });
    podAddon->follow(s.podId); // the add-on looked at is this pod's
    if (!retrying && podAddon->state() == HostAddon::State::Installing)
        return QTimer::singleShot(0, this, [this, done] { done(Result<QJsonObject>(status())); });
    const SshHost target = runPodSshHostOf(m_instance.name, s, m_options.keysRoot, false);
    if (target.destination.isEmpty() || !QFileInfo::exists(target.identityFile))
        return QTimer::singleShot(0, this, [this, end, s] {
            end(failure(QStringLiteral("provider_unreachable"), QStringLiteral("Fugue has no ssh key for pod %1, so it cannot put the ONNX CUDA add-on on it.").arg(s.podId),
                        QStringLiteral("Stop the pod and start another: a start installs the add-on.")));
        });
    emit progress(QStringLiteral("Looking for the ONNX CUDA add-on on pod %1.").arg(s.podId));
    touch(); // the idle stop never ends the pod under its own look
    const auto cancel = m_cancel;
    const auto stop = m_provisionStop;
    const Options options = m_options;
    const QString name = m_instance.name;
    startWorker([=, this] {
        PairOutcome planned;
        [&] {
            const std::function<bool()> cancelled = [cancel, stop] { return cancel->load() || stop->load(); };
            // The add-on is planned from this Fugue's release, so the helper on the pod must be of it: a newer or older Fugue never swaps the
            // add-on under a helper it does not belong to. That helper is updated first (the window's updateHelper installs the add-on after).
            const Result<Description> described = options.describe ? options.describe(target) : describeOnPod(this, name, target, cancelled, false);
            if (!described) {
                planned.errors << described.errors();
                return;
            }
            // The engine pins are what tells builds apart (helper versions are shared by dev builds). describe reports no ONNX Runtime or
            // add-on version, so the pins stand for the whole build: the release whose add-on this Fugue would install.
            const Description &helper = described.value();
            if (!updatedBuildProblems(name, helper, thisFugueEnginePins()).isEmpty()) {
                const EnginePins ours = thisFugueEnginePins();
                planned.errors << makeError(QStringLiteral("usage"),
                                            QStringLiteral("Its helper was built from engine %1 with ggml %2, and this Fugue from %3 with %4: the add-on must match the helper's build.")
                                                .arg(helper.engineFork.isEmpty() ? QStringLiteral("(none)") : helper.engineFork.left(7),
                                                     helper.engineGgml.isEmpty() ? QStringLiteral("(none)") : helper.engineGgml.left(7), ours.fork.left(7), ours.ggml.left(7)),
                                            QStringLiteral("Install the add-on from the Fugue of the helper's build, or stop the pod and start another with this Fugue (`fugue runpod stop`, then `fugue runpod start`)."));
                return;
            }
            const Result<SignedRelease> source = options.helperSource ? options.helperSource()
                                                                      : fetchHelperUpdateSource(thisFugueReleaseTag(), thisFugueEnginePins(), releasePublicKeyPem(), cancelled);
            if (!source) {
                planned.errors << makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Fugue could not read this build's release, which says which add-on the pod needs."),
                                            source.errors().first().message);
                return;
            }
            const std::unique_ptr<RemoteShell> shell = options.shell ? options.shell(target, cancelled) : std::make_unique<SshShell>(target, cancelled);
            const PairOptions plan = podInstallOptions(s, source.value());
            planned = options.addonPlan ? options.addonPlan(plan, *shell) : planPodAddon(plan, *shell);
        }();
        QMetaObject::invokeMethod(this, [=, this] {
            const RunPodState current = state();
            if (current.podId != s.podId || current.state != QLatin1String("ready"))
                return done(failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before its add-on was looked at."))); // its end reset the add-on
            if (!planned.ok) {
                const Error first = planned.errors.isEmpty() ? makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Fugue could not read the pod.")) : planned.errors.first();
                return end(failure(first.code.isEmpty() ? QStringLiteral("provider_unreachable") : first.code,
                                   QStringLiteral("The ONNX CUDA add-on could not be looked at on pod %1: %2 The pod is still running.").arg(s.podId, first.message), first.hint));
            }
            if (!planned.deferred.isEmpty()) {
                const QPointer<RunPod> self(this);
                const auto say = [self](const QString &line) {
                    if (self)
                        QMetaObject::invokeMethod(self.data(), [self, line] { if (self) emit self->progress(line); }, Qt::QueuedConnection);
                };
                const auto sayInPlace = [self](const QString &line) {
                    if (self)
                        QMetaObject::invokeMethod(self.data(), [self, line] { if (self) emit self->progressInPlace(line); }, Qt::QueuedConnection);
                };
                installAddonInBackground(s.podId, planned.deferred, planned, target, say, sayInPlace, m_cancel, m_provisionStop);
            } else if (retrying || addon()->state() != HostAddon::State::Installing) {
                addonOf(s.podId)->reset();
                noteAddonDecision(*addon(), planned.onnxAddon);
                recordAddon(s.podId);
                if (const QString text = onnxAddonStatusText(planned.onnxAddon); !text.isEmpty())
                    emit progress(text + QLatin1Char('.'));
            }
            done(Result<QJsonObject>(status()));
        }, Qt::QueuedConnection);
    });
}

// Removes the key folder of every pod this Fugue no longer records (an instance's pod, or the nonce of a start in progress).
void RunPod::pruneKeyFolders() {
    QSet<QString> keep;
    const QJsonObject all = readAll(m_options.statePath);
    if (all.isEmpty() || !fileProblem(m_options.statePath).isEmpty())
        return; // a state that does not read records nothing: that is no reason to remove every key folder
    for (auto it = all.begin(); it != all.end(); ++it)
        for (const char *field : {"pod_id", "nonce"})
            keep.insert(it.value().toObject().value(QLatin1String(field)).toString());
    const QDir root(m_options.keysRoot);
    for (const QString &name : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        if (!keep.contains(name))
            QDir(root.filePath(name)).removeRecursively();
}

// --- stop ----------------------------------------------------------------------------

void RunPod::ended(const RunPodState &old, const QString &reason) {
    RunPodState s = old;
    const double cost = costOf(old);
    RunPodSecrets(m_options.secretsPath).clearPodKey(old.podId); // a pod an older Fugue started
    m_provisionStop->store(true);                                // an install that is still going on it stops
    addon()->follow(QString());                                  // the next pod starts with no add-on
    addon()->reset();
    s.state = QStringLiteral("stopped");
    s.podId.clear();
    s.addon.clear();
    s.addonNote.clear();
    s.endedAt = now();
    s.endReason = reason;
    s.lastCostUsd = cost;
    save(s);
    if (validPodId(old.podId))
        QDir(m_options.keysRoot + QLatin1Char('/') + old.podId).removeRecursively();
    pruneKeyFolders();
}

void RunPod::stop(Done done, const QString &reason) {
    const RunPodState s = state();
    if (s.podId.isEmpty() || !s.active())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QJsonObject>(status())); });
    if (apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(keyMissing()); });
    const bool wasBusy = m_busy;
    m_busy = true;
    emit progress(s.volumeId.isEmpty() ? QStringLiteral("Ending pod %1.").arg(s.podId) : QStringLiteral("Ending pod %1 (the volume is kept).").arg(s.podId));
    const auto notEnded = [this, s](const QString &why) {
        return failure(QStringLiteral("provider_unreachable"), QStringLiteral("Pod %1 was NOT ended (%2). It may still be billing; it stays recorded here.").arg(s.podId, why),
                       QStringLiteral("Try again, or end it in the RunPod console (runpod.io/console/pods)."));
    };
    api("POST", QStringLiteral("/pods/") + s.podId + QStringLiteral("/action"), compactJson(QJsonObject{{"action", "terminate"}}), [this, s, done, reason, wasBusy, notEnded](const RunPodReply &reply) {
        const auto detail = [&reply] { return reply.status ? QStringLiteral("HTTP %1: %2").arg(reply.status).arg(detailOf(reply)) : detailOf(reply); };
        // 404 on the key that made the pod: it is gone. 409: not a state it can be ended from; look before believing it.
        if (reply.status == 200 || reply.status == 202 || reply.status == 204 || reply.status == 404) {
            m_busy = wasBusy;
            ended(s, reason);
            return done(Result<QJsonObject>(status()));
        }
        if (reply.status == 409) {
            return api("GET", QStringLiteral("/pods/") + s.podId, {}, [this, s, done, reason, wasBusy, notEnded](const RunPodReply &look) {
                m_busy = wasBusy;
                const QString podStatus = QJsonDocument::fromJson(look.body).object().value("status").toString();
                if (look.status == 404 || (look.status == 200 && podStatus == QLatin1String("TERMINATED"))) {
                    ended(s, reason);
                    return done(Result<QJsonObject>(status()));
                }
                done(notEnded(QStringLiteral("RunPod says %1 and will not end it from there").arg(podStatus.isEmpty() ? QStringLiteral("HTTP %1").arg(look.status) : podStatus)));
            });
        }
        m_busy = wasBusy;
        done(notEnded(detail()));
    });
}

void RunPod::terminate(Done done) { stop(std::move(done), QStringLiteral("terminated")); }

void RunPod::terminateId(const QString &podId, Done done) {
    if (!validPodId(podId))
        return QTimer::singleShot(0, this, [this, done] { done(failure(QStringLiteral("usage"), QStringLiteral("That is not a pod id."))); });
    if (state().podId == podId)
        return terminate(std::move(done));
    api("POST", QStringLiteral("/pods/") + podId + QStringLiteral("/action"), compactJson(QJsonObject{{"action", "terminate"}}), [this, podId, done](const RunPodReply &reply) {
        if (reply.status == 200 || reply.status == 202 || reply.status == 204 || reply.status == 404)
            return done(Result<QJsonObject>(QJsonObject{{"pod_id", podId}, {"ended", true}}));
        done(failure(QStringLiteral("provider_unreachable"), QStringLiteral("Pod %1 was NOT ended (HTTP %2: %3).").arg(podId).arg(reply.status).arg(detailOf(reply))));
    });
}

void RunPod::strays(Done done) {
    if (apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(keyMissing()); });
    listPods([this, done](const QString &error, const QJsonArray &pods) {
        if (!error.isEmpty())
            return done(failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod did not list the pods (%1).").arg(error)));
        const QString prefix = QStringLiteral("fugue-helper-%1-").arg(runPodSlug(m_instance.name));
        QSet<QString> recorded; // a pod any instance records is not a stray
        const QJsonObject all = readAll(m_options.statePath);
        for (auto it = all.begin(); it != all.end(); ++it)
            recorded.insert(it.value().toObject().value("pod_id").toString());
        QJsonArray found;
        for (const QJsonValue &item : pods) {
            const QJsonObject pod = item.toObject();
            if (pod.value("name").toString().startsWith(prefix) && !recorded.contains(pod.value("id").toString()) && pod.value("status").toString() != QLatin1String("TERMINATED"))
                found.append(QJsonObject{{"id", pod.value("id")}, {"name", pod.value("name")}, {"status", pod.value("status")}});
        }
        done(Result<QJsonObject>(QJsonObject{{"pods", found}}));
    });
}

void RunPod::refresh(Done done) {
    const RunPodState s = state();
    if (!s.active() || apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QJsonObject>(status())); });
    api("GET", QStringLiteral("/pods/") + s.podId, {}, [this, s, done](const RunPodReply &reply) {
        const QString podStatus = QJsonDocument::fromJson(reply.body).object().value("status").toString();
        if (reply.status == 404 || (reply.status == 200 && podStatus == QLatin1String("TERMINATED")))
            ended(s, QStringLiteral("lost"));
        else if (reply.status == 200 && (podStatus == QLatin1String("EXITED") || podStatus == QLatin1String("ERROR")))
            return stop([done](const Result<QJsonObject> &result) { done(result); }, QStringLiteral("lost")); // it still exists: end it, never forget it
        // RunPod may give a pod another ssh address or port (a restart on the same host): the next session reads the new one.
        const QJsonObject direct = QJsonDocument::fromJson(reply.body).object().value("ssh").toObject().value("direct").toObject();
        const QString host = direct.value("host").toString().trimmed();
        const int port = int(numberOf(direct.value("port"), 0));
        if (reply.status == 200 && s.state == QLatin1String("ready") && s.transport == QLatin1String("ssh") && !host.isEmpty() && port > 0 && (host != s.sshHost || port != s.sshPort))
            update([&](RunPodState &st) {
                if (st.podId != s.podId)
                    return false;
                st.sshHost = host;
                st.sshPort = port;
                st.watch = QStringLiteral("moved"); // another address usually means a restarted container: its disk, and the watchdog on it, are gone
                return true;
            });
        done(Result<QJsonObject>(this->status()));
    });
}

void RunPod::updateHelper(const std::function<bool()> &busy) {
    if (!busy)
        return;
    m_updateBusy = busy; // asked again when an add-on install is over (addonSettled)
    m_runsBusyNow->store(busy()); // the worker's view of the queue, read before the switch
    const RunPodState s = state();
    if (m_busy || m_updating || s.state != QLatin1String("ready") || s.transport != QLatin1String("ssh") || m_helperChecked.contains(s.podId) || m_runsBusyNow->load())
        return;
    // An add-on install on the pod (this process's or another's) holds it: nothing is looked at or fetched until it is over (addonSettled
    // asks again here for this process's; the tick, for another's).
    if (addon()->state() == HostAddon::State::Installing || PairHostLock::heldByAnyone(addonLock(s.podId), addonLockCapMs())) {
        m_updateWaits = true;
        return;
    }
    const SshHost target = runPodSshHostOf(m_instance.name, s, m_options.keysRoot, false);
    if (target.destination.isEmpty() || !QFileInfo::exists(target.identityFile))
        return;
    m_helperChecked.insert(s.podId);
    m_updateWaits = false; // the retry is taken
    m_updating = true;
    m_updateStarted = now();
    touch(); // the idle stop never ends the pod under its own update
    const auto cancel = m_cancel;
    const std::function<bool()> cancelled = [cancel] { return cancel->load(); };
    // A run that is queued meanwhile comes first, as for an ssh host's update (HostUpdates): nothing on the pod has changed until the switch.
    const auto busyNow = m_runsBusyNow;
    const auto switched = std::make_shared<std::atomic<bool>>(false);
    const auto yielded = std::make_shared<std::atomic<bool>>(false);
    const std::function<bool()> stepCancelled = [cancelled, busyNow, switched, yielded] {
        if (cancelled())
            return true;
        if (!switched->load() && busyNow->load()) {
            yielded->store(true);
            return true;
        }
        return false;
    };
    const Options options = m_options;
    const QString name = m_instance.name;
    const QString podId = s.podId;
    startWorker([=, this] {
        QString note, build, engine;
        bool ok = false, updated = false, held = false;
        PairOutcome updatedOutcome;
        [&] {
            // The first look leaves the session as it is (a job may be using it); after the switch it is restarted, so the new program answers.
            const auto ask = [&](bool restart) {
                return options.describe ? options.describe(target)
                                        : describeOnPod(this, name, target, cancelled, restart, QStringLiteral("%1's helper was just updated, so its session was restarted.").arg(name));
            };
            const Result<Description> described = ask(false);
            if (!described)
                return;
            if (updatedBuildProblems(name, described.value(), thisFugueEnginePins()).isEmpty()) {
                build = described.value().helperVersion;
                engine = engineOf(described.value());
                ok = true;
                return;
            }
            const Result<SignedRelease> source = options.helperSource ? options.helperSource()
                                                                      : fetchHelperUpdateSource(thisFugueReleaseTag(), thisFugueEnginePins(), releasePublicKeyPem(), cancelled);
            if (!source) {
                note = QStringLiteral("The pod's helper is another build than this Fugue's, and no prebuilt helper of this build exists yet.");
                return;
            }
            const std::unique_ptr<RemoteShell> shell = options.shell ? options.shell(target, cancelled) : std::make_unique<SshShell>(target, cancelled);
            PairCallbacks callbacks;
            callbacks.cancelled = stepCancelled;
            callbacks.stepStarted = [switched](int index, const PairStep &step) {
                if (index >= 0 && step.title.startsWith(QLatin1String("Switch to the new program")))
                    switched->store(true);
            };
            const auto verify = [&](const ProviderInstance &) -> Result<Description> {
                const Result<Description> again = ask(true);
                if (again) {
                    build = again.value().helperVersion;
                    engine = engineOf(again.value());
                }
                // The old helper's add-on verdict goes now, while the install still holds the helper lock: a process that sees the lock
                // free (the CLI's waitForAddon) never reads it as the new helper's. A check that fails puts the old helper back: it stays.
                if (again && updatedBuildProblems(name, again.value(), thisFugueEnginePins()).isEmpty())
                    updateRecord(options.statePath, name, [&](RunPodState &st) {
                        if (st.podId != podId || (st.addon.isEmpty() && st.addonNote.isEmpty()))
                            return false;
                        st.addon.clear();
                        st.addonNote.clear();
                        return true;
                    });
                return again;
            };
            const PairOptions plan = podInstallOptions(s, source.value());
            const PairOutcome outcome = options.install ? options.install(podId, plan, *shell, verify, callbacks) : runPodInstall(podId, plan, *shell, verify, thisFugueEnginePins(), callbacks);
            ok = updated = outcome.ok;
            updatedOutcome = outcome;
            if (!ok && yielded->load())
                note = QStringLiteral("A run came first: the pod's helper is updated when none is going.");
            else if (!ok && !outcome.errors.isEmpty() && outcome.errors.first().code == QLatin1String("host_busy")) {
                yielded->store(true); // the add-on's install holds the pod (installAddonInBackground): looked at again later
                held = true;
                note = QStringLiteral("The ONNX CUDA add-on or the helper is being installed on the pod: its helper is updated after that.");
            } else if (!ok)
                note = QStringLiteral("Updating the pod's helper failed: %1").arg(outcome.errors.isEmpty() ? QStringLiteral("it did not answer as this build") : outcome.errors.first().message);
        }();
        QMetaObject::invokeMethod(this, [=, this] {
            m_updating = false;
            m_updateWaits = held;
            if (yielded->load())
                m_helperChecked.remove(podId); // looked at again when the queue is empty, or the install that held the pod is over
            if (!note.isEmpty())
                emit progress(note);
            if (ok) {
                update([&](RunPodState &st) {
                    // The add-on's verdict is the helper's that was there: one installed again here, or found to be of another engine build
                    // (another Fugue updated it; a record with no engine is not judged), drops it. The new one's is recorded below, or read
                    // at the next look.
                    const bool other = updated || (!st.helperEngine.isEmpty() && !engine.isEmpty() && st.helperEngine != engine);
                    if (st.podId != podId || (!other && (build.isEmpty() || st.helperBuild == build) && (engine.isEmpty() || st.helperEngine == engine)))
                        return false;
                    if (!build.isEmpty())
                        st.helperBuild = build;
                    if (!engine.isEmpty())
                        st.helperEngine = engine;
                    if (other) {
                        st.addon.clear();
                        st.addonNote.clear();
                    }
                    return true;
                });
            }
            if (updated) {
                emit progress(QStringLiteral("The pod's helper was updated to %1.").arg(build));
                // The new helper's add-on goes the way a start's does: in the background when the update deferred it, else as the plan found it.
                // Only while this pod is still the instance's ready pod: it may have been stopped or replaced while the update ran.
                const RunPodState current = state();
                if (current.podId != podId || current.state != QLatin1String("ready"))
                    return;
                addon()->reset();
                if (!updatedOutcome.deferred.isEmpty()) {
                    const QPointer<RunPod> self(this);
                    const auto say = [self](const QString &line) {
                        if (self)
                            QMetaObject::invokeMethod(self.data(), [self, line] { if (self) emit self->progress(line); }, Qt::QueuedConnection);
                    };
                    installAddonInBackground(podId, updatedOutcome.deferred, updatedOutcome, target, say, {}, m_cancel, m_provisionStop);
                } else {
                    noteAddonDecision(*addon(), updatedOutcome.onnxAddon);
                    recordAddon(podId);
                }
            }
        }, Qt::QueuedConnection);
    });
}

// This process's own helper update holds the pod only as long as its lock would: one stuck past that (a hung ssh step) no longer keeps
// the pod from its idle stop.
bool RunPod::updatingWithinCap() const { return m_updating && m_updateStarted.msecsTo(now()) < helperLockCapMs(); }

void RunPod::reap(std::function<void(const QString &)> done) {
    const RunPodState s = state();
    if (!s.nonce.isEmpty() && !m_busy) {
        // The intent of a start is kept until it is settled: end every pod of that name but the one adopted. A start that died while
        // creating (older than three minutes) is cleaned up the same way, and no longer holds the instance.
        const bool crashed = s.state == QLatin1String("creating");
        // A start tries each listed GPU for up to 120 s: only after that and a margin is it taken for dead.
        const qint64 patience = qint64(std::max<qsizetype>(1, m_settings.gpus.size())) * 120 + 30;
        if (!crashed || (s.startedAt.isValid() && s.startedAt.secsTo(now()) > patience))
            sweep(s.active() ? s.podId : QString(), [](bool) {}); // the sweep frees a creating state of the same nonce
    }
    if (!s.active())
        return QTimer::singleShot(0, this, [done] { done({}); });
    QString reason;
    if (s.budgetUsd > 0 && costOf(s) >= s.budgetUsd)
        reason = QStringLiteral("budget");
    else if (s.state == QLatin1String("starting")) {
        // Only the ready timeout: a pod that is still coming up is not idle.
        if (!m_busy && s.startedAt.isValid() && s.startedAt.msecsTo(now()) > m_options.readyTimeoutMs)
            reason = QStringLiteral("timeout"); // a start nobody is waiting for any more (its process is gone)
        else if (!m_busy && s.heartbeat.isValid() && s.heartbeat.msecsTo(now()) > m_options.ownerGoneMs && !processAlive(s.ownerPid))
            reason = QStringLiteral("abandoned"); // its starter stopped saying it lives, and is no longer a process: no reason to wait for the ready timeout
    } else if (s.state == QLatin1String("ready") && s.lastActivity.isValid() && s.lastActivity.secsTo(now()) >= qint64(s.idleMinutes) * 60 &&
               // An install under way is not idle: this process's (a helper update, an add-on), or another's on this computer (the add-on's
               // or the helper's lock, held by a live process for no longer than its cap: a dead or stuck holder's counts for nothing).
               !updatingWithinCap() && addon()->state() != HostAddon::State::Installing && !podAddonInstallingElsewhere(s.podId) &&
               !PairHostLock::heldByAnyone(helperLock(s.podId), helperLockCapMs())) {
        reason = QStringLiteral("idle");
    }
    if (reason.isEmpty())
        return QTimer::singleShot(0, this, [done] { done({}); });
    emit progress(reason == QLatin1String("budget") ? QStringLiteral("The session budget is spent; ending the pod.") : QStringLiteral("The pod is idle or never came up; ending it."));
    stop([done, reason](const Result<QJsonObject> &result) { done(result.ok() ? reason : QString()); }, reason);
}

// Ends every pod named after this instance's pending start, except `keepId`; the intent is cleared once the list was read and each was ended.
void RunPod::sweep(const QString &keepId, std::function<void(bool)> done) {
    const QString nonce = state().nonce;
    if (nonce.isEmpty() || apiKey().isEmpty())
        return QTimer::singleShot(0, this, [done] { done(true); });
    const QString name = QStringLiteral("fugue-helper-%1-%2").arg(runPodSlug(m_instance.name), nonce);
    listPods([this, name, nonce, keepId, done](const QString &error, const QJsonArray &pods) {
        if (!error.isEmpty())
            return done(false);
        QStringList kill;
        for (const QJsonValue &item : pods) {
            const QJsonObject pod = item.toObject();
            if (pod.value("name").toString() == name && pod.value("id").toString() != keepId && pod.value("status").toString() != QLatin1String("TERMINATED") && validPodId(pod.value("id").toString()))
                kill << pod.value("id").toString();
        }
        auto left = std::make_shared<int>(int(kill.size()));
        auto failed = std::make_shared<bool>(false);
        const auto settle = [this, nonce, done, left, failed] {
            if (*left > 0)
                return;
            if (!*failed)
                update([nonce](RunPodState &st) {
                    if (st.nonce != nonce)
                        return false;
                    st.nonce.clear();
                    if (st.state == QLatin1String("creating")) // only if it is still the same start: a dead one no longer holds the instance
                        st.state = QStringLiteral("stopped");
                    return true;
                });
            if (!*failed)
                pruneKeyFolders();
            done(!*failed);
        };
        if (kill.isEmpty())
            return settle();
        for (const QString &id : kill) {
            emit progress(QStringLiteral("Ending the extra pod %1 of this start.").arg(id));
            api("POST", QStringLiteral("/pods/") + id + QStringLiteral("/action"), compactJson(QJsonObject{{"action", "terminate"}}), [left, failed, settle](const RunPodReply &reply) {
                if (!(reply.status == 200 || reply.status == 202 || reply.status == 204 || reply.status == 404))
                    *failed = true;
                --*left;
                settle();
            });
        }
    });
}

// Settles a start that died or was uncertain: sweeps by name and, for a start that was still creating, makes the instance free again.
void RunPod::cleanUp(Done done) {
    sweep(state().active() ? state().podId : QString(), [this, done](bool ok) {
        if (ok)
            update([](RunPodState &st) {
                if (st.state != QLatin1String("creating"))
                    return false;
                st.state = QStringLiteral("stopped");
                return true;
            });
        done(ok ? Result<QJsonObject>(status()) : failure(QStringLiteral("provider_unreachable"), QStringLiteral("An extra pod could not be ended. Try again, or end it in the RunPod console.")));
    });
}

void RunPod::startReaping() { m_tick.start(m_options.tickMs); }

} // namespace fugue
