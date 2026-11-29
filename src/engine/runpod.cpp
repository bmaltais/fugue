#include "engine/runpod.h"

#include "fugue_version.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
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
#include <QRegularExpression>
#include <QSet>
#include <QUrlQuery>

#include <algorithm>

#include "engine/json.h"
#include "engine/pack_secrets.h"
#include "engine/paths.h"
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

// Why runpod.json cannot be trusted: it is there and does not read. The first time, it is copied aside (never overwritten).
QString fileProblem(const QString &path) {
    if (!QFileInfo::exists(path))
        return {};
    const Result<QJsonObject> read = readJsonObject(path);
    if (read)
        return {};
    const QString backup = path + QStringLiteral(".corrupt");
    if (!QFileInfo::exists(backup))
        QFile::copy(path, backup);
    return QStringLiteral("%1 does not read (%2); a copy is in %3. Fix or remove it.").arg(path, read.errors().first().message, backup);
}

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

} // namespace

QString runPodDetail(const RunPodReply &reply) { return detailOf(reply); }

std::unique_ptr<RunPodHttp> makeRunPodHttp() { return std::make_unique<QtRunPodHttp>(); }

QString moneyText(double usd) { return QStringLiteral("$") + QString::number(usd, 'f', usd < 0.1 ? 3 : 2); }

// --- settings and secrets ------------------------------------------------------------

QString RunPodSettings::defaultImage() { return defaultImage(FUGUE_RELEASE_BUILD_FLAG != 0, QStringLiteral(FUGUE_VERSION)); }

QString RunPodSettings::defaultImage(bool release, const QString &version) {
    return QStringLiteral("ghcr.io/bmaltais/fugue-helper:") + (release && !version.isEmpty() ? QStringLiteral("v") + version : QStringLiteral("main"));
}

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
    if (settings.image.isEmpty())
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

QString RunPodSecrets::podKey(const QString &podId) const {
    const QString name = secretName(podId);
    const Result<QMap<QString, StoredSecret>> values = PackSecretStore(m_path).values(kSecretGroup, {name});
    return values ? values.value().value(name).value : QString();
}

Errors RunPodSecrets::setPodKey(const QString &podId, const QString &key) {
    QDir().mkpath(QFileInfo(m_path).path());
    QLockFile lock(m_path + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000))
        return {makeError(QStringLiteral("permission_denied"), QStringLiteral("The RunPod secrets file is locked by another process."), QStringLiteral("Try again in a moment."))};
    return PackSecretStore(m_path).set(kSecretGroup, secretName(podId), key);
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

QJsonObject RunPodState::toJson() const {
    QJsonObject o{{"state", state}, {"pod_id", podId}, {"gpu_id", gpuId}, {"gpu", gpuName}, {"price_per_hour", pricePerHour},
                  {"started_at", textOf(startedAt)}, {"last_activity", textOf(lastActivity)}, {"ended_at", textOf(endedAt)},
                  {"nonce", nonce}, {"budget_usd", budgetUsd}, {"idle_minutes", idleMinutes}, {"volume_id", volumeId}, {"end_reason", endReason},
                  {"last_cost_usd", lastCostUsd}};
    if (!describe.isEmpty())
        o.insert("describe", describe);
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
    s.describe = o.value("describe").toObject();
    if (!s.podId.isEmpty() && !validPodId(s.podId)) { // never trust an id from a file to build a URL
        s.podId.clear();
        if (s.state == QLatin1String("starting") || s.state == QLatin1String("ready"))
            s.state = QStringLiteral("stopped");
    }
    return s;
}

RunPodState loadRunPodState(const QString &instance, const QString &path) { return RunPodState::fromJson(readAll(path).value(instance).toObject()); }

QString runPodAddress(const RunPodState &state) { return state.state == QLatin1String("ready") && !state.podId.isEmpty() ? RunPod::proxyAddress(state.podId) : QString(); }

QList<ProviderInstance> resolveRunPodInstances(QList<ProviderInstance> instances, const QString &statePath, const RunPodSecrets &secrets) {
    for (ProviderInstance &instance : instances) {
        if (instance.type != QLatin1String("runpod") || !instance.enabled)
            continue;
        const RunPodState state = loadRunPodState(instance.name, statePath);
        const QString key = state.state == QLatin1String("ready") ? secrets.podKey(state.podId) : QString();
        if (!key.isEmpty()) {
            instance.address = runPodAddress(state);
            instance.key = key;
        }
    }
    return instances;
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
    });
}

RunPod::~RunPod() = default;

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

QString RunPod::proxyAddress(const QString &podId) {
    const QString base = loopbackEnv("FUGUE_RUNPOD_PROXY");
    return base.isEmpty() ? QStringLiteral("https://%1-%2.proxy.runpod.net").arg(podId).arg(kRunPodHelperPort) : base + QLatin1Char('/') + podId;
}

QDateTime RunPod::now() const { return utcNow(m_options.clock); }

RunPodState RunPod::state() const { return loadRunPodState(m_instance.name, m_options.statePath); }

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
    done(result);
}

void RunPod::api(const QByteArray &method, const QString &path, const QByteArray &body, RunPodHttp::Done done) {
    m_http->send(method, QUrl(apiBase() + path), body, RunPodSecrets(m_options.secretsPath).apiKey().toUtf8(), std::move(done));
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

QJsonObject RunPod::status() const {
    const RunPodState s = state();
    const qint64 elapsed = s.active() && s.startedAt.isValid() ? std::max<qint64>(0, s.startedAt.secsTo(now())) : 0;
    qint64 idleIn = 0;
    if (s.state == QLatin1String("ready") && s.lastActivity.isValid())
        idleIn = std::max<qint64>(0, qint64(s.idleMinutes) * 60 - s.lastActivity.secsTo(now()));
    const QString state = s.state.isEmpty() ? QStringLiteral("stopped") : s.state;
    return QJsonObject{{"instance", m_instance.name},
                       {"state", state},
                       {"pod_id", s.podId},
                       {"gpu", s.gpuName},
                       {"gpu_id", s.gpuId},
                       {"price_per_hour", s.pricePerHour},
                       {"elapsed_s", double(elapsed)},
                       {"cost_usd", costOf(s)},
                       {"budget_usd", s.active() ? s.budgetUsd : m_settings.budgetUsd},
                       {"idle_minutes", s.active() ? s.idleMinutes : m_settings.idleMinutes},
                       {"idle_in_s", double(idleIn)},
                       {"address", runPodAddress(s)},
                       {"volume_id", s.active() ? s.volumeId : m_settings.volumeId},
                       {"image", m_settings.image},
                       {"end_reason", s.endReason},
                       {"last_cost_usd", s.lastCostUsd},
                       {"state_problem", stateProblem()},
                       {"helper_warning", s.state == QLatin1String("ready") ? m_helperWarning : QString()},
                       {"pending_cleanup", !s.nonce.isEmpty() && !s.active()}};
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
bool RunPod::update(const std::function<bool(RunPodState &)> &change) {
    QDir().mkpath(QFileInfo(m_options.statePath).path());
    QLockFile lock(m_options.statePath + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(5000) || !fileProblem(m_options.statePath).isEmpty())
        return false;
    QJsonObject all = readAll(m_options.statePath);
    RunPodState s = RunPodState::fromJson(all.value(m_instance.name).toObject());
    if (!change(s))
        return false;
    all.insert(m_instance.name, s.toJson());
    const bool ok = writeJsonFile(m_options.statePath, all).isEmpty();
    lock.unlock();
    if (ok)
        emit changed();
    return ok;
}

// --- GPUs and volumes -----------------------------------------------------------------

void RunPod::gpus(std::function<void(const Result<QList<RunPodGpu>> &)> done) {
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
    QString podKey;
    QString nonce;
    QString name;
    QStringList refused; // why each GPU was not given
    Done done;
};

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
    quote.text += QStringLiteral("Billed per second until the pod is stopped. RunPod needs at least an hour of credit (up to %1) on the account. ").arg(moneyText(quote.highest));
    quote.text += settings.budgetUsd > 0 ? QStringLiteral("The pod is ended when it has cost %1. ").arg(moneyText(settings.budgetUsd)) : QStringLiteral("No budget is set. ");
    quote.text += QStringLiteral("An idle pod is ended by the open Fugue window and, with no window open, by the helper on the pod itself after 15 idle minutes; stop it yourself when you are done.");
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
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
        attempt->podKey = hexKey();
        attempt->nonce = hexKey().left(12);
        attempt->name = QStringLiteral("fugue-helper-%1-%2").arg(runPodSlug(m_instance.name), attempt->nonce);
        attempt->done = done;
        const auto begin = [this, done, attempt] {
            // The intent first: a crash between the request and its answer leaves a record that names the pod it may have made.
            RunPodState intent = state();
            intent.state = QStringLiteral("creating");
            intent.podId.clear();
            intent.nonce = attempt->nonce;
            intent.startedAt = now();
            if (!save(intent))
                return finish(done, failure(QStringLiteral("permission_denied"), QStringLiteral("The state could not be saved, so nothing was started."), stateProblem()));
            create(attempt);
        };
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
    });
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
        const QString key = RunPodSecrets(m_options.secretsPath).podKey(found.podId);
        if (key.isEmpty()) {
            finish(done, failure(QStringLiteral("provider_unreachable"), QStringLiteral("The key of pod %1 is not kept here.").arg(found.podId),
                                 QStringLiteral("Terminate it (`fugue runpod terminate`) and start again.")));
            return;
        }
        waitUntilReady(found.podId, key, done);
    });
}

void RunPod::giveUp(std::shared_ptr<Attempt> attempt, const Result<QJsonObject> &why, bool keepNonce) {
    RunPodState s = state();
    s.state = QStringLiteral("stopped");
    if (!keepNonce)
        s.nonce.clear(); // else the sweep (reap) still looks for a pod this start may have made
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
    QJsonObject body{{"name", attempt->name},
                     {"image", m_settings.image},
                     {"gpu", QJsonObject{{"id", gpu}, {"count", 1}, {"minCudaVersion", "12.9"}}}, // the image is built on CUDA 12.9.1
                     {"cloud", m_settings.cloud},
                     {"disk", m_settings.containerDiskGb},
                     {"ports", QJsonArray{QStringLiteral("%1/http").arg(kRunPodHelperPort)}},
                     {"env", QJsonObject{{"FUGUE_HELPER_KEY", attempt->podKey}, {"PORT", QString::number(kRunPodHelperPort)}}}};
    if (!m_settings.volumeId.isEmpty())
        body.insert("mounts", QJsonObject{{"network", QJsonArray{QJsonObject{{"volumeId", m_settings.volumeId}, {"path", "/workspace"}}}}});
    if (!m_settings.dataCenter.isEmpty())
        body.insert("dataCenterIds", QJsonArray{m_settings.dataCenter});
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
    RunPodSecrets secrets(m_options.secretsPath);
    const QString podId = pod.value("id").toString();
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
        if (plausible.match(podId).hasMatch())
            return terminateAndFail(why); // still an id one can end by
        // Not even that: the intent stays, and the sweep ends the pod by its name.
        giveUp(attempt, failure(QStringLiteral("provider_unreachable"), why.errors().first().message + QStringLiteral(" Check the RunPod console for a pod named %1.").arg(attempt->name)), true);
        return;
    }
    if (const Errors saved = secrets.setPodKey(podId, attempt->podKey); !saved.isEmpty()) {
        // The key cannot be kept, so the pod could never be reached again: do not leave it running.
        return terminateAndFail(Result<QJsonObject>(saved));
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
    if (!save(s)) {
        secrets.clearPodKey(podId);
        return terminateAndFail(failure(QStringLiteral("permission_denied"), QStringLiteral("The pod's state could not be saved, so the pod was ended."), stateProblem()));
    }
    emit progress(QStringLiteral("RunPod gave pod %1 (%2, %3 per hour). Waiting for it.").arg(podId, s.gpuId, moneyText(s.pricePerHour)));
    waitUntilReady(podId, attempt->podKey, attempt->done);
}

void RunPod::probeHelper(const QString &podId, const QString &podKey, std::function<void(bool, const QJsonObject &)> answered) {
    m_http->send("POST", QUrl(proxyAddress(podId) + QStringLiteral("/fugue/v1/describe")), "{}", podKey.toUtf8(), [answered = std::move(answered)](const RunPodReply &reply) {
        const QJsonObject object = QJsonDocument::fromJson(reply.body).object();
        answered(reply.status == 200 && !object.isEmpty(), object);
    });
}

void RunPod::waitUntilReady(const QString &podId, const QString &podKey, Done done) {
    auto clock = std::make_shared<QElapsedTimer>();
    clock->start();
    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weak = step;
    *step = [this, podId, podKey, done, clock, weak] {
        const RunPodState s = state();
        if (s.podId != podId || !s.active()) // ended meanwhile (stop, terminate)
            return finish(done, failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before it was ready.")));
        if (clock->elapsed() > m_options.readyTimeoutMs) {
            emit progress(QStringLiteral("The pod did not answer in time; ending it so it does not bill for nothing."));
            return stop([this, done](const Result<QJsonObject> &ended) {
                if (!ended)
                    return finish(done, ended); // it could not be ended: say that, not that it was
                finish(done, failure(QStringLiteral("provider_unreachable"),
                                     QStringLiteral("The pod did not become ready in %1 minutes, so it was ended.").arg(m_options.readyTimeoutMs / 60000),
                                     QStringLiteral("The image may still be downloading on that machine, or the helper failed to start. Try again, or another GPU.")));
            }, QStringLiteral("stopped"));
        }
        const auto again = [this, weak] {
            QTimer::singleShot(m_options.pollMs, this, [weak] {
                if (const auto next = weak.lock())
                    (*next)();
            });
        };
        api("GET", QStringLiteral("/pods/") + podId, {}, [this, podId, podKey, done, again](const RunPodReply &reply) {
            if (reply.status == 404) {
                ended(state(), QStringLiteral("lost"));
                return finish(done, failure(QStringLiteral("provider_unreachable"), QStringLiteral("RunPod no longer has pod %1.").arg(podId)));
            }
            const QString podStatus = QJsonDocument::fromJson(reply.body).object().value("status").toString();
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
            probeHelper(podId, podKey, [this, podId, done, again](bool up, const QJsonObject &described) {
                if (!up) {
                    emit progress(QStringLiteral("The pod runs; waiting for the helper to answer."));
                    return again();
                }
                RunPodState s = state();
                if (s.podId != podId)
                    return finish(done, failure(QStringLiteral("cancelled"), QStringLiteral("The pod was ended before it was ready.")));
                s.state = QStringLiteral("ready");
                s.describe = described;
                s.lastActivity = now();
                save(s);
                emit progress(QStringLiteral("The helper answers. Ready."));
                // A create that was sent twice, or whose answer was lost, may have made another pod: end every other one of this start's name.
                sweep(podId, [this, done](bool) { finish(done, Result<QJsonObject>(status())); });
            });
        });
    };
    // The callbacks hold the step weakly (it would own itself); m_waitStep holds it until the wait ends.
    QTimer::singleShot(0, this, [step] { (*step)(); });
    m_waitStep = step;
}

// --- stop ----------------------------------------------------------------------------

void RunPod::ended(const RunPodState &old, const QString &reason) {
    RunPodState s = old;
    const double cost = costOf(old);
    RunPodSecrets(m_options.secretsPath).clearPodKey(old.podId);
    s.state = QStringLiteral("stopped");
    s.podId.clear();
    s.endedAt = now();
    s.endReason = reason;
    s.lastCostUsd = cost;
    save(s);
}

void RunPod::stop(Done done, const QString &reason) {
    const RunPodState s = state();
    if (s.podId.isEmpty() || !s.active())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QJsonObject>(status())); });
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(keyMissing()); });
    const bool wasBusy = m_busy;
    m_busy = true;
    emit progress(QStringLiteral("Ending pod %1 (the volume is kept).").arg(s.podId));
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
    if (RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
    if (!s.active() || RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
        return QTimer::singleShot(0, this, [this, done] { done(Result<QJsonObject>(status())); });
    api("GET", QStringLiteral("/pods/") + s.podId, {}, [this, s, done](const RunPodReply &reply) {
        const QString podStatus = QJsonDocument::fromJson(reply.body).object().value("status").toString();
        if (reply.status == 404 || (reply.status == 200 && podStatus == QLatin1String("TERMINATED")))
            ended(s, QStringLiteral("lost"));
        else if (reply.status == 200 && (podStatus == QLatin1String("EXITED") || podStatus == QLatin1String("ERROR")))
            return stop([done](const Result<QJsonObject> &result) { done(result); }, QStringLiteral("lost")); // it still exists: end it, never forget it
        const QString podKey = s.state == QLatin1String("ready") ? RunPodSecrets(m_options.secretsPath).podKey(s.podId) : QString();
        if (reply.status != 200 || podKey.isEmpty()) {
            m_helperWarning.clear();
            return done(Result<QJsonObject>(this->status()));
        }
        // The helper's own idle stop says in describe (not activity) when it cannot end the pod: that is money, so the status row says it.
        probeHelper(s.podId, podKey, [this, done](bool up, const QJsonObject &described) {
            if (up)
                m_helperWarning = described.value("idle_stop").toObject().value("failed").toString();
            done(Result<QJsonObject>(this->status()));
        });
    });
}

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
    } else if (s.state == QLatin1String("ready") && s.lastActivity.isValid() && s.lastActivity.secsTo(now()) >= qint64(s.idleMinutes) * 60) {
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
    if (nonce.isEmpty() || RunPodSecrets(m_options.secretsPath).apiKey().isEmpty())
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
