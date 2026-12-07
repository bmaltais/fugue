#pragma once

// The light check the Providers page makes when it opens: one describe for each service on this computer or the person's own network
// (engine/provider_check.h says which), so a line can say Online or Not answering instead of "Ready".
//
// Bounded and quiet: each describe has a deadline (kDeadlineMs) and then counts as unanswered, an answer is kept for kFreshMs and not asked
// again in that time (a window that is reopened, or a list that is reloaded, asks nothing), one describe at a time per service, and the
// UI is never waited on: the line says "Checking…" and changes when the answer comes. An ssh host is never asked here.

#include <QHash>
#include <QObject>
#include <QString>

#include <functional>
#include <memory>

#include "engine/provider_check.h"

namespace fugue {

class ProviderChecker : public QObject {
    Q_OBJECT

public:
    static constexpr int kDeadlineMs = 6000; // how long a service has to answer
    static constexpr qint64 kFreshMs = 60 * 1000;

    // What asks the service (default: createProvider, then describe) and the clock (default: now); a test gives fakes.
    using Describe = std::function<void(const ProviderInstance &, Reply<Description>)>;
    explicit ProviderChecker(QObject *parent = nullptr);
    void setDescribe(Describe describe) { m_describe = std::move(describe); }
    void setDeadline(int ms) { m_deadlineMs = ms; }
    void setClock(std::function<qint64()> clock) { m_clock = std::move(clock); }

    // Asks every entry of `instances` that isCheckedOnOpen and has no fresh answer (or all of them, with `force`: the Test button).
    void check(const QList<ProviderInstance> &instances, bool force = false);
    // What is known of this entry now: NotChecked when nothing was asked for this name, address and key, Checking while it is asked.
    ProviderCheck of(const ProviderInstance &instance) const;

signals:
    void changed();

private:
    struct Entry {
        QString key; // name, address and key: another one is another service
        ProviderCheck check;
        quint64 asking = 0; // the ask in flight, 0 for none
    };
    qint64 now() const;
    void finish(const QString &name, quint64 ask, const Result<Description> &described);

    Describe m_describe;
    std::function<qint64()> m_clock;
    QHash<QString, Entry> m_entries;
    quint64 m_asks = 0;
    int m_deadlineMs = kDeadlineMs;
};

} // namespace fugue
