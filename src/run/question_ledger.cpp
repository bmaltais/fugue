#include "run/question_ledger.h"

#include <algorithm>

namespace fugue {

bool QuestionLedger::isFirst(Kind kind, const QString &run) const {
    const Entry *entry = first(kind);
    return entry && entry->run == run;
}

const QuestionLedger::Entry *QuestionLedger::first(Kind kind) const {
    for (const Entry &entry : m_entries)
        if (entry.kind == kind)
            return &entry;
    return nullptr;
}

void QuestionLedger::offer(Kind kind, const QString &run, const QJsonValue &payload, int revision) {
    for (Entry &entry : m_entries)
        if (entry.kind == kind && entry.run == run) {
            entry.payload = payload;
            entry.revision = revision;
            if (isFirst(kind, run))
                emit changed(kind);
            return;
        }
    if (kind != Kind::Download && kind != Kind::Addon) { // these are asked again after an answer: a failed install offers itself once more
        const auto done = m_answered.find({kind, run});
        if (done != m_answered.end() && revision <= done->second)
            return;
    }
    const bool wasEmpty = first(kind) == nullptr;
    Entry entry;
    entry.kind = kind;
    entry.run = run;
    entry.payload = payload;
    entry.revision = revision;
    m_entries.append(entry);
    if (wasEmpty)
        emit changed(kind);
}

QuestionLedger::Entry QuestionLedger::takeFirst(Kind kind) {
    for (qsizetype i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].kind != kind)
            continue;
        const Entry entry = m_entries.takeAt(i);
        if (kind != Kind::Download && kind != Kind::Addon)
            m_answered[{kind, entry.run}] = entry.revision;
        emit changed(kind);
        return entry;
    }
    return {};
}

void QuestionLedger::noteDownloading(const QString &run, const QJsonObject &event) {
    for (Entry &entry : m_entries)
        if (entry.kind == Kind::Download && entry.run == run) {
            entry.inProgress = true;
            entry.progress = event;
            if (event.value("stage").toString() != QLatin1String("hashing")) { // fetching or uploading: bytes move
                const QString which = event.value("stage").toString() + QString::number(event.value("index").toInt());
                if (which != entry.rateFor) { // another file or another stage: its own average
                    entry.rateFor = which;
                    entry.rate.reset();
                }
                entry.rate.add(m_clock.elapsed(), qint64(event.value("received").toDouble()));
                entry.speedText = formatDownloadProgress({}, qint64(event.value("received").toDouble()), qint64(event.value("total").toDouble()),
                                                         entry.rate.bytesPerSecond());
            } else {
                entry.rate.reset();
                entry.rateFor.clear();
                entry.speedText.clear();
            }
            if (isFirst(Kind::Download, run))
                emit changed(Kind::Download);
            return;
        }
}

void QuestionLedger::leftWaiting(const QString &run) {
    for (qsizetype i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].kind == Kind::Download && m_entries[i].run == run) {
            const bool shown = isFirst(Kind::Download, run);
            m_entries.removeAt(i);
            if (shown)
                emit changed(Kind::Download);
            return;
        }
}

void QuestionLedger::finished(const QString &run) {
    for (auto it = m_answered.begin(); it != m_answered.end();)
        it = it->first.second == run ? m_answered.erase(it) : std::next(it);
    for (const Kind kind : {Kind::Remote, Kind::Budget, Kind::Download, Kind::Addon}) {
        const bool shown = isFirst(kind, run);
        const qsizetype before = m_entries.size();
        m_entries.removeIf([&](const Entry &entry) { return entry.kind == kind && entry.run == run; });
        if (shown && m_entries.size() != before)
            emit changed(kind);
    }
}

} // namespace fugue
