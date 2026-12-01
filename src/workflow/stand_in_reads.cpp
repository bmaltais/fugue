#include "workflow/stand_in_reads.h"

#include <QFileInfo>

#include <algorithm>

#include "workflow/workflows.h"

namespace fugue {

StandInReads::StandInReads(Workflows *workflows, QObject *parent) : QObject(parent), m_workflows(workflows) {}

qsizetype StandInReads::at(int number) const {
    for (qsizetype i = 0; i < m_asks.size(); ++i)
        if (m_asks.at(i).number == number)
            return i;
    return -1;
}

bool StandInReads::holds(const QString &key) const {
    return std::any_of(m_asks.cbegin(), m_asks.cend(), [&](const Ask &ask) { return ask.key == key; });
}

void StandInReads::read(const QString &key, const QList<OnDiskUse> &uses, Done done) {
    m_asks.append({++m_number, key, uses, std::move(done)});
    if (m_asks.size() == 1)
        m_percent = -1;
    next(m_number);
    emit changed();
}

void StandInReads::forget(const QString &key) {
    if (!m_asks.isEmpty() && m_asks.first().key == key)
        m_percent = -1;
    if (m_asks.removeIf([&](const Ask &ask) { return ask.key == key; }) > 0)
        emit changed();
}

void StandInReads::next(int number) {
    const qsizetype i = at(number);
    if (i < 0)
        return; // forgotten
    if (m_asks.at(i).left.isEmpty()) {
        const Ask ask = m_asks.takeAt(i);
        m_percent = i == 0 ? -1 : m_percent;
        emit changed();
        ask.done({});
        return;
    }
    const QString path = m_asks.at(i).left.first().match.path;
    m_workflows->readModel(
        this, path,
        [this, number](int percent) {
            if (at(number) != 0)
                return;
            m_percent = percent;
            emit changed();
        },
        [this, number, path](const QString &hash) {
            const qsizetype here = at(number);
            if (here < 0)
                return;
            if (hash.isEmpty()) {
                const Ask ask = m_asks.takeAt(here);
                m_percent = here == 0 ? -1 : m_percent;
                emit changed();
                ask.done(path);
                return;
            }
            m_asks[here].left.removeFirst();
            if (here == 0)
                m_percent = -1;
            next(number);
        });
}

QString StandInReads::text() const {
    if (m_asks.isEmpty() || m_asks.first().left.isEmpty())
        return {};
    const QString file = QFileInfo(m_asks.first().left.first().match.path).fileName();
    return m_percent < 0 ? tr("Waiting to read %1…").arg(file) : tr("Reading %1… %2%").arg(file).arg(m_percent);
}

} // namespace fugue
