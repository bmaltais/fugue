#include "result_cache.h"
#include "engine/remote_data.h"

#include <algorithm>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "engine/canonical.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/clock.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/rw_lock.h"

namespace fugue {

namespace {

const QLatin1String hashPrefix("sha256:");

QString hexOf(const QString &hash) {
    return hash.startsWith(hashPrefix) ? hash.mid(hashPrefix.size()) : hash;
}

QDateTime parseTime(const QString &text) {
    QDateTime time = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (time.isValid())
        time = time.toUTC();
    return time;
}

bool isInside(const QString &path, const QString &dir) {
    return QDir::cleanPath(path).startsWith(QDir::cleanPath(dir) + QLatin1Char('/'));
}

bool hardLink(const QString &from, const QString &to) {
    return ::link(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
}

Error storeError(const QString &message) {
    return makeError(QStringLiteral("internal"), message);
}

// The short lock of a key record's change, held for one read-and-write (the store's records.lock, beside the keys): two runs that make
// the same key (each missed it before the other stored) or use it at once each add their own use, and neither may write over the other's.
// It blocks: every holder is quick. Nothing else is taken while it is held but the record's own files.
class RecordGuard {
public:
    explicit RecordGuard(const QString &root) {
        QDir().mkpath(root);
        m_fd = ::open(QFile::encodeName(root + QStringLiteral("/records.lock")).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (m_fd >= 0)
            while (::flock(m_fd, LOCK_EX) != 0 && errno == EINTR) {
            }
    }
    ~RecordGuard() {
        if (m_fd >= 0)
            ::close(m_fd);
    }
    RecordGuard(const RecordGuard &) = delete;
    RecordGuard &operator=(const RecordGuard &) = delete;

private:
    int m_fd = -1;
};

} // namespace

// One key record. An output is tagged by what it is:
//   {"value": <json>}
//   {"media": <handle without path>, "blob": "<hex>.<ext>"}   a file in blobs/
//   {"media": <handle without path>, "path": "/abs/file"}     a file elsewhere
//   {"data": <handle without path>, "blob" | "path": ...}
//   {"list": [<tagged>, ...]}
struct ResultCache::Record {
    QString key;
    QString type;
    QJsonObject outputs;
    QMap<QString, qint64> blobs; // file name in blobs/ -> bytes
    QDateTime lastUsed;
    QList<UsedBy> usedBy;
    QStringList madeWith; // the marks of the host files not verified that made it (host_models.h hostFileMark)
    bool dropped = false; // one of them was dropped while the record was frozen: it goes with its last holder, however long that is

    qint64 size() const {
        qint64 total = 0;
        for (qint64 bytes : blobs)
            total += bytes;
        return total;
    }

    QJsonObject toJson() const {
        QJsonObject sizes;
        for (auto it = blobs.begin(); it != blobs.end(); ++it)
            sizes.insert(it.key(), it.value());
        QJsonArray users;
        for (const UsedBy &by : usedBy)
            users.append(QJsonObject{{"workflow", by.workflow}, {"node", by.node}});
        QJsonObject json{{"key", key},         {"type", type},   {"outputs", outputs},
                         {"sizes", sizes},     {"size", size()}, {"last_used", isoTime(lastUsed)},
                         {"used_by", users}};
        if (!madeWith.isEmpty())
            json.insert("made_with", QJsonArray::fromStringList(madeWith));
        if (dropped)
            json.insert("dropped", true);
        return json;
    }

    static Record fromJson(const QJsonObject &json) {
        Record record;
        record.key = json.value("key").toString();
        record.type = json.value("type").toString();
        record.outputs = json.value("outputs").toObject();
        const QJsonObject sizes = json.value("sizes").toObject();
        for (auto it = sizes.begin(); it != sizes.end(); ++it)
            record.blobs.insert(it.key(), qint64(it.value().toDouble()));
        record.lastUsed = parseTime(json.value("last_used").toString());
        for (const QJsonValue &user : json.value("used_by").toArray())
            record.usedBy.append(UsedBy{user.toObject().value("workflow").toString(),
                                        user.toObject().value("node").toString()});
        for (const QJsonValue &mark : json.value("made_with").toArray())
            record.madeWith.append(mark.toString());
        record.dropped = json.value("dropped").toBool();
        return record;
    }
};

QString cacheKey(const KeyParts &parts) {
    QJsonObject pack{{"id", parts.pack}};
    if (!parts.packVersion.isEmpty())
        pack.insert("version", parts.packVersion);
    QJsonObject what{{"type", parts.type},
                     {"version", parts.version.toString()},
                     {"pack", pack},
                     {"inputs", parts.inputs}};
    if (!parts.engine.isEmpty() || !parts.model.isEmpty())
        what.insert("provider", QJsonObject{{"engine", parts.engine}, {"model", parts.model}});
    if (!parts.extra.isEmpty())
        what.insert("extra", parts.extra);
    if (!parts.run.isEmpty())
        what.insert("run", parts.run);
    return canonicalHash(what);
}

QString ResultCache::defaultRoot() {
    return cacheDir() + QStringLiteral("/results");
}

ResultCache::ResultCache(QString root) : ResultCache(std::move(root), Options{}) {}

ResultCache::ResultCache(QString root, Options options) : m_root(std::move(root)), m_options(std::move(options)) {}

QString ResultCache::keyPath(const QString &key) const {
    return m_root + QStringLiteral("/keys/") + hexOf(key) + QStringLiteral(".json");
}

QString ResultCache::frozenDir(const QString &key) const {
    return m_root + QStringLiteral("/frozen/") + hexOf(key);
}

QString ResultCache::blobsDir() const { return m_root + QStringLiteral("/blobs"); }

QDateTime ResultCache::now() const {
    return utcNow(m_options.clock);
}

std::optional<ResultCache::Record> ResultCache::read(const QString &key) const {
    // A record that is missing or corrupt is no record: the node runs again and
    // writes a good one.
    const Result<QJsonObject> object = readJsonObject(keyPath(key));
    if (!object)
        return std::nullopt;
    Record record = Record::fromJson(object.value());
    if (record.key.isEmpty())
        return std::nullopt;
    return record;
}

bool ResultCache::write(const Record &record) const {
    return QDir().mkpath(m_root + QStringLiteral("/keys")) && writeJsonFile(keyPath(record.key), record.toJson()).isEmpty();
}

QList<ResultCache::Record> ResultCache::records() const {
    QList<Record> all;
    const QDir dir(m_root + QStringLiteral("/keys"));
    for (const QString &name : dir.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name)) {
        const std::optional<Record> record = read(hashPrefix + name.chopped(5));
        if (record)
            all.append(*record);
    }
    std::sort(all.begin(), all.end(), [](const Record &a, const Record &b) {
        return a.lastUsed != b.lastUsed ? a.lastUsed < b.lastUsed : a.key < b.key;
    });
    return all;
}

bool ResultCache::removeUnlessFrozen(const QString &key) const {
    if (isFrozen(key))
        return false;
    QFile::remove(keyPath(key));
    return true;
}

namespace {
QString droppedPath(const QString &root, const QString &mark) {
    return root + QStringLiteral("/dropped/") + QString::fromLatin1(QCryptographicHash::hash(mark.toUtf8(), QCryptographicHash::Sha256).toHex());
}
} // namespace

bool ResultCache::isDropped(const QString &mark) const {
    const QFileInfo tombstone(droppedPath(m_root, mark));
    return tombstone.exists() && tombstone.lastModified().daysTo(QDateTime::currentDateTime()) < kDroppedDays;
}

ResultCache::Dropped ResultCache::dropMadeWith(const QString &mark) {
    Dropped dropped;
    if (mark.isEmpty())
        return dropped;
    // The tombstone first, then the records: a store that writes its record meanwhile finds the tombstone after it (store()), or this scan
    // finds its record.
    QDir().mkpath(m_root + QStringLiteral("/dropped"));
    for (const QFileInfo &old : QDir(m_root + QStringLiteral("/dropped")).entryInfoList(QDir::Files))
        if (old.lastModified().daysTo(QDateTime::currentDateTime()) >= kDroppedDays)
            QFile::remove(old.absoluteFilePath());
    QFile tombstone(droppedPath(m_root, mark));
    if (tombstone.open(QIODevice::WriteOnly | QIODevice::Truncate))
        tombstone.write(mark.toUtf8());
    tombstone.close();
    for (const Record &record : records()) {
        if (!record.madeWith.contains(mark))
            continue;
        if (removeUnlessFrozen(record.key)) {
            dropped.keys << record.key;
            continue;
        }
        ++dropped.frozenKept;
        // The record as it is on disk now, under the short lock every other change of a record takes (store, lookup): a lookup that read it
        // before and writes it after would put it back without the flag.
        const RecordGuard guard(m_root);
        if (std::optional<Record> kept = read(record.key)) {
            kept->dropped = true;
            write(*kept);
        }
    }
    return dropped; // their blobs go with the next garbage collection, as an evicted record's do
}

Result<Values> ResultCache::store(const QString &key, const QString &nodeType, const Values &outputs,
                                  const QString &nodeDir, const UsedBy &by, FileHashes &hashes, const QStringList &madeWith) {
    if (!QDir().mkpath(blobsDir()))
        return storeError(QStringLiteral("Cannot create %1.").arg(blobsDir()));

    Record record;
    record.key = key;
    record.type = nodeType;
    record.lastUsed = now();
    record.usedBy.append(by);
    record.madeWith = madeWith;

    // Puts the file where it is to stay and fills in `tagged`; gives the
    // path the value passed on carries.
    auto place = [&](const QString &path, const QString &hash, QJsonObject &tagged) -> Result<QString> {
        if (path.isEmpty() || hash.isEmpty())
            return storeError(QStringLiteral("An output file has no path or no hash."));
        if (isInside(path, blobsDir())) {
            const QFileInfo info(path);
            record.blobs.insert(info.fileName(), info.size());
            tagged.insert("blob", info.fileName());
            return path;
        }
        if (!isInside(path, nodeDir)) {
            tagged.insert("path", path);
            return path;
        }
        const QString suffix = QFileInfo(path).suffix().toLower();
        const QString name = suffix.isEmpty() ? hexOf(hash) : hexOf(hash) + QLatin1Char('.') + suffix;
        const QString blob = blobsDir() + QLatin1Char('/') + name;
        // The same content is the same blob: one that is there already, or that another run stores while this one
        // moves its file (QFile::rename never replaces), is the one wanted, and this file only goes.
        bool moved = false;
        if (!QFile::exists(blob)) {
            if (m_options.beforeBlobMove)
                m_options.beforeBlobMove(blob);
            moved = QFile::rename(path, blob);
            if (!moved && !QFile::exists(blob))
                return storeError(QStringLiteral("Cannot move %1 into the result cache.").arg(path));
        }
        if (moved)
            QFile::setPermissions(blob, QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther);
        else if (!QFile::remove(path))
            return storeError(QStringLiteral("Cannot replace %1.").arg(path));
        // The run folder keeps the file under its old name (9.7). On another
        // filesystem a hard link cannot be made, so a copy stands in.
        if (!hardLink(blob, path) && !QFile::copy(blob, path))
            return storeError(QStringLiteral("Cannot link %1 into the run folder.").arg(path));
        hashes.remember(blob, hash);
        record.blobs.insert(name, QFileInfo(blob).size());
        tagged.insert("blob", name);
        return blob;
    };

    std::function<Result<Value>(const Value &, QJsonObject &)> convert =
        [&](const Value &value, QJsonObject &tagged) -> Result<Value> {
        if (value.isMedia()) {
            const MediaHandle handle = value.media();
            const Result<QString> path = place(handle.path(), handle.hash(), tagged);
            if (!path)
                return path.error();
            const MediaHandle placed = handle.atPath(path.value());
            QJsonObject json = placed.toJson();
            json.remove("path");
            tagged.insert("media", json);
            return Value(placed);
        }
        if (isRemoteData(value)) { // kept on its host (engine/remote_data.h): no file here; the scheduler checks the host has it before use
            tagged.insert("data", value.json().toObject());
            return value;
        }
        if (value.isData()) {
            QJsonObject handle = value.json().toObject();
            const QString from = handle.value("path").toString();
            if (!handle.contains("hash"))
                handle.insert("hash", hashes.hash(from));
            const Result<QString> path = place(from, handle.value("hash").toString(), tagged);
            if (!path)
                return path.error();
            QJsonObject json = handle;
            json.remove("path");
            tagged.insert("data", json);
            handle.insert("path", path.value());
            return Value(QJsonValue(handle));
        }
        if (value.isList()) {
            QJsonArray list;
            QList<Value> items;
            for (const Value &item : value.items()) {
                QJsonObject taggedItem;
                const Result<Value> converted = convert(item, taggedItem);
                if (!converted)
                    return converted.error();
                list.append(taggedItem);
                items.append(converted.value());
            }
            tagged.insert("list", list);
            return Value::list(items);
        }
        tagged.insert("value", value.json());
        return value;
    };

    Values placed;
    for (auto it = outputs.begin(); it != outputs.end(); ++it) {
        if (it.value().isEmpty())
            continue;
        QJsonObject tagged;
        const Result<Value> converted = convert(it.value(), tagged);
        if (!converted)
            return converted.error();
        record.outputs.insert(it.key(), tagged);
        placed.insert(it.key(), converted.value());
    }
    {
        // Another run that made the same key meanwhile has its use in the record already: it stays.
        const RecordGuard guard(m_root);
        if (const std::optional<Record> there = read(key)) {
            QList<UsedBy> uses = there->usedBy;
            for (const UsedBy &use : std::as_const(record.usedBy))
                if (!uses.contains(use))
                    uses.append(use);
            record.usedBy = uses;
        }
        if (!write(record))
            return storeError(QStringLiteral("Cannot write the cache record %1.").arg(keyPath(key)));
    }
    // Made with a host's file that has turned out not to be the workflow's (#814): not kept. Checked after the write, so a drop under way
    // either sees this record or wrote its tombstone before this check.
    if (std::any_of(madeWith.cbegin(), madeWith.cend(), [this](const QString &mark) { return isDropped(mark); }))
        removeUnlessFrozen(key);
    return placed;
}

std::optional<Values> ResultCache::resolve(const Record &record, FileHashes &hashes) const {
    auto pathOf = [&](const QJsonObject &tagged, const QString &hash) -> QString {
        if (tagged.contains("blob")) {
            const QString path = blobsDir() + QLatin1Char('/') + tagged.value("blob").toString();
            return QFile::exists(path) ? path : QString();
        }
        // A file outside the store counts only while it has the same content.
        const QString path = tagged.value("path").toString();
        return !path.isEmpty() && QFile::exists(path) && hashes.hash(path) == hash ? path : QString();
    };

    std::function<std::optional<Value>(const QJsonObject &)> revive =
        [&](const QJsonObject &tagged) -> std::optional<Value> {
        if (tagged.contains("media")) {
            QJsonObject handle = tagged.value("media").toObject();
            const QString path = pathOf(tagged, handle.value("hash").toString());
            if (path.isEmpty())
                return std::nullopt;
            handle.insert("path", path);
            const Result<MediaHandle> media = MediaHandle::fromJson(handle);
            if (!media)
                return std::nullopt;
            return Value(media.value());
        }
        if (tagged.contains("data")) {
            QJsonObject handle = tagged.value("data").toObject();
            if (isRemoteData(handle))
                return Value(QJsonValue(handle));
            const QString path = pathOf(tagged, handle.value("hash").toString());
            if (path.isEmpty())
                return std::nullopt;
            handle.insert("path", path);
            return Value(QJsonValue(handle));
        }
        if (tagged.contains("list")) {
            QList<Value> items;
            for (const QJsonValue &item : tagged.value("list").toArray()) {
                const std::optional<Value> value = revive(item.toObject());
                if (!value)
                    return std::nullopt;
                items.append(*value);
            }
            return Value::list(items);
        }
        return Value(tagged.value("value"));
    };

    Values outputs;
    for (auto it = record.outputs.begin(); it != record.outputs.end(); ++it) {
        const std::optional<Value> value = revive(it.value().toObject());
        if (!value)
            return std::nullopt;
        outputs.insert(it.key(), *value);
    }
    return outputs;
}

std::optional<Values> ResultCache::peek(const QString &key, FileHashes &hashes) const {
    const std::optional<Record> record = read(key);
    if (!record)
        return std::nullopt;
    return resolve(*record, hashes);
}

std::optional<Values> ResultCache::lookup(const QString &key, const UsedBy &by, FileHashes &hashes) {
    std::optional<Record> record = read(key);
    if (!record)
        return std::nullopt;
    const std::optional<Values> outputs = resolve(*record, hashes);
    if (!outputs) {
        removeUnlessFrozen(key); // a frozen one's file may be away for a while (a drive not mounted)
        return std::nullopt;
    }
    if (m_options.beforeLookupWrite)
        m_options.beforeLookupWrite(key);
    {
        // The record as it is now, not as it was read: another run may have added its use since.
        const RecordGuard guard(m_root);
        const std::optional<Record> there = read(key);
        Record changed = there ? *there : *record;
        changed.lastUsed = now();
        if (!changed.usedBy.contains(by))
            changed.usedBy.append(by);
        write(changed);
        record = changed;
    }
    // A drop of the host files that made it, under way between the read and the write, wrote its tombstone before it looked for
    // records: this one is not kept, as store() does (the result in hand was served, as it was resolved).
    if (std::any_of(record->madeWith.cbegin(), record->madeWith.cend(), [this](const QString &mark) { return isDropped(mark); }))
        removeUnlessFrozen(key);
    return outputs;
}

bool ResultCache::contains(const QString &key) const { return QFile::exists(keyPath(key)); }

bool ResultCache::isKey(const QString &key) {
    static const QRegularExpression shape(QStringLiteral("\\Asha256:[0-9a-f]{64}\\z"));
    return shape.match(key).hasMatch();
}

namespace {

// A holder's file that cannot be read is named by itself, so it can still be let go.
const QLatin1Char unreadable('?');

QString holderFile(const QString &dir, const QString &id) {
    if (id.startsWith(unreadable))
        return dir + QLatin1Char('/') + QString(id.mid(1)).remove(QLatin1Char('/'));
    return dir + QLatin1Char('/') + QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// The files of a key's folder that are holders, not what a writer that died left beside them.
QStringList holderFiles(const QString &dir) {
    static const QRegularExpression shape(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    return QDir(dir).entryList(QDir::Files, QDir::Name).filter(shape);
}

QByteArray contentOf(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(64 * 1024) : QByteArray();
}

} // namespace

bool ResultCache::hold(const QString &key, const Holder &holder) {
    if (!isKey(key) || !contains(key))
        return false;
    const QString dir = frozenDir(key), path = holderFile(dir, holder.id);
    const QByteArray text = QJsonDocument(QJsonObject{{"holder", holder.id}, {"note", holder.note}}).toJson(QJsonDocument::Compact);
    const QByteArray there = contentOf(path);
    bool held = there == text || (!holder.renews && QJsonDocument::fromJson(there).object().value("holder").toString() == holder.id);
    // The last holder before this one can take the folder away between the two steps: again.
    for (int tries = 0; !held && tries < 3; ++tries) {
        QFile file(path); // no sync to disk: an edit does not wait for it
        held = QDir().mkpath(dir) && file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    }
    // An eviction that looked before the file was there may have removed the record since.
    if (held && !contains(key)) {
        letGo(key, holder.id);
        return false;
    }
    return held;
}

void ResultCache::letGo(const QString &key, const QString &holderId) {
    if (!isKey(key) || !QFile::remove(holderFile(frozenDir(key), holderId)))
        return;
    QDir().rmdir(frozenDir(key)); // fails, as it should, while another holds it
    const std::optional<Record> record = read(key);
    if (record && (record->dropped || std::any_of(record->madeWith.cbegin(), record->madeWith.cend(), [this](const QString &mark) { return isDropped(mark); })))
        removeUnlessFrozen(key);
}

QList<Holder> ResultCache::holders(const QString &key) const {
    QList<Holder> list;
    if (!isKey(key))
        return list;
    const QString dir = frozenDir(key);
    for (const QString &name : holderFiles(dir)) {
        const QJsonObject json = QJsonDocument::fromJson(contentOf(dir + QLatin1Char('/') + name)).object();
        const QString id = json.value("holder").toString();
        list.append(Holder{id.isEmpty() ? unreadable + name : id, json.value("note").toString()});
    }
    return list;
}

namespace {
// The host of the first file of a tagged output that stays on one (isRemoteData), else empty.
QString keptHost(const QJsonObject &tagged) {
    if (const QJsonObject handle = tagged.value("data").toObject(); isRemoteData(handle))
        return handle.value("remote").toObject().value("instance").toString();
    for (const QJsonValue &item : tagged.value("list").toArray())
        if (const QString host = keptHost(item.toObject()); !host.isEmpty())
            return host;
    return {};
}
} // namespace

CacheEntry ResultCache::describe(const Record &record) const {
    CacheEntry entry;
    entry.key = record.key;
    entry.type = record.type;
    entry.size = record.size();
    entry.lastUsed = record.lastUsed;
    entry.usedBy = record.usedBy;
    entry.frozen = isFrozen(record.key);
    for (auto it = record.outputs.begin(); it != record.outputs.end() && entry.keptOn.isEmpty(); ++it)
        entry.keptOn = keptHost(it.value().toObject());
    return entry;
}

std::optional<CacheEntry> ResultCache::entryOf(const QString &key) const {
    const std::optional<Record> record = read(key);
    return record ? std::optional<CacheEntry>(describe(*record)) : std::nullopt;
}

bool ResultCache::isFrozen(const QString &key) const { return isKey(key) && !holderFiles(frozenDir(key)).isEmpty(); }

QStringList ResultCache::frozen() const {
    QStringList keys;
    for (const QString &name : QDir(m_root + QStringLiteral("/frozen")).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
        if (const QString key = hashPrefix + name; isFrozen(key))
            keys.append(key);
    return keys;
}

QList<CacheEntry> ResultCache::entries() const {
    QList<CacheEntry> entries;
    for (const Record &record : records())
        entries.append(describe(record));
    return entries;
}

qint64 ResultCache::size() const {
    qint64 total = 0;
    for (const QFileInfo &info : QDir(blobsDir()).entryInfoList(QDir::Files))
        total += info.size();
    return total;
}

int ResultCache::blobCount() const {
    return int(QDir(blobsDir()).entryList(QDir::Files).size());
}

QStringList ResultCache::evict() {
    qint64 total = size();
    if (m_options.limitBytes <= 0 || total <= m_options.limitBytes) {
        forgetEvictDueIfFits();
        return {};
    }
    const QList<Record> all = records();
    QHash<QString, int> references;
    for (const Record &record : all)
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it)
            ++references[it.key()];

    QStringList removed;
    for (const Record &record : all) {
        if (total <= m_options.limitBytes)
            break;
        if (!removeUnlessFrozen(record.key))
            continue;
        removed.append(record.key);
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it) {
            if (--references[it.key()] > 0)
                continue;
            const QString blob = blobsDir() + QLatin1Char('/') + it.key();
            const qint64 bytes = QFileInfo(blob).size();
            if (QFile::remove(blob))
                total -= bytes;
        }
    }
    forgetEvictDueIfFits();
    return removed;
}

// The marker says the store is far over its limit: it goes wherever the store has been brought under it. A store that has no limit
// here is over none.
void ResultCache::forgetEvictDueIfFits() const {
    if (m_options.limitBytes <= 0 || size() <= m_options.limitBytes)
        QFile::remove(evictDuePath());
}

QString ResultCache::evictDuePath() const { return QFileInfo(m_root).absoluteDir().filePath(QStringLiteral("evict.due")); }

QStringList ResultCache::evictAtRunEnd(RwLock &store) {
    store.release();
    const RwLock::Alone got = store.tryAlone();
    if (got == RwLock::Alone::Cannot) {
        // A lock that cannot be had says nobody can hold the store against anyone, and nobody could ever take it alone to settle a marker:
        // no marker, and one that is there goes, or a run of a lane would wait for it for ever (spec 10.6).
        QFile::remove(evictDuePath());
        return {};
    }
    if (got == RwLock::Alone::Held) {
        if (m_options.limitBytes > 0 && size() > 2 * m_options.limitBytes) {
            QFile due(evictDuePath());
            if (QDir().mkpath(QFileInfo(due).absolutePath()) && due.open(QIODevice::WriteOnly))
                due.write(QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toUtf8());
        }
        return {};
    }
    const QStringList removed = evict();
    QFile::remove(evictDuePath());
    store.release();
    return removed;
}

bool ResultCache::settleEvictDue() {
    if (!QFile::exists(evictDuePath()))
        return true;
    RwLock alone(RwLock::storePathFor(m_root));
    const RwLock::Alone got = alone.tryAlone();
    if (got == RwLock::Alone::Cannot) { // the store cannot be locked: no run is held back for it, and nothing is evicted (spec 10.6)
        QFile::remove(evictDuePath());
        return true;
    }
    if (got != RwLock::Alone::Taken)
        return false;
    evict();
    QFile::remove(evictDuePath()); // whether or not it brought the store under its limit: nothing more can be evicted now
    return true;
}

QStringList ResultCache::clear(const QString &workflow, const QString &node) {
    return clearMatching(ClearFilter{workflow, node, {}}, false).keys;
}

ResultCache::Cleared ResultCache::clearMatching(const ClearFilter &filter, bool dryRun) {
    const QList<Record> all = records();
    QList<Record> trimmed; // records that only lose some of their `used_by`
    QList<Record> removed;
    for (const Record &record : all) {
        if (isFrozen(record.key))
            continue;
        if (filter.usedBefore.isValid() && !(record.lastUsed < filter.usedBefore))
            continue;
        QList<UsedBy> kept;
        for (const UsedBy &by : record.usedBy) {
            const bool matches = (filter.workflow.isEmpty() || by.workflow == filter.workflow)
                                 && (filter.node.isEmpty() || by.node == filter.node);
            if (!matches)
                kept.append(by);
        }
        if (kept.isEmpty()) {
            removed.append(record);
        } else if (kept.size() != record.usedBy.size()) {
            Record changed = record;
            changed.usedBy = kept;
            trimmed.append(changed);
        }
    }

    Cleared cleared;
    // The bytes freed are the blobs no remaining record refers to.
    QHash<QString, int> references;
    for (const Record &record : all)
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it)
            ++references[it.key()];
    for (const Record &record : removed)
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it)
            --references[it.key()];
    QSet<QString> counted;
    for (const Record &record : removed) {
        cleared.keys.append(record.key);
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it)
            if (references.value(it.key()) <= 0 && !counted.contains(it.key())) {
                counted.insert(it.key());
                cleared.bytes += it.value();
            }
    }
    cleared.keys.sort();
    if (dryRun)
        return cleared;

    for (const Record &record : trimmed)
        write(record);
    for (const Record &record : removed)
        if (!removeUnlessFrozen(record.key))
            cleared.keys.removeOne(record.key);
    // What was cleared goes at once; clearing is how a person frees space.
    if (!removed.isEmpty())
        removeUnreferencedBlobs(QDateTime());
    forgetEvictDueIfFits();
    return cleared;
}

void ResultCache::removeUnreferencedBlobs(const QDateTime &olderThan) const {
    QSet<QString> referenced;
    for (const Record &record : records())
        for (auto it = record.blobs.begin(); it != record.blobs.end(); ++it)
            referenced.insert(it.key());
    for (const QFileInfo &info : QDir(blobsDir()).entryInfoList(QDir::Files)) {
        if (referenced.contains(info.fileName()))
            continue;
        if (olderThan.isValid() && info.lastModified() >= olderThan)
            continue;
        QFile::remove(info.absoluteFilePath());
    }
}

void ResultCache::collectGarbage() {
    for (const Record &record : records()) {
        bool whole = true;
        std::function<void(const QJsonObject &)> check = [&](const QJsonObject &tagged) {
            if (tagged.contains("blob"))
                whole = whole && QFile::exists(blobsDir() + QLatin1Char('/') + tagged.value("blob").toString());
            else if (tagged.contains("path"))
                whole = whole && QFile::exists(tagged.value("path").toString());
            for (const QJsonValue &item : tagged.value("list").toArray())
                check(item.toObject());
        };
        for (auto it = record.outputs.begin(); it != record.outputs.end(); ++it)
            check(it.value().toObject());
        if (!whole)
            removeUnlessFrozen(record.key);
    }
    removeUnreferencedBlobs(now().addSecs(-gracePeriodSeconds));
    forgetEvictDueIfFits();
}

} // namespace fugue
