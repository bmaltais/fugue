#include "settings/provider_checker.h"

#include <QDateTime>
#include <QPointer>
#include <QTimer>

#include "engine/omarchy_provider.h"

namespace fugue {

namespace {

QString keyOf(const ProviderInstance &instance) { return instance.name + QLatin1Char('\n') + instance.address + QLatin1Char('\n') + instance.key; }

void describeWithProvider(const ProviderInstance &instance, Reply<Description> reply) {
    const Result<std::shared_ptr<Provider>> provider = createProvider(instance);
    if (!provider)
        return reply(Result<Description>(provider.errors()));
    const std::shared_ptr<Provider> held = provider.value();
    // The check never runs omarchy-local-ai's tailnet survey (up to 10 s, against a 6 s deadline, one process per host): a host's
    // network.json is read as it is, and a stale file is the survey's to refresh when a run needs it.
    if (const auto omarchy = std::dynamic_pointer_cast<OmarchyProvider>(held))
        omarchy->setSurveyRunner([](std::function<void(bool)> finished) { finished(false); });
    // `held` lives until the answer (or the provider's own transfer timeout) comes: a deadline may have given up on it by then.
    held->describe([held, reply = std::move(reply)](const Result<Description> &described) {
        reply(described);
        QTimer::singleShot(0, [held] {}); // the provider is let go after its own reply has been handled, not inside it (as probePairedHelpers does)
    });
}

} // namespace

ProviderChecker::ProviderChecker(QObject *parent) : QObject(parent), m_describe(describeWithProvider) {}

qint64 ProviderChecker::now() const { return m_clock ? m_clock() : QDateTime::currentMSecsSinceEpoch(); }

ProviderCheck ProviderChecker::of(const ProviderInstance &instance) const {
    const auto found = m_entries.constFind(instance.name);
    if (found == m_entries.cend() || found->key != keyOf(instance))
        return {};
    if (found->asking)
        return ProviderCheck{CheckState::Checking, {}, found->check.at, 0};
    return found->check;
}

void ProviderChecker::check(const QList<ProviderInstance> &instances, bool force) {
    bool started = false;
    for (const ProviderInstance &instance : instances) {
        if (!isCheckedOnOpen(instance))
            continue;
        Entry &entry = m_entries[instance.name];
        const bool same = entry.key == keyOf(instance);
        if (entry.asking && same)
            continue;
        if (same && !force && entry.check.state != CheckState::NotChecked && now() - entry.check.at < kFreshMs)
            continue;
        entry.key = keyOf(instance);
        entry.check = ProviderCheck{};
        started = true;
        const quint64 ask = ++m_asks;
        entry.asking = ask;
        const QString name = instance.name;
        QPointer<ProviderChecker> self(this);
        m_describe(instance, [self, name, ask](const Result<Description> &described) {
            if (self)
                self->finish(name, ask, described);
        });
        // Whatever the service does, the line is told in time: a late answer finds the ask closed and is dropped.
        QTimer::singleShot(m_deadlineMs, this, [this, name, ask] {
            finish(name, ask, Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 said nothing for %2 seconds.").arg(name).arg(qMax(1, m_deadlineMs / 1000)))));
        });
    }
    if (started)
        emit changed(); // nothing new asked: nothing to say (the page asks again on every change of the list)
}

void ProviderChecker::finish(const QString &name, quint64 ask, const Result<Description> &described) {
    const auto found = m_entries.find(name);
    if (found == m_entries.end() || found->asking != ask)
        return;
    found->asking = 0;
    found->check = checkOf(described, now());
    emit changed();
}

} // namespace fugue
