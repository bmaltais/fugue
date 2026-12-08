#include "settings/host_updates.h"

#include <QCoreApplication>
#include <QPointer>
#include <QSet>
#include <QSemaphore>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <utility>

#include "engine/addon_install.h"
#include "engine/onnx_addon.h"
#include "engine/ssh_check.h"
#include "engine/ssh_session.h"

namespace fugue {

namespace {

// The new helper answers: a describe of the entry as it will be saved. An ssh host's session is started again first, or the helper
// that answers would be the old program the session still runs.
void verifyUpdated(const ProviderInstance &candidate, std::function<void(const Result<Description> &)> done) {
    if (candidate.type == QLatin1String("ssh")) {
        // A job that fails because of it says so (SshSession::restartNote), not "the session ended".
        SshSession::forHost(sshHostOf(candidate))->restart(QCoreApplication::translate("fugue::HostUpdates", "the helper on %1 was just updated and restarted: run it again.").arg(candidate.name));
        checkSshHost(candidate, [done = std::move(done), host = sshHostOf(candidate)](const SshCheck &check) {
            if (!check.ok)
                SshSession::forHost(host)->clearRestartNote(); // the new helper did not come up: a later failure is not "just updated"
            done(check.ok && check.described ? Result<Description>(*check.described)
                                             : Result<Description>(makeError(QStringLiteral("provider_unreachable"), check.text, check.hint)));
        });
        return;
    }
    // A unit that was just restarted can be slow to bind: ask up to six times, five seconds apart (each describe gives up after 10 s).
    auto attempt = std::make_shared<std::function<void(int)>>();
    *attempt = [candidate, done = std::move(done), attempt](int tries) {
        probePairedHelpers({candidate}, [candidate, done, attempt, tries](const QMap<QString, Description> &answered) {
            if (answered.contains(candidate.name) || tries >= 5) {
                const auto finish = std::exchange(*attempt, nullptr); // ends the cycle; this callback holds its own copies
                done(answered.contains(candidate.name) ? Result<Description>(answered.value(candidate.name))
                                                       : Result<Description>(makeError(QStringLiteral("provider_unreachable"),
                                                                                       QCoreApplication::translate("fugue::HostUpdates", "The new helper does not answer at %1.").arg(candidate.address),
                                                                                       QCoreApplication::translate("fugue::HostUpdates", "On the host: journalctl --user -u fugue-helper."))));
                return;
            }
            QTimer::singleShot(5000, [attempt, tries] {
                if (*attempt)
                    (*attempt)(tries + 1);
            });
        });
    };
    (*attempt)(0);
}

} // namespace

HostUpdates::HostUpdates(Seams seams, QObject *parent) : QObject(parent), m_seams(std::move(seams)), m_stopping(std::make_shared<std::atomic<bool>>(false)) {
    if (!m_seams.known)
        m_seams.known = [](const ProviderInstance &instance) { return rememberedPairedHelperBuild(instance); };
    if (!m_seams.automatic)
        m_seams.automatic = [] { return false; };
    if (!m_seams.busy)
        m_seams.busy = [] { return true; };
    if (!m_seams.pins)
        m_seams.pins = thisFugueEnginePins();
    // A host that said another build (a run, a Test, a probe) is looked at again at once, not only when the queue or Settings change.
    connect(pairedHelperNotifier(), SIGNAL(changed()), this, SLOT(refresh()), Qt::QueuedConnection);
    if (!m_seams.source) {
        const EnginePins pins = *m_seams.pins;
        m_seams.source = [pins](const std::function<bool()> &cancelled) { return fetchHelperUpdateSource(thisFugueReleaseTag(), pins, releasePublicKeyPem(), cancelled); };
    }
    if (!m_seams.shell)
        m_seams.shell = [](const ManagedHost &managed, const std::function<bool()> &cancelled) -> std::unique_ptr<RemoteShell> {
            return std::make_unique<SshShell>(managed.host, cancelled, managed.jump);
        };
    if (!m_seams.verify)
        m_seams.verify = verifyUpdated;
    if (m_seams.providersPath.isEmpty())
        m_seams.providersPath = providersPath();
    if (!m_seams.addons)
        m_seams.addons = HostAddons::shared();
    if (!m_seams.endSession)
        m_seams.endSession = [this](const ProviderInstance &instance, std::function<void()> done) {
            if (instance.type != QLatin1String("ssh"))
                return done();
            // Once: the session's answer, or the limit (a session still starting answers only when it ends).
            auto once = std::make_shared<std::function<void()>>(std::move(done));
            const auto fire = [once] {
                if (*once)
                    std::exchange(*once, nullptr)();
            };
            QTimer::singleShot(15000, this, fire);
            SshSession::forHost(sshHostOf(instance))->stopAndWait(this, fire);
        };
}

HostUpdates::~HostUpdates() {
    // A running update sees the stop before its next step (a step after the switch puts the previous helper back) and ends.
    m_stopping->store(true);
    for (QThread *thread : std::as_const(m_threads)) {
        thread->wait();
        delete thread;
    }
}

bool HostUpdates::running() const { return !m_running.isEmpty(); }

void HostUpdates::setBusy(std::function<bool()> busy) {
    m_seams.busy = busy ? std::move(busy) : [] { return true; };
    refresh();
}

void HostUpdates::setHost(const QString &name, const QVariantMap &fields) {
    QVariantMap host = m_hosts.value(name).toMap();
    for (auto it = fields.cbegin(); it != fields.cend(); ++it)
        host.insert(it.key(), it.value());
    m_hosts.insert(name, host);
    emit changed();
}

void HostUpdates::refresh() {
    m_busyNow->store(m_seams.busy()); // the worker's view of the queue, for the check before the switch
    const QList<ProviderInstance> instances = m_seams.instances ? m_seams.instances() : QList<ProviderInstance>();
    QVariantMap hosts;
    QList<QPair<ProviderInstance, ManagedHost>> automatic;
    for (const ProviderInstance &instance : instances) {
        const std::optional<ManagedHost> managed = managedHost(instance);
        if (!managed)
            continue; // never touched, never offered
        const std::optional<Description> known = m_seams.known(instance);
        const HelperUpdateOffer offer = helperUpdateOffer(instance, known ? &*known : nullptr, *m_seams.pins);
        QVariantMap host = m_hosts.value(instance.name).toMap();
        host.insert(QStringLiteral("offered"), offer.offered);
        host.insert(QStringLiteral("reason"), offer.reason);
        if (!host.contains(QStringLiteral("state")))
            host.insert(QStringLiteral("state"), QString());
        hosts.insert(instance.name, host);
        const QString tried = instance.name + QLatin1Char('|') + (known ? known->engineFork + QLatin1Char('/') + known->engineGgml : QString());
        // On its own only an ssh host: a paired systemd helper is restarted by its update, which would end the jobs other computers run on it.
        if (offer.offered && instance.type == QLatin1String("ssh") && m_seams.automatic() && m_running.isEmpty() && automatic.isEmpty() && !m_seams.busy() && !m_autoTried.contains(tried)) {
            m_autoTried.insert(tried);
            automatic.append({instance, *managed});
        }
    }
    QSet<QString> present;
    for (const ProviderInstance &instance : instances)
        present.insert(instance.name);
    // An install or uninstall in progress or just ended is of an entry that has no managed mark yet (or never gets one); a removed entry's goes.
    for (auto it = m_hosts.cbegin(); it != m_hosts.cend(); ++it)
        if (!hosts.contains(it.key()) && !it.value().toMap().value("state").toString().isEmpty() && (present.contains(it.key()) || m_running.contains(it.key())))
            hosts.insert(it.key(), it.value());
    for (auto it = m_hosts.cbegin(); it != m_hosts.cend(); ++it) // a host that was removed takes its add-on state with it (an install under way stops)
        if (!present.contains(it.key()) && !m_running.contains(it.key()))
            m_seams.addons->forget(it.key());
    if (hosts == m_hosts && automatic.isEmpty())
        return; // asked often (the run queue's changes): nothing to show again
    m_hosts = hosts;
    emit changed();
    for (const auto &[instance, managed] : std::as_const(automatic))
        start(instance, managed, false, true);
}

void HostUpdates::update(const QString &name) {
    if (m_running.contains(name) || !m_seams.instances)
        return;
    for (const ProviderInstance &instance : m_seams.instances())
        if (instance.name == name)
            if (const std::optional<ManagedHost> managed = managedHost(instance))
                return start(instance, *managed);
}

void HostUpdates::install(const QString &name) {
    if (m_running.contains(name) || !m_seams.instances)
        return;
    for (const ProviderInstance &instance : m_seams.instances())
        if (instance.name == name && instance.enabled)
            if (const std::optional<ManagedHost> target = installTarget(instance))
                return start(instance, *target, true);
}

bool HostUpdates::uninstall(const QString &name) {
    if (m_running.contains(name) || !m_seams.instances)
        return false;
    for (const ProviderInstance &instance : m_seams.instances()) {
        if (instance.name != name)
            continue;
        const std::optional<ManagedHost> target = managedHost(instance); // a hand-made entry's host is never touched
        if (!target)
            return false;
        m_running.insert(name);
        if (!m_hosts.value(name).toMap().contains(QStringLiteral("offered")))
            setHost(name, {{"offered", false}, {"reason", QString()}});
        setHost(name, {{"state", "running"}, {"automatic", false}, {"text", tr("Uninstalling the helper from %1…").arg(target->host)}, {"hint", QString()}});
        m_seams.endSession(instance, [this, instance, target = *target, name] {
            runOnWorker([this, instance, target, name, shell = m_seams.shell, stopping = m_stopping] {
                const std::function<bool()> cancelled = [stopping] { return stopping->load(); };
                PairCallbacks callbacks;
                callbacks.cancelled = cancelled;
                callbacks.stepStarted = [this, name](int, const PairStep &step) {
                    QMetaObject::invokeMethod(this, [this, name, text = step.title] { setHost(name, {{"text", text}}); }, Qt::QueuedConnection);
                };
                const std::unique_ptr<RemoteShell> remote = shell(target, cancelled);
                const PairOutcome outcome = uninstallHelper(instance, target, *remote, callbacks);
                QMetaObject::invokeMethod(this, [this, name, host = target.host, outcome] {
                    m_running.remove(name);
                    QStringList notes;
                    Error first;
                    for (const Error &each : outcome.errors) {
                        if (each.severity != Error::Severity::Error)
                            notes << each.message;
                        else if (first.message.isEmpty())
                            first = each;
                    }
                    if (outcome.ok)
                        setHost(name, {{"state", "done"}, {"text", tr("Uninstalled: the helper is off %1.").arg(host)}, {"hint", notes.join(QLatin1Char(' '))}});
                    else
                        setHost(name, {{"state", "error"}, {"text", first.message.isEmpty() ? tr("The uninstall from %1 failed.").arg(host) : first.message}, {"hint", first.hint}});
                    emit uninstalled(name, outcome.ok);
                }, Qt::QueuedConnection);
            });
        });
        return true;
    }
    return false;
}

bool HostUpdates::installAutomatically(const QString &name) {
    if (m_installTried.contains(name) || m_running.contains(name) || !m_seams.instances || !m_seams.automatic())
        return false; // update_hosts off: the chip is the manual install
    for (const ProviderInstance &instance : m_seams.instances())
        if (instance.name == name && instance.enabled)
            if (const std::optional<ManagedHost> target = installTarget(instance)) {
                // A helper path the person set that is not the default one: an install at the default path would not be found and would be
                // rolled back. Said on the row; the person's own path is not guessed.
                const QString path = instance.settings.value(QStringLiteral("helper")).toString().trimmed();
                if (!path.isEmpty() && !path.startsWith(QStringLiteral("~/.local/lib/fugue/fugue-helper-"))) {
                    m_installTried.insert(name);
                    if (!m_hosts.value(name).toMap().contains(QStringLiteral("offered")))
                        m_hosts.insert(name, QVariantMap{{"offered", false}, {"reason", QString()}});
                    setHost(name, {{"state", "error"}, {"text", tr("There is no helper at %1, and Fugue does not install one on its own anywhere but ~/.local/lib/fugue.").arg(path)},
                                   {"hint", tr("Put the helper there, or clear the Helper path in this host's settings and use Install helper.")}});
                    return false;
                }
                m_installTried.insert(name);
                start(instance, *target, true, true);
                return true;
            }
    return false;
}

void HostUpdates::start(const ProviderInstance &instance, const ManagedHost &managed, bool install, bool automatic) {
    const QString name = instance.name;
    m_running.insert(name);
    m_seams.addons->get(name)->reset(); // the helper changes: what it had is not known any more
    emit started(name, install);
    if (install && !m_hosts.value(name).toMap().contains(QStringLiteral("offered")))
        setHost(name, {{"offered", false}, {"reason", QString()}}); // an entry with no managed mark has no offer, but the row reads the key
    setHost(name, {{"state", "running"}, {"automatic", automatic}, {"text", automatic ? (install ? tr("No helper on %1: installing this Fugue's, on its own. Checking the signed helper build…") : tr("%1's helper is older than this Fugue: updating it on its own. Checking the signed helper build…")).arg(name) : tr("Checking the signed helper build…")}, {"hint", QString()}});
    runOnWorker([this, instance, managed, name, install, automatic, busyNow = m_busyNow, seams = m_seams, stopping = m_stopping, pins = *m_seams.pins] {
        const std::function<bool()> cancelled = [stopping] { return stopping->load(); };
        const auto say = [this, name](const QString &text) {
            QMetaObject::invokeMethod(this, [this, name, text] { setHost(name, {{"text", text}}); }, Qt::QueuedConnection);
        };
        PairOutcome outcome;
        // An update that Fugue started on its own gives way to a run that starts before the switch (nothing on the host has changed
        // until then); from the switch on it is finished or put back, as for the click.
        auto switched = std::make_shared<std::atomic<bool>>(false);
        auto yielded = std::make_shared<std::atomic<bool>>(false);
        const std::function<bool()> stepCancelled = [cancelled, busyNow, switched, yielded, automatic] {
            if (cancelled())
                return true;
            if (automatic && !switched->load() && busyNow->load()) {
                yielded->store(true);
                return true;
            }
            return false;
        };
        const Result<SignedRelease> source = seams.source(cancelled);
        if (!source) {
            outcome.errors = source.errors();
        } else {
            say((install ? tr("Installing from the %1…") : tr("Updating from the %1…")).arg(source.value().label));
            const std::unique_ptr<RemoteShell> shell = seams.shell(managed, cancelled);
            PairCallbacks callbacks;
            callbacks.cancelled = stepCancelled;
            callbacks.deferOptional = true; // the ONNX CUDA add-on installs in the background once the helper answers (below), not before the row says done
            callbacks.stepStarted = [&say, switched](int index, const PairStep &step) {
                if (index >= 0 && step.title.startsWith(QLatin1String("Switch to the new program")))
                    switched->store(true);
                say(index < 0 ? tr("Putting the previous helper back…") : step.title);
            };
            // The check runs on the window's thread (its providers and sessions live there); this thread waits for it, or for the quit.
            callbacks.verify = [this, &seams, &cancelled, &pins, &name](const ProviderInstance &candidate) -> Errors {
                auto verdict = std::make_shared<Errors>();
                auto answered = std::make_shared<QSemaphore>();
                QMetaObject::invokeMethod(this, [candidate, verdict, answered, verify = seams.verify, pins, name] {
                    verify(candidate, [verdict, answered, pins, name](const Result<Description> &described) {
                        // It must answer, and as the build the update installed: another build is a failure, and is put back.
                        *verdict = described ? updatedBuildProblems(name, described.value(), pins) : described.errors();
                        answered->release();
                    });
                }, Qt::QueuedConnection);
                while (!answered->tryAcquire(1, 200))
                    if (cancelled())
                        return Errors{makeError(QStringLiteral("cancelled"), tr("Fugue was closed before the new helper answered."))};
                return *verdict;
            };
            outcome = updateManagedHelper(instance, install ? helperInstallOptions(instance, managed, source.value()) : helperUpdateOptions(instance, managed, source.value()), *shell,
                                          seams.providersPath, callbacks, install ? UpdateMode::Install : UpdateMode::Upgrade);
        }
        QMetaObject::invokeMethod(this, [this, name, managed, outcome, install, automatic, yielded = yielded->load()] {
            m_running.remove(name);
            if (yielded)
                for (const QString &key : QSet<QString>(m_autoTried)) // a run came first: tried again when the queue is empty
                    if (key.startsWith(name + QLatin1Char('|')))
                        m_autoTried.remove(key);
            if (outcome.ok)
                installAddonAfter(name, managed, outcome);
            if (outcome.ok) {
                const QString done = (install ? tr("Installed: %1 runs this Fugue's helper.") : tr("Updated: %1 runs this Fugue's helper.")).arg(name);
                // The ONNX CUDA add-on notes (not installed, why) go in the hint, and its state beside, as data for the row.
                setHost(name, {{"state", "done"}, {"text", automatic ? done + QLatin1Char(' ') + tr("Fugue did it on its own.") : done}, {"hint", outcome.notes.join(QLatin1Char(' '))},
                               {"onnxAddon", onnxAddonStatusText(outcome.onnxAddon)}});
                if (automatic)
                    emit automaticNotice(install ? tr("Installed Fugue's helper on %1.").arg(name) : tr("Updated %1's helper to this Fugue's build; its session was restarted.").arg(name));
            } else {
                Error first;
                for (const Error &error : outcome.errors)
                    if (error.severity == Error::Severity::Error) {
                        first = error;
                        break;
                    }
                QString text = first.message.isEmpty() ? (install ? tr("The install on %1 failed.") : tr("The update of %1 failed.")).arg(name) : first.message;
                if (outcome.rolledBack)
                    text += QLatin1Char(' ') + (install ? tr("What was installed was removed again.") : tr("The previous helper was put back."));
                setHost(name, {{"state", "error"}, {"text", text}, {"hint", first.hint}});
                // Quiet on every launch: a dev build with no matching prebuilt helper, a host that is off, a run that came first.
                const bool quiet = yielded || first.code == QLatin1String("no_prebuilt_helper") || first.code == QLatin1String("provider_unreachable");
                if (automatic && !quiet)
                    emit automaticNotice((install ? tr("Could not install the helper on %1: %2") : tr("Could not update the helper on %1: %2")).arg(name, text));
            }
            emit finished(name, outcome.ok, install);
        }, Qt::QueuedConnection);
    });
}

void HostUpdates::runOnWorker(std::function<void()> work) {
    QThread *thread = QThread::create(std::move(work));
    m_threads.append(thread);
    connect(thread, &QThread::finished, this, [this, thread] {
        m_threads.removeOne(thread);
        thread->deleteLater();
    });
    thread->start();
}

// The helper answers: the host is Done, and the ONNX CUDA add-on comes after on a worker of its own (the shared seam of a RunPod pod's start,
// engine/addon_install.h). With nothing to install the add-on's state is what the plan found. `fugue pair` has no window to wait in and installs inline.
void HostUpdates::installAddonAfter(const QString &name, const ManagedHost &managed, const PairOutcome &outcome) {
    const std::shared_ptr<HostAddon> addon = m_seams.addons->get(name);
    if (outcome.deferred.isEmpty())
        return noteAddonDecision(*addon, outcome.onnxAddon);
    AddonInstallJob job;
    job.steps = outcome.deferred;
    job.seed = outcome;
    job.host.name = name;
    job.shell = [managed, shell = m_seams.shell](const SshHost &, std::function<bool()> cancelled) { return shell(managed, cancelled); };
    job.cancelled = [stopping = m_stopping] { return stopping->load(); };
    job.where = name;
    const QPointer<HostUpdates> self(this);
    startAddonInstall(addon, job, [self](std::function<void()> work) {
        // From any thread (a run's yes to the offer): the worker is made on the window's, and only while this object lives (the registry keeps the retry).
        if (!self)
            return;
        QMetaObject::invokeMethod(self.data(), [self, work = std::move(work)] {
            if (!self)
                return;
            self->runOnWorker(work);
        }, Qt::QueuedConnection);
    });
}

} // namespace fugue
