#include "settings/cache_model.h"

#include <QCoreApplication>
#include <QPointer>
#include <QThread>

#include <algorithm>
#include <utility>

#include "engine/freeze.h"
#include "engine/model_download.h"
#include "engine/paths.h"
#include "engine/result_cache.h"

namespace fugue {

namespace {

QString titleOf(CacheKind kind) {
    switch (kind) {
    case CacheKind::Results: return QObject::tr("Results");
    case CacheKind::Thumbnails: return QObject::tr("Image previews");
    case CacheKind::Runs: return QObject::tr("Run history");
    }
    return {};
}

// What clearing a kind loses, in the words a person uses.
QString lostBy(CacheKind kind) {
    switch (kind) {
    case CacheKind::Results:
        return QObject::tr("Every node that was run will run again the next time, so what took minutes takes minutes again. "
                           "Frozen results and your saved pictures are kept.");
    case CacheKind::Thumbnails:
        return QObject::tr("Nothing is lost for good. Pictures on the canvas show again after the next run, "
                           "which is quick for nodes whose results are kept.");
    case CacheKind::Runs:
        return QObject::tr("The history of past runs (their events and working files) is gone. Results, saved pictures "
                           "and any run that is going or waiting are kept.");
    }
    return {};
}

// What clearing everything loses: the three kinds' losses in one sentence.
QString lostByAll() {
    return QObject::tr("Every node that was run will run again the next time, so what took minutes takes minutes again. "
                       "Pictures on the canvas show again after the next run, and the history of past runs is gone. "
                       "Frozen results, your saved pictures and any run that is going or waiting are kept.");
}

QString day(const QDateTime &time) { return time.toLocalTime().toString(QStringLiteral("yyyy-MM-dd")); }

QString detailOf(const KindUsage &usage) {
    QStringList parts;
    switch (usage.kind) {
    case CacheKind::Results:
        parts << QObject::tr("%n results", nullptr, usage.items);
        parts << (usage.limit > 0 ? QObject::tr("limit %1").arg(sizeText(usage.limit)) : QObject::tr("no limit"));
        break;
    case CacheKind::Thumbnails:
        parts << QObject::tr("%n pictures", nullptr, usage.items);
        parts << (usage.limit > 0 ? QObject::tr("limit %1").arg(sizeText(usage.limit)) : QObject::tr("no limit"));
        break;
    case CacheKind::Runs:
        parts << QObject::tr("%n runs", nullptr, usage.items);
        break;
    }
    if (usage.items > 0 && usage.oldest.isValid())
        parts << QObject::tr("oldest %1").arg(day(usage.oldest));
    if (usage.protectedItems > 0)
        parts << (usage.kind == CacheKind::Results ? QObject::tr("%n frozen", nullptr, usage.protectedItems)
                                                   : QObject::tr("%n going or waiting", nullptr, usage.protectedItems));
    return parts.join(QStringLiteral(" · "));
}

} // namespace

CacheModel::CacheModel(QObject *parent) : CacheModel(CacheFolders::standard(), parent) {}

CacheModel::CacheModel(CacheFolders folders, QObject *parent) : QObject(parent), m_folders(std::move(folders)) {
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &CacheModel::cleanAutomatically);
}

CacheModel::~CacheModel() {
    *m_stop = true;
    if (m_lookThread)
        m_lookThread->wait(200); // one that goes on ends at its next holder; one stuck on a stalled drive is left behind
    waitIdle();
}

void CacheModel::waitIdle() {
    while (!m_threads.isEmpty()) {
        QThread *thread = m_threads.takeFirst();
        thread->wait();
        QCoreApplication::sendPostedEvents(this);
    }
    QCoreApplication::sendPostedEvents(this);
}

// Runs `work()` on a thread of its own and `done(result)` back here.
template <class Work, class Done>
void CacheModel::work(Work job, Done done) {
    ++m_working;
    if (m_working == 1)
        emit busyChanged();
    const QPointer<CacheModel> self(this);
    QThread *thread = QThread::create([self, job, done]() mutable {
        auto result = job();
        if (!self)
            return;
        QMetaObject::invokeMethod(self.data(), [self, done, result]() mutable {
            if (!self)
                return;
            done(result);
            if (--self->m_working == 0)
                emit self->busyChanged();
        }, Qt::QueuedConnection);
    });
    m_threads.append(thread);
    connect(thread, &QThread::finished, this, [this, thread] {
        m_threads.removeOne(thread);
        thread->deleteLater();
    });
    thread->start();
}

template <class Look, class Done>
void CacheModel::startLook(Look look, Done done) {
    m_looking = true;
    emit lookingChanged();
    const auto result = std::make_shared<decltype(look(*m_stop))>();
    QThread *thread = QThread::create([look, result, stop = m_stop] { *result = look(*stop); });
    m_lookThread = thread;
    // The thread is nobody's child: it outlives this model when its drive stalls.
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this, result, done] {
        m_looking = false;
        done(*result);
        emit lookingChanged();
        if (std::exchange(m_lookAgain, false))
            lookAtFrozen();
    });
    thread->start();
}

namespace {
struct FrozenLeft {
    QStringList keys; // the frozen results nothing holds any more
    qint64 bytes = 0;
};

// Those that may be offered for release. A key whose record is gone protects nothing and is not a result.
QList<FrozenResult> frozenLeftIn(const ResultCache &cache, const QSet<QString> &open, const std::atomic<bool> &stop) {
    QList<FrozenResult> left = frozenResults(cache, open, stateDir() + QStringLiteral("/recovery"), &stop);
    left.removeIf([](const FrozenResult &result) { return !result.hasRecord || !result.releasable(); });
    return left;
}
} // namespace

void CacheModel::lookAtFrozen() {
    if (m_looking) {
        m_lookAgain = true;
        return;
    }
    startLook(
        [root = m_folders.results, open = m_openKeys ? m_openKeys() : QSet<QString>()](const std::atomic<bool> &stop) {
            FrozenLeft left;
            for (const FrozenResult &result : frozenLeftIn(ResultCache(root), open, stop)) {
                left.keys << result.key;
                left.bytes += result.size;
            }
            return left;
        },
        [this](const FrozenLeft &left) {
            m_leftKeys = left.keys;
            m_frozenLeft = left.keys.isEmpty() ? QVariantMap() : QVariantMap{{"count", int(left.keys.size())}, {"size", sizeText(left.bytes)}};
            emit changed();
        });
}

void CacheModel::refresh() {
    lookAtFrozen();
    const CacheFolders folders = m_folders;
    work([folders] { return CacheManager(folders).status(CachePolicy::current()); },
         [this](const CacheStatus &status) {
             QVariantList list;
             for (const KindUsage &usage : status.kinds)
                 list.append(QVariantMap{{"kind", cacheKindName(usage.kind)},
                                         {"title", titleOf(usage.kind)},
                                         {"bytes", usage.bytes},
                                         {"size", sizeText(usage.bytes)},
                                         {"detail", detailOf(usage)},
                                         {"items", usage.items},
                                         {"protectedItems", usage.protectedItems},
                                         {"canClear", usage.items > usage.protectedItems}});
             m_kinds = list;
             m_total = sizeText(status.totalBytes());
             m_canClearAll = std::any_of(status.kinds.begin(), status.kinds.end(),
                                         [](const KindUsage &u) { return u.items > u.protectedItems; });
             emit changed();
             if (!m_question.isEmpty()) { // asked before the sizes were known
                 if (m_question.value("kind").toString() == QLatin1String("all"))
                     m_question.insert("size", m_total);
                 else
                     for (const QVariant &entry : std::as_const(m_kinds))
                         if (entry.toMap().value("kind") == m_question.value("kind"))
                             m_question.insert("size", entry.toMap().value("size"));
                 emit questionChanged();
             }
         });
}

void CacheModel::ask(const QString &kind) {
    if (kind == QLatin1String("frozen")) {
        if (m_frozenLeft.isEmpty() || m_looking)
            return;
        m_askedKeys = m_leftKeys;
        m_question = QVariantMap{{"kind", kind},
                                 {"title", tr("Frozen results")},
                                 {"heading", tr("Release %n frozen results?", nullptr, m_frozenLeft.value("count").toInt())},
                                 {"what", tr("%n frozen results become ordinary results again: the size limit and Clear may remove them, and a workflow that still names one "
                                             "runs the node again, with a warning, if it goes. Nothing is deleted now.", nullptr, m_frozenLeft.value("count").toInt())},
                                 {"size", m_frozenLeft.value("size")}};
        emit questionChanged();
        return;
    }
    const bool all = kind == QLatin1String("all");
    const std::optional<CacheKind> parsed = parseCacheKind(kind);
    if (!parsed && !all)
        return;
    QVariantMap question = all ? QVariantMap{{"kind", kind}, {"title", tr("Everything cached")}, {"what", lostByAll()}, {"size", m_total}}
                               : QVariantMap{{"kind", kind}, {"title", titleOf(*parsed)}, {"what", lostBy(*parsed)}, {"size", QString()}};
    if (!all)
        for (const QVariant &entry : std::as_const(m_kinds))
            if (entry.toMap().value("kind").toString() == kind)
                question.insert("size", entry.toMap().value("size"));
    m_question = question;
    emit questionChanged();
    if (m_kinds.isEmpty())
        refresh(); // the size shows once it is known
}

void CacheModel::answer(bool yes) {
    const QString kind = m_question.value("kind").toString();
    m_question.clear();
    emit questionChanged();
    if (kind == QLatin1String("frozen")) {
        if (!yes || m_looking)
            return;
        startLook(
            [root = m_folders.results, open = m_openKeys ? m_openKeys() : QSet<QString>(), asked = m_askedKeys](const std::atomic<bool> &stop) {
                ResultCache cache(root); // the ones the question counted, looked at again
                int released = 0;
                for (const FrozenResult &result : frozenLeftIn(cache, open, stop))
                    if (asked.contains(result.key)) {
                        releaseFrozen(cache, result);
                        ++released;
                    }
                return released;
            },
            [this](int released) {
                setMessage(tr("Released %n frozen results. They are ordinary results again.", nullptr, released));
                refresh();
            });
        return;
    }
    const bool all = kind == QLatin1String("all");
    const std::optional<CacheKind> parsed = parseCacheKind(kind);
    if (!yes || (!parsed && !all))
        return;
    ClearRequest request; // "all" is what `fugue cache clear --kind all` asks for
    request.kinds = all ? allCacheKinds() : QList<CacheKind>{*parsed};
    const CacheFolders folders = m_folders;
    work([folders, request] { return CacheManager(folders).clear(request); },
         [this, kind, parsed, all](const Result<ClearReport> &report) {
             if (!report) {
                 setMessage(report.errors().first().message);
             } else if (all) {
                 QStringList left;
                 for (const KindOutcome &outcome : report.value().kinds)
                     if (!outcome.skipped.isEmpty())
                         left << titleOf(outcome.kind).toLower();
                 const QString freed = sizeText(report.value().bytes());
                 setMessage(left.isEmpty() ? tr("Cleared %1 of everything cached.").arg(freed)
                                           : tr("Cleared %1. %2 left alone because a run is going; try again when it has ended.")
                                                 .arg(freed, left.join(QStringLiteral(", "))));
                 emit cleared(kind, report.value().bytes());
             } else {
                 const KindOutcome &outcome = report.value().kinds.value(0);
                 if (!outcome.skipped.isEmpty())
                     setMessage(tr("%1 was left alone: %2. Try again when the run has ended.").arg(titleOf(*parsed), outcome.skipped));
                 else
                     setMessage(tr("Cleared %1 of %2.").arg(sizeText(outcome.bytes), titleOf(*parsed).toLower()));
                 emit cleared(kind, outcome.bytes);
             }
             refresh();
         });
}

void CacheModel::setMessage(const QString &text) {
    m_message = text;
    emit messageChanged();
}

void CacheModel::startAutomatic(int firstMs, int intervalMs) {
    m_intervalMs = intervalMs;
    m_timer.start(firstMs);
}

void CacheModel::cleanAutomatically() {
    const CacheFolders folders = m_folders;
    // cleanup() takes the engine lock and leaves results and previews alone when a run holds it.
    work([folders] { return CacheManager(folders).cleanup(CachePolicy::current()); },
         [this](const ClearReport &report) {
             if (report.bytes() > 0)
                 refresh();
             if (m_intervalMs > 0)
                 m_timer.start(m_intervalMs);
         });
}

} // namespace fugue
