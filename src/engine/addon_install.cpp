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
    say(QStringLiteral("Installing the ONNX CUDA add-on on %1 in the background (about 1.2 GB, at most %2 minutes)...").arg(job.where).arg((job.capSeconds + 59) / 60));
    PairOutcome outcome = job.seed;
    PairCallbacks callbacks;
    callbacks.progress = [&](const QString &text) {
        progress(text);
        if (job.sayInPlace)
            job.sayInPlace(text);
    };
    callbacks.cancelled = job.cancelled;
    const std::unique_ptr<RemoteShell> shell = job.shell ? job.shell(job.host, job.cancelled) : std::make_unique<SshShell>(job.host, job.cancelled);
    runOptionalSteps(steps, *shell, outcome, callbacks);
    for (const QString &note : outcome.notes)
        say(note);
    return outcome.notes.join(QLatin1Char(' '));
}

void startAddonInstall(const std::shared_ptr<HostAddon> &addon, const AddonInstallJob &job, const std::function<void(std::function<void()>)> &spawn) {
    const auto begin = std::make_shared<std::function<void()>>();
    const std::weak_ptr<HostAddon> weak = addon;
    *begin = [weak, job, spawn] {
        const std::shared_ptr<HostAddon> host = weak.lock();
        if (!host)
            return;
        host->expectInstall();
        spawn([host, job] {
            host->install([&job](const std::function<void(const QString &)> &progress) { return runAddonInstall(job, progress); });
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
