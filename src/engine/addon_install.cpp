#include "engine/addon_install.h"

#include <QRegularExpression>

namespace fugue {

QString runAddonInstall(const AddonInstallJob &job, const std::function<void(const QString &)> &progress) {
    QList<PairStep> steps = job.steps;
    for (PairStep &each : steps) // the download's own cap
        each.command.replace(QRegularExpression(QStringLiteral("--max-time [0-9]+ ")), QStringLiteral("--max-time %1 ").arg(job.capSeconds));
    const auto say = [&job](const QString &line) {
        if (job.say)
            job.say(line);
    };
    say(QStringLiteral("Installing the ONNX CUDA add-on on %1 in the background (about 1.1 GB, at most %2 minutes)...").arg(job.where).arg((job.capSeconds + 59) / 60));
    PairOutcome outcome = job.seed;
    const qsizetype notesBefore = outcome.notes.size(); // the seed's notes belong to the helper install, not to this one
    PairCallbacks callbacks;
    callbacks.progress = [&](const QString &text) {
        progress(text);
        if (job.sayInPlace)
            job.sayInPlace(text);
    };
    callbacks.cancelled = job.cancelled;
    const std::unique_ptr<RemoteShell> shell = job.shell ? job.shell(job.host, job.cancelled) : std::make_unique<SshShell>(job.host, job.cancelled);
    runOptionalSteps(steps, *shell, outcome, callbacks);
    const QStringList notes = outcome.notes.mid(notesBefore);
    for (const QString &note : notes)
        say(note);
    if (notes.isEmpty()) // the log's last word on it (the window's pod log stopped at the download's last line before)
        say(QStringLiteral("The ONNX CUDA add-on is installed on %1.").arg(job.where));
    if (notes.isEmpty())
        return {};
    // HostAddon::reason(): the cause alone, which every place that says it puts in its own sentence (the log has the whole note above).
    return outcome.addonFailure.isEmpty() ? notes.join(QLatin1Char(' ')) : outcome.addonFailure;
}

void startAddonInstall(const std::shared_ptr<HostAddon> &addon, const AddonInstallJob &job, const std::function<void(std::function<void()>)> &spawn) {
    const auto begin = std::make_shared<std::function<void()>>();
    const std::weak_ptr<HostAddon> weak = addon;
    *begin = [weak, job, spawn] {
        const std::shared_ptr<HostAddon> host = weak.lock();
        if (!host)
            return;
        // The job also ends when the host is forgotten (HostAddon::reset). Read before expectInstall(): a reset between the two then
        // still stops this job instead of leaving it with a fresh, unset flag.
        const std::function<bool()> aborted = host->abortFlag();
        host->expectInstall();
        AddonInstallJob mine = job;
        mine.cancelled = [own = job.cancelled, aborted] { return aborted() || (own && own()); };
        spawn([host, aborted, job = std::move(mine)] {
            if (aborted())
                return; // forgotten before the worker began: it is Idle, and stays so
            host->install([&job](const std::function<void(const QString &)> &progress) { return runAddonInstall(job, progress); });
            // The helper of a session that is up started without it, and an ONNX Runtime never takes a new provider: the session is
            // restarted before its next job (never under one in flight).
            if (!aborted() && host->state() == HostAddon::State::Installed && !job.host.destination.isEmpty())
                SshSession::forHost(job.host)->markStale();
        });
    };
    // The retry holds the job, not the HostAddon (it lives in the HostAddon): no cycle.
    addon->setRetry([begin] { (*begin)(); });
    (*begin)();
}

void noteAddonDecision(HostAddon &addon, const OnnxAddonDecision &decision) {
    switch (decision.state) {
    case OnnxAddonState::Installed:
        addon.markInstalled();
        break;
    case OnnxAddonState::DriverTooOld:
        addon.skip(onnxAddonStatusText(decision), false);
        break;
    case OnnxAddonState::NotInRelease:
        addon.skip(QStringLiteral("this release has no add-on for the host's architecture"), false);
        break;
    default:
        break;
    }
}

} // namespace fugue
