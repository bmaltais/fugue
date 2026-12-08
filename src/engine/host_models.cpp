#include "engine/host_models.h"

#include <algorithm>
#include <utility>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>

#include "engine/model_library.h"
#include "engine/paths.h"
#include "engine/remote_helper_provider.h"
#include "engine/result_cache.h"
#include "engine/rw_lock.h"

namespace fugue {

namespace {
bool isHex64(const QString &text) {
    static const QRegularExpression re(QStringLiteral("^[0-9a-f]{64}$"));
    return re.match(text).hasMatch();
}
} // namespace

HostPlacing HostModel::placing(const QSet<QString> &typeFolders) const {
    if (!typeFolders.contains(folder) && !root.isEmpty()) {
        const QString rootName = QDir::cleanPath(root).section(QLatin1Char('/'), -1);
        if (typeFolders.contains(rootName))
            return {rootName, name};
    }
    return {folder, folder.isEmpty() ? name : name.mid(folder.size() + 1)};
}

QJsonObject HostModel::toJson() const {
    return QJsonObject{{"name", name}, {"size", double(size)}, {"sha256", sha256.isEmpty() ? QJsonValue() : QJsonValue(sha256)},
                       {"folder", folder}, {"family", family.isEmpty() ? QJsonValue() : QJsonValue(family)},
                       {"root", root.isEmpty() ? QJsonValue() : QJsonValue(root)}, {"rootRefused", rootRefused}};
}

namespace {
// What a host says is data from another machine: a name that could step out of a folder, or carry control characters into a terminal or a
// tooltip, is dropped; a text is cut to a length.
bool safeName(const QString &name) {
    if (name.isEmpty() || name.size() > 512 || name.startsWith(QLatin1Char('/')) || name.startsWith(QLatin1Char('\\')) || name.contains(QLatin1Char('\\')))
        return false;
    for (const QChar c : name)
        if (c.unicode() < 0x20 || c.unicode() == 0x7f)
            return false;
    for (const QString &part : name.split(QLatin1Char('/')))
        if (part == QLatin1String("..") || part == QLatin1String("."))
            return false;
    return true;
}
// A root as a host says it: an absolute path with no step out of it and no control character, else "" (not said).
QString safeRoot(const QString &root) {
    if (!root.startsWith(QLatin1Char('/')) || root.size() > 1024 || root.contains(QLatin1Char('\\')))
        return {};
    for (const QChar c : root)
        if (c.unicode() < 0x20 || c.unicode() == 0x7f)
            return {};
    for (const QString &part : root.split(QLatin1Char('/')))
        if (part == QLatin1String("..") || part == QLatin1String("."))
            return {};
    return root;
}
QString plain(QString text, int most) {
    QString out;
    for (const QChar c : text.left(most))
        out += c.unicode() < 0x20 || c.unicode() == 0x7f ? QLatin1Char(' ') : c;
    return out;
}
// A size as a host says it, in [0, 2^53]: what a JSON number holds exactly, and no conversion that could overflow. 0: not known.
qint64 sizeOf(const QJsonValue &value) {
    constexpr double most = double(1LL << 53);
    const double size = value.toDouble();
    return size > 0 ? qint64(std::min(size, most)) : 0;
}
constexpr int kMostModels = 4000;
constexpr qint64 kMostListBytes = 8 << 20;
} // namespace

HostModel HostModel::fromJson(const QJsonObject &object) {
    HostModel model;
    model.name = safeName(object.value("name").toString()) ? object.value("name").toString() : QString();
    model.size = sizeOf(object.value("size"));
    const QString sha = object.value("sha256").toString().toLower();
    model.sha256 = isHex64(sha) ? sha : QString();
    model.folder = model.name.contains(QLatin1Char('/')) ? model.name.section(QLatin1Char('/'), 0, 0) : QString(); // from the name, not the host's say
    model.family = plain(object.value("family").toString(), 80);
    const QString said = object.value("root").toString();
    model.root = safeRoot(said);
    model.rootRefused = model.root.isEmpty() && (!said.isEmpty() || object.value("rootRefused").toBool()); // kept over a save and a load
    return model;
}

const HostModel *HostModelList::byHash(const QString &hash) const {
    QString want = hash.toLower();
    if (want.startsWith(QLatin1String("sha256:")))
        want = want.mid(7);
    if (!isHex64(want))
        return nullptr;
    for (const HostModel &model : models)
        if (model.sha256 == want)
            return &model;
    return nullptr;
}

namespace {
// Whether the host's file is named as the handle names it, as the helper's look() finds a name: the relative name itself, a path that ends in
// "/<name>", or the same file name in any folder. Not by the type's folder: hosts use ComfyUI's folder names ("loras"), Fugue's types their
// own ("lora"), and the helper finds the file either way.
bool namedLike(const HostModel &model, const QString &name) {
    if (name.isEmpty())
        return false;
    const QString base = name.section(QLatin1Char('/'), -1);
    return model.name == name || model.name.endsWith(QLatin1Char('/') + name) || model.name.section(QLatin1Char('/'), -1) == base;
}
} // namespace

HostFileMatch HostModelList::match(const QJsonObject &handle, qint64 size) const {
    HostFileMatch found;
    const QString hash = handle.value(QStringLiteral("hash")).toString();
    if (hash.isEmpty())
        return found;
    if (const HostModel *same = byHash(hash)) {
        found.kind = HostFileMatch::Hash;
        found.file = *same;
        return found;
    }
    const QString name = handle.value(QStringLiteral("name")).toString();
    const QString base = name.section(QLatin1Char('/'), -1);
    const HostModel *other = nullptr;
    const HostModel *differs = nullptr;
    const HostModel *unhashed = nullptr;
    int sameSize = 0; // the listed files of this file name and size, in any folder of any root
    for (const HostModel &model : models) {
        if (size > 0 && model.size == size && model.name.section(QLatin1Char('/'), -1) == base)
            ++sameSize;
        if (!namedLike(model, name))
            continue;
        if (size > 0 && model.size == size) {
            if (model.sha256.isEmpty() && !unhashed)
                unhashed = &model;
            else if (!model.sha256.isEmpty() && !differs)
                differs = &model;
        } else if (!other) {
            other = &model;
        }
    }
    // Used at once only when that one file can be meant: with two of the name and size (two roots, two folders) the helper could load
    // another than the one the host then hashes, so the person is asked instead.
    if (unhashed && sameSize == 1) {
        found.kind = HostFileMatch::NameAndSize;
        found.file = *unhashed;
        return found;
    }
    if (unhashed && !other)
        other = unhashed;
    if (other) {
        found.kind = HostFileMatch::OtherSize;
        found.file = *other;
    } else if (differs) {
        found.kind = HostFileMatch::Differs;
        found.file = *differs;
    }
    return found;
}

QJsonObject hostFileHandle(const QString &resource, const QString &host, const HostModel &file, const QString &expects) {
    return QJsonObject{{"resource", resource}, {"name", file.name}, {"size", double(file.size)}, {"on_host", host}, {"expects", expects}};
}

QString hostFileMark(const QJsonObject &handle) {
    const QString host = handle.value(QStringLiteral("on_host")).toString();
    if (host.isEmpty() || !handle.value(QStringLiteral("resource")).isString() || handle.contains(QStringLiteral("hash")))
        return {};
    return host + QLatin1Char('\n') + handle.value(QStringLiteral("name")).toString() + QLatin1Char('\n')
           + QString::number(qint64(handle.value(QStringLiteral("size")).toDouble()));
}

namespace {
void marksIn(const QJsonValue &value, QStringList &out) {
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray())
            marksIn(item, out);
        return;
    }
    if (!value.isObject())
        return;
    const QJsonObject object = value.toObject();
    if (const QString mark = hostFileMark(object); !mark.isEmpty()) {
        if (!out.contains(mark))
            out << mark;
        return;
    }
    for (const QJsonValue &part : object)
        if (part.isObject() || part.isArray())
            marksIn(part, out);
}
} // namespace

QStringList hostFileMarks(const QJsonValue &value) {
    QStringList marks;
    marksIn(value, marks);
    return marks;
}

QJsonObject UnverifiedUse::toJson() const {
    return QJsonObject{{"name", name}, {"size", double(size)}, {"expects", expects}, {"model", model},
                       {"nodes", QJsonArray::fromStringList(nodes)}, {"since", since.toString(Qt::ISODate)}};
}

UnverifiedUse UnverifiedUse::fromJson(const QJsonObject &object) {
    UnverifiedUse use;
    use.name = object.value("name").toString();
    use.size = qint64(object.value("size").toDouble());
    use.expects = object.value("expects").toString();
    use.model = object.value("model").toString();
    for (const QJsonValue &node : object.value("nodes").toArray())
        use.nodes << node.toString();
    use.since = QDateTime::fromString(object.value("since").toString(), Qt::ISODate);
    return use;
}

QJsonObject HostModelList::toJson() const {
    QJsonArray array;
    for (const HostModel &model : models)
        array.append(model.toJson());
    return QJsonObject{{"host", host},
                       {"supported", supported},
                       {"models", array},
                       {"attempted_at", attemptedAt.isValid() ? QJsonValue(attemptedAt.toString(Qt::ISODate)) : QJsonValue()},
                       {"fetched_at", fetchedAt.isValid() ? QJsonValue(fetchedAt.toString(Qt::ISODate)) : QJsonValue()},
                       {"error", error},
                       {"truncated", truncated},
                       {"busy", busy},
                       {"hash_started", hashStarted},
                       {"unhashed", unhashed},
                       {"hashing", hashing},
                       {"fetch", QJsonObject{{"enabled", fetchEnabled},
                                             {"free_bytes", double(fetchFreeBytes)},
                                             {"quota_bytes", fetchQuotaBytes < 0 ? QJsonValue() : QJsonValue(double(fetchQuotaBytes))},
                                             {"upload", uploadModels},
                                             {"hosts", QJsonArray::fromStringList(fetchHosts)}}}};
}

HostModelList HostModelList::fromJson(const QJsonObject &object) {
    HostModelList list;
    list.host = object.value("host").toString();
    list.supported = object.value("supported").toBool(true);
    for (const QJsonValue &value : object.value("models").toArray()) {
        if (list.models.size() >= kMostModels) {
            list.truncated = true;
            break;
        }
        if (const HostModel model = HostModel::fromJson(value.toObject()); !model.name.isEmpty())
            list.models.append(model);
    }
    list.fetchedAt = QDateTime::fromString(object.value("fetched_at").toString(), Qt::ISODate);
    list.attemptedAt = QDateTime::fromString(object.value("attempted_at").toString(), Qt::ISODate);
    list.error = plain(object.value("error").toString(), 300);
    list.truncated = list.truncated || object.value("truncated").toBool();
    list.busy = object.value("busy").toBool();
    list.hashStarted = object.value("hash_started").toInt();
    list.unhashed = object.value("unhashed").toInt();
    list.hashing = object.value("hashing").toInt();
    const QJsonObject fetch = object.value("fetch").toObject();
    list.fetchEnabled = fetch.value("enabled").toBool();
    list.uploadModels = fetch.value("upload").toBool();
    list.fetchFreeBytes = fetch.value("free_bytes").isDouble() ? qint64(fetch.value("free_bytes").toDouble()) : -1;
    list.fetchQuotaBytes = fetch.value("quota_bytes").isDouble() ? qint64(fetch.value("quota_bytes").toDouble()) : -1;
    for (const QJsonValue &host : fetch.value("hosts").toArray())
        if (host.isString() && plain(host.toString(), 100) == host.toString().toLower() && !host.toString().isEmpty())
            list.fetchHosts << host.toString();
    return list;
}

HostModelList parseHostModels(const QString &host, const QJsonObject &reply, const QDateTime &now) {
    HostModelList list = HostModelList::fromJson(reply);
    list.host = host;
    list.supported = true;
    list.fetchedAt = now;
    list.attemptedAt = now;
    list.error.clear();
    return list;
}

void HostModelCache::record(const ProviderInstance &instance, const QJsonObject &reply) const {
    HostModelList list = parseHostModels(instance.name, reply, QDateTime::currentDateTimeUtc());
    keep(instance, list);
}

HostModelCache::HostModelCache(QString folder) : m_folder(std::move(folder)) {}

HostModelCache &HostModelCache::shared() {
    static HostModelCache cache;
    return cache;
}

QString HostModelCache::pathOf(const ProviderInstance &instance) const {
    const QString folder = m_folder.isEmpty() ? stateDir() + QStringLiteral("/host_models") : m_folder;
    // A RunPod pod's list is that pod's: a new pod at the same address starts with none (its models went with the old pod).
    const QString pod = instance.pod.isEmpty() ? QString() : QLatin1Char('\n') + instance.pod;
    const QByteArray id = QCryptographicHash::hash((instance.name + QLatin1Char('\n') + instance.address + pod).toUtf8(), QCryptographicHash::Sha256);
    return folder + QLatin1Char('/') + QString::fromLatin1(id.toHex().left(24)) + QStringLiteral(".json");
}

QString HostModelCache::unverifiedPathOf(const ProviderInstance &instance) const {
    QString path = pathOf(instance);
    path.chop(5);
    return path + QStringLiteral(".unverified.json");
}

namespace {
QMutex &unverifiedMutex() { // one reader or writer of the kept uses at a time, from any thread
    static QMutex mutex;
    return mutex;
}
// The kept uses are read, changed and written back by every Fugue process that runs (two runs at once each add theirs), so a
// read-modify-write holds a lock file of its own beside the uses (the uses file itself is replaced by each write, which a lock on it
// would not survive). It waits a few seconds at most: past that it goes on without, as it did before there was a lock.
constexpr int kUsesLockWaitMs = 3000;
QString usesLockPath(const QString &usesPath) { return usesPath + QStringLiteral(".lock"); }
QList<UnverifiedUse> readUses(const QString &path) {
    QList<UnverifiedUse> uses;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return uses;
    for (const QJsonValue &value : QJsonDocument::fromJson(file.read(1 << 20)).object().value("uses").toArray())
        if (UnverifiedUse use = UnverifiedUse::fromJson(value.toObject()); !use.name.isEmpty() && use.size > 0)
            uses.append(use);
    return uses;
}
void writeUses(const QString &path, const QList<UnverifiedUse> &uses) {
    if (uses.isEmpty()) {
        QFile::remove(path);
        return;
    }
    QJsonArray array;
    for (const UnverifiedUse &use : uses)
        array.append(use.toJson());
    QDir().mkpath(QFileInfo(path).path());
    QSaveFile out(path);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(QJsonObject{{"uses", array}}).toJson(QJsonDocument::Compact));
        out.commit();
    }
}
// A use names a file of the host's list, which holds at most kMostModels: one use per listed file and expected hash fits many times over. A
// use that goes (this cap, or kUseDays with no hash) cannot be settled any more: its results are dropped then, as unverified for good.
constexpr int kMostUses = 4 * kMostModels;
constexpr qint64 kUseDays = ResultCache::kDroppedDays; // a use whose file never got a hash (the host lost it) is forgotten after this long
// The same content: hex, with or without "sha256:", in any case (byHash's rule).
bool sameHash(const QString &a, const QString &b) {
    const auto hex = [](const QString &hash) { return hash.section(QLatin1Char(':'), -1).toLower(); };
    return !a.isEmpty() && hex(a) == hex(b);
}
// The marks of `gone` that no use of `left` still holds.
QStringList marksGone(const QString &host, const QList<UnverifiedUse> &gone, const QList<UnverifiedUse> &left) {
    QStringList marks;
    for (const UnverifiedUse &use : gone) {
        const QString mark = use.mark(host);
        if (!marks.contains(mark) && std::none_of(left.cbegin(), left.cend(), [&](const UnverifiedUse &kept) { return kept.mark(host) == mark; }))
            marks << mark;
    }
    return marks;
}
} // namespace

void HostModelCache::addUnverified(const ProviderInstance &instance, const UnverifiedUse &use) const {
    QList<UnverifiedUse> evicted;
    QList<UnverifiedUse> uses;
    {
        QMutexLocker lock(&unverifiedMutex());
        const QString path = unverifiedPathOf(instance);
        RwLock file(usesLockPath(path));
        file.tryExclusive(kUsesLockWaitMs);
        uses = readUses(path);
        uses.removeIf([&](const UnverifiedUse &kept) { return kept.name == use.name && kept.size == use.size && sameHash(kept.expects, use.expects); });
        UnverifiedUse added = use;
        if (!added.since.isValid())
            added.since = QDateTime::currentDateTimeUtc();
        uses.append(added);
        while (uses.size() > kMostUses)
            evicted.append(uses.takeFirst());
        writeUses(path, uses);
    }
    dropForgotten(marksGone(instance.name, evicted, uses));
}

void HostModelCache::dropForgotten(const QStringList &marks) const {
    if (marks.isEmpty())
        return;
    ResultCache results(m_resultsRoot.isEmpty() ? ResultCache::defaultRoot() : m_resultsRoot);
    for (const QString &mark : marks)
        results.dropMadeWith(mark);
}

QList<UnverifiedUse> HostModelCache::unverified(const ProviderInstance &instance) const {
    QMutexLocker lock(&unverifiedMutex());
    return readUses(unverifiedPathOf(instance));
}

QList<SettledUse> HostModelCache::takeSettled() const {
    QMutexLocker lock(&m_settledMutex);
    return std::exchange(m_settled, {});
}

void HostModelCache::settle(const ProviderInstance &instance, const HostModelList &list) const {
    if (!list.known() || !list.supported || !list.error.isEmpty())
        return;
    QList<SettledUse> settled;
    QStringList forgotten;
    {
        QMutexLocker lock(&unverifiedMutex());
        const QString path = unverifiedPathOf(instance);
        if (!QFile::exists(path))
            return; // nothing kept: no lock file made for every list that is kept
        RwLock file(usesLockPath(path));
        file.tryExclusive(kUsesLockWaitMs);
        const QList<UnverifiedUse> uses = readUses(path);
        if (uses.isEmpty())
            return;
        QList<UnverifiedUse> left;
        QList<UnverifiedUse> expired;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (const UnverifiedUse &use : uses) {
            const auto file = std::find_if(list.models.cbegin(), list.models.cend(),
                                           [&](const HostModel &model) { return model.name == use.name && model.size == use.size; });
            if (file == list.models.cend() || file->sha256.isEmpty()) {
                if (!use.since.isValid() || use.since.daysTo(now) < kUseDays)
                    left.append(use);
                else
                    expired.append(use);
                continue;
            }
            SettledUse done;
            done.host = instance.name;
            done.use = use;
            done.hash = file->handleHash();
            done.matches = sameHash(done.hash, use.expects);
            settled.append(done);
        }
        writeUses(path, left);
        forgotten = marksGone(instance.name, expired, left);
    }
    dropForgotten(forgotten);
    if (settled.isEmpty())
        return;
    for (SettledUse &done : settled) {
        if (done.matches)
            continue;
        // Another file than the workflow's: what was made with it goes (its keys are never the pinned model's, but they are what a run
        // reading the same name and size would find again), and so does what is stored with it from now on (the tombstone).
        ResultCache results(m_resultsRoot.isEmpty() ? ResultCache::defaultRoot() : m_resultsRoot);
        const ResultCache::Dropped dropped = results.dropMadeWith(done.use.mark(instance.name));
        done.dropped = int(dropped.keys.size());
        done.frozenKept = dropped.frozenKept;
    }
    QMutexLocker lock(&m_settledMutex);
    m_settled += settled;
}

HostModelList HostModelCache::readKept(const QString &path, const QString &host) const {
    HostModelList list;
    list.host = host;
    const QFileInfo info(path);
    QMutexLocker lock(&m_parsedMutex);
    const auto kept = m_parsed.constFind(path); // the GUI asks often: the file is parsed again only when it changed
    if (kept != m_parsed.constEnd() && kept->mtime == info.lastModified() && kept->size == info.size())
        return kept->list;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return list;
    list = HostModelList::fromJson(QJsonDocument::fromJson(file.read(kMostListBytes)).object());
    if (!host.isEmpty())
        list.host = host;
    m_parsed.insert(path, {info.lastModified(), info.size(), list});
    return list;
}

HostModelList HostModelCache::cached(const ProviderInstance &instance) const { return readKept(pathOf(instance), instance.name); }

HostModelList HostModelCache::lastKept(const ProviderInstance &instance) const {
    HostModelList list = cached(instance);
    if (list.known() || instance.type != QLatin1String("runpod") || !instance.address.isEmpty())
        return list;
    // A pod that is not up has no address, and its list is kept under the address it had (its proxy address names the pod): the newest
    // list of this host's name is what it last reported. A folder holds a few lists, one for each pod this instance ever ran.
    const QString folder = m_folder.isEmpty() ? stateDir() + QStringLiteral("/host_models") : m_folder;
    const QFileInfoList files = QDir(folder).entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Time);
    for (const QFileInfo &info : files) {
        if (info.fileName().endsWith(QLatin1String(".unverified.json")))
            continue;
        const HostModelList found = readKept(info.filePath(), {});
        if (found.host == instance.name && found.known())
            return found;
    }
    return list;
}

bool HostModelCache::stale(const HostModelList &list, int ttlSeconds, const QDateTime &now) {
    const QDateTime last = list.attemptedAt.isValid() ? list.attemptedAt : list.fetchedAt;
    return !last.isValid() || last.secsTo(now) >= ttlSeconds;
}

bool isHostFile(const QJsonObject &handle) {
    if (!handle.value(QStringLiteral("hash")).toString().isEmpty())
        return true;
    if (handle.value(QStringLiteral("resource")).toString().isEmpty())
        return false;
    const QString name = handle.value(QStringLiteral("name")).toString();
    return std::any_of(ModelLibrary::defaultModelExtensions().cbegin(), ModelLibrary::defaultModelExtensions().cend(),
                       [&name](const QString &extension) { return name.endsWith(extension, Qt::CaseInsensitive); });
}

namespace {
QMutex &keptWriting() { // record() and forget() come from the run thread too: one writer of the kept files at a time
    static QMutex writing;
    return writing;
}
} // namespace

void HostModelCache::forget(const ProviderInstance &instance) const {
    QMutexLocker writer(&keptWriting());
    const QString path = pathOf(instance);
    {
        QMutexLocker lock(&m_parsedMutex);
        m_parsed.remove(path);
    }
    QFile::remove(path);
}

void HostModelCache::keep(const ProviderInstance &instance, const HostModelList &list) const {
    QMutexLocker writer(&keptWriting());
    const QString path = pathOf(instance);
    {
        QMutexLocker lock(&m_parsedMutex);
        m_parsed.remove(path);
    }
    QDir().mkpath(QFileInfo(path).path());
    QSaveFile out(path);
    if (out.open(QIODevice::WriteOnly)) {
        out.write(QJsonDocument(list.toJson()).toJson(QJsonDocument::Compact));
        out.commit();
    }
    writer.unlock();
    settle(instance, list);
}

void HostModelCache::refresh(const ProviderInstance &instance, bool hash, const QStringList &names, Done done, const Make &make) {
    const QString key = pathOf(instance);
    if (!isPairedHelper(instance) || !instance.enabled) {
        QTimer::singleShot(0, [done = std::move(done), list = cached(instance)] {
            if (done)
                done(list);
        });
        return;
    }
    if (m_busy.contains(key)) {
        if (hash) { // a request to hash comes after the refresh that is out, not instead of it
            Later &later = m_later[key];
            for (const QString &name : names)
                if (!later.names.contains(name))
                    later.names << name;
            if (done)
                later.dones.append(std::move(done));
            if (later.names.isEmpty())
                later.names << QString(); // hash with no names: the host's own order
        } else if (done) {
            m_waiting[key].append(std::move(done));
        }
        return;
    }
    if (done)
        m_waiting[key].append(std::move(done));
    m_busy.insert(key);
    Result<std::shared_ptr<Provider>> made = make ? make(instance) : createProvider(instance);
    const auto finish = [this, key, instance, make](const HostModelList &list) {
        m_busy.remove(key);
        const QList<Done> waiting = m_waiting.take(key);
        for (const Done &wait : waiting)
            wait(list);
        if (m_later.contains(key)) {
            Later later = m_later.take(key);
            later.names.removeAll(QString());
            const QList<Done> dones = later.dones;
            refresh(instance, true, later.names, [dones](const HostModelList &again) {
                for (const Done &wait : dones)
                    wait(again);
            }, make);
        }
    };
    const std::shared_ptr<Provider> provider = made ? made.value() : nullptr;
    auto *remote = dynamic_cast<RemoteHelperProvider *>(provider.get());
    if (!remote) {
        HostModelList list = cached(instance);
        list.error = made ? QStringLiteral("not a helper on a paired host") : made.error().message;
        QTimer::singleShot(0, [finish, list] { finish(list); });
        return;
    }
    remote->listModels(hash, names, [this, instance, provider, finish](const Result<QJsonObject> &answer) {
        HostModelList list = cached(instance);
        if (answer) {
            list = parseHostModels(instance.name, answer.value(), QDateTime::currentDateTimeUtc());
        } else if (answer.error().code == QLatin1String("not_found")) {
            // A helper from before the operation: its models are unknown, which is not the same as none.
            list = HostModelList();
            list.host = instance.name;
            list.supported = false;
            list.fetchedAt = QDateTime::currentDateTimeUtc();
        } else {
            list.error = answer.error().message; // the last good list stays, with when it was fetched
        }
        list.attemptedAt = QDateTime::currentDateTimeUtc();
        keep(instance, list);
        // Not from inside the provider's own reply.
        QTimer::singleShot(0, [finish, list, provider] { finish(list); });
    });
}

QStringList HostModelCache::hostsHavingAll(const QList<ProviderInstance> &instances, const QStringList &hashes) const {
    QStringList hosts;
    if (hashes.isEmpty())
        return hosts;
    for (const ProviderInstance &instance : instances) {
        if (!instance.enabled || !isPairedHelper(instance))
            continue;
        const HostModelList list = cached(instance);
        if (list.supported && std::all_of(hashes.cbegin(), hashes.cend(), [&list](const QString &hash) { return list.byHash(hash) != nullptr; }))
            hosts << instance.name;
    }
    return hosts;
}

HostAvailability HostModelCache::availability(const QList<ProviderInstance> &instances, const QList<QJsonObject> &missing, const QList<QJsonObject> &local,
                                              const QDateTime &now) const {
    QStringList hashes;
    for (const QJsonObject &handle : missing)
        hashes << handle.value("hash").toString();
    HostAvailability answer;
    if (hashes.isEmpty() || hashes.contains(QString()))
        return answer; // a handle with no hash names no file a host could be asked for
    for (const ProviderInstance &instance : instances) {
        if (!instance.enabled || !isPairedHelper(instance))
            continue;
        const HostModelList list = cached(instance);
        if (!list.supported || !list.known())
            continue;
        // A file of the handle's name and recorded size that the host has not hashed counts too (#814): the run uses it at once.
        const auto has = [&list](const QJsonObject &handle) {
            const HostFileMatch::Kind kind = list.match(handle, qint64(handle.value(QStringLiteral("size")).toDouble(-1))).kind;
            return kind == HostFileMatch::Hash || kind == HostFileMatch::NameAndSize;
        };
        int have = 0;
        for (const QJsonObject &handle : missing)
            have += has(handle) ? 1 : 0;
        if (have == 0)
            continue;
        QStringList lacking; // the document's local-only models this host lacks
        for (const QJsonObject &handle : local)
            if (!has(handle))
                lacking << handle.value("name").toString();
        const QString why = !list.error.isEmpty()
                                ? QObject::tr("%1 has it, but its list could not be refreshed (%2).").arg(instance.name, list.error)
                            : list.fetchedAt.secsTo(now) >= kUsableSeconds
                                ? QObject::tr("%1 has it, but its list is older than 10 minutes.").arg(instance.name)
                            : have < hashes.size() || !lacking.isEmpty()
                                ? (lacking.isEmpty() ? QObject::tr("%1 has it, but not the other models these nodes need.").arg(instance.name)
                                                     : QObject::tr("%1 does not have %2.").arg(instance.name, lacking.join(QStringLiteral(", "))))
                                : QString();
        if (why.isEmpty()) {
            answer.host = instance.name;
            answer.why.clear();
            return answer;
        }
        if (answer.why.isEmpty())
            answer.why = why;
    }
    return answer;
}

HostAvailabilityFn HostModelCache::availabilityFunction() const {
    QList<ProviderInstance> paired;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        for (const ProviderInstance &instance : loaded.value())
            if (instance.enabled && isPairedHelper(instance))
                paired.append(instance);
    if (paired.isEmpty())
        return {};
    return [this, paired](const QList<QJsonObject> &missing, const QList<QJsonObject> &local) { return availability(paired, missing, local); };
}

HostHasFn HostModelCache::hasFunction() const {
    QList<ProviderInstance> instances;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        instances = loaded.value();
    return hasFunction(instances);
}

HostHasFn HostModelCache::hasFunction(const QList<ProviderInstance> &instances) const {
    QList<ProviderInstance> paired;
    QStringList stopped; // RunPod instances with no pod up: hosts whose list is not known
    for (const ProviderInstance &instance : instances) {
        if (!instance.enabled)
            continue;
        if (isPairedHelper(instance))
            paired.append(instance);
        else if (instance.type == QLatin1String("runpod"))
            stopped << instance.name;
    }
    if (paired.isEmpty() && stopped.isEmpty())
        return {};
    return [this, paired, stopped](const QString &host, const QJsonObject &handle) {
        const QString hash = handle.value(QStringLiteral("hash")).toString();
        const auto found = std::find_if(paired.cbegin(), paired.cend(), [&host](const ProviderInstance &i) { return i.name == host; });
        if (found == paired.cend())
            return stopped.contains(host) ? HostHas::Unknown : HostHas::NotAHost;
        if (!isHostFile(handle))
            return HostHas::NotAHost; // a name a provider serves, not a file: nothing to look for on the host
        const HostModelList list = cached(*found);
        if (!list.known() || !list.supported || !list.error.isEmpty() || list.fetchedAt.secsTo(QDateTime::currentDateTimeUtc()) > kUsableSeconds)
            return HostHas::Unknown;
        const QJsonValue size = handle.value(QStringLiteral("size"));
        if (!hash.isEmpty()) {
            // With the size the workflow records, a file of its name and size that the host has not hashed is there, not verified (#814).
            const HostFileMatch::Kind kind = list.match(handle, size.isDouble() ? qint64(size.toDouble()) : -1).kind;
            return kind == HostFileMatch::Hash ? HostHas::Has : kind == HostFileMatch::NameAndSize ? HostHas::ByName : HostHas::Lacks;
        }
        // No hash (a file not hashed yet): as the helper's look() finds it, in any folder (namedLike), and of the handle's size. A name
        // alone does not say which file it is (another host's file of that name may be another model, #848): no size, not this file.
        const QString name = handle.value(QStringLiteral("name")).toString();
        const qint64 wanted = size.isDouble() ? qint64(size.toDouble()) : 0;
        const auto same = std::find_if(list.models.cbegin(), list.models.cend(), [&](const HostModel &model) {
            return wanted > 0 && model.size == wanted && namedLike(model, name);
        });
        return same != list.models.cend() ? HostHas::Has : HostHas::Lacks;
    };
}

HostFileFn HostModelCache::fileFunction() const {
    QList<ProviderInstance> instances;
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        instances = loaded.value();
    return fileFunction(instances);
}

HostFileFn HostModelCache::fileFunction(const QList<ProviderInstance> &instances) const {
    QList<ProviderInstance> paired;
    for (const ProviderInstance &instance : instances)
        if (instance.enabled && isPairedHelper(instance))
            paired.append(instance);
    if (paired.isEmpty())
        return {};
    return [this, paired](const QString &host, const QJsonObject &handle, qint64 size) -> std::optional<HostFileMatch> {
        const auto found = std::find_if(paired.cbegin(), paired.cend(), [&host](const ProviderInstance &i) { return i.name == host; });
        if (found == paired.cend())
            return std::nullopt;
        const HostModelList list = cached(*found);
        if (!list.known() || !list.supported || !list.error.isEmpty() || list.fetchedAt.secsTo(QDateTime::currentDateTimeUtc()) > kUsableSeconds)
            return std::nullopt;
        return list.match(handle, size);
    };
}

void HostModelCache::refreshStale(const QList<ProviderInstance> &instances, int ttlSeconds, const Done &changed, const Make &make) {
    for (const ProviderInstance &instance : instances)
        if (instance.enabled && isPairedHelper(instance) && stale(cached(instance), ttlSeconds))
            refresh(instance, false, {}, changed, make);
}

} // namespace fugue
