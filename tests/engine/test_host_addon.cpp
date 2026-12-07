// The state of the ONNX CUDA add-on on one host while it installs in the background (engine/host_addon.h): the install with a fake
// installer, a run that waits for it with a fake clock, and what is offered when it failed or was skipped. No ssh, no real time.

#include <QtTest>

#include "engine/addon_install.h"
#include "engine/host_addon.h"

using namespace fugue;

namespace {
struct ScriptedShell : RemoteShell {
    int *runs;
    int exitCode;
    QString err = QStringLiteral("not enough free space");
    RemoteResult run(const QString &, const QByteArray &, const std::function<void(const QString &)> &) override {
        ++*runs;
        return RemoteResult{exitCode, {}, exitCode ? err : QString()};
    }
};
} // namespace

class TestHostAddon : public QObject {
    Q_OBJECT

private slots:
    void installingShowsItsProgressAndEndsInstalled() {
        HostAddon addon;
        QStringList seen;
        addon.install([&](const std::function<void(const QString &)> &progress) {
            progress("Download ONNX CUDA add-on  1 / 1,200 MB");
            seen << addon.statusText() << QString::number(int(addon.state()));
            return QString();
        });
        QCOMPARE(seen.first(), QString("Installing add-on... Download ONNX CUDA add-on  1 / 1,200 MB"));
        QCOMPARE(seen.last(), QString::number(int(HostAddon::State::Installing)));
        QCOMPARE(addon.state(), HostAddon::State::Installed);
        QVERIFY(addon.statusText().isEmpty());
    }
    void aFailedInstallKeepsItsReasonAndIsOfferedAgain() {
        HostAddon addon;
        addon.install([](const auto &) { return QString("not enough free space"); });
        QCOMPARE(addon.state(), HostAddon::State::Failed);
        QCOMPARE(addon.statusText(), QString("ONNX CUDA add-on not installed: not enough free space"));
        QVERIFY(addon.offerable());
        HostAddon timed;
        timed.install([](const auto &) { return QString("x"); });
        QCOMPARE(timed.gate().value(), HostAddon::Gate::Offer);
    }
    void aSkipIsOfferableOnlyWhenAYesCouldMendIt() {
        HostAddon noTime, noCard;
        noTime.skip("too little of the start time was left", true);
        noCard.skip("no NVIDIA card", false);
        QCOMPARE(noTime.gate().value(), HostAddon::Gate::Offer);
        QCOMPARE(noCard.gate().value(), HostAddon::Gate::Unusable);
    }
    void anIdleOrInstalledHostIsReady() {
        HostAddon addon;
        QCOMPARE(addon.gate().value(), HostAddon::Gate::Ready); // never asked
        addon.markInstalled();
        QCOMPARE(addon.gate().value(), HostAddon::Gate::Ready);
    }
    void aResetDuringAnInstallIgnoresItsEndAndLetsANewOneStart() {
        HostAddon addon;
        bool abortedBefore = true, abortedAfter = false;
        HostAddon::State stateAfterExpect = HostAddon::State::Idle;
        addon.install([&](const std::function<void(const QString &)> &progress) {
            const std::function<bool()> aborted = addon.abortFlag();
            abortedBefore = aborted();
            addon.reset(); // the host went away while it ran
            abortedAfter = aborted();
            addon.expectInstall(); // a new install is expected at once, and is not dropped
            stateAfterExpect = addon.state();
            progress("late line");
            return QString("old install failed");
        });
        QVERIFY(!abortedBefore);
        QVERIFY(abortedAfter);
        QCOMPARE(stateAfterExpect, HostAddon::State::Installing);
        // The old install's end did not write: the new one is still Installing, with no stale line or reason.
        QCOMPARE(addon.state(), HostAddon::State::Installing);
        QVERIFY(addon.reason().isEmpty());
        QVERIFY(addon.progress().isEmpty());
        bool ran = false;
        addon.install([&](const auto &) { ran = true; return QString(); });
        QVERIFY(ran);
        QCOMPARE(addon.state(), HostAddon::State::Installed);
        QVERIFY(!addon.abortFlag()()); // the new generation is not aborted
    }
    void gateSaysWhatARunIsToDoWithoutWaiting() {
        HostAddon addon;
        QCOMPARE(addon.gate().value(), HostAddon::Gate::Ready); // never asked: nothing to wait for
        addon.expectInstall();
        QVERIFY(!addon.gate()); // installing
        addon.skip("x", true); // ignored while installing
        QVERIFY(!addon.gate());
        addon.install([](const auto &) { return QStringLiteral("no space"); });
        QCOMPARE(addon.gate().value(), HostAddon::Gate::Offer);
        addon.markInstalled();
        addon.reset();
        addon.skip("driver too old", false);
        QCOMPARE(addon.gate().value(), HostAddon::Gate::Unusable);
    }
    void retryRunsTheKeptInstallOnlyWhenOneCouldHelp() {
        HostAddon addon;
        int starts = 0;
        QVERIFY(!addon.retry()); // nothing kept
        addon.setRetry([&] { ++starts; });
        QVERIFY(addon.retry());
        addon.markInstalled();
        QVERIFY(!addon.retry());
        addon.expectInstall();
        QVERIFY(!addon.retry()); // already installing
        addon.reset();
        QVERIFY(!addon.retry()); // the host went away: forgotten
        QCOMPARE(starts, 1);
    }
    void theRegistryGivesOneAddonPerHostAndForgetResetsIt() {
        HostAddons all;
        QVERIFY(!all.find("gx10"));
        const auto one = all.get("gx10");
        QCOMPARE(all.get("gx10"), one);
        one->markInstalled();
        all.forget("gx10");
        QVERIFY(!all.find("gx10"));
        QCOMPARE(one->state(), HostAddon::State::Idle);
    }

    // The shared start (a pod's and an ssh host's): installing at once, the worker is the caller's, a failure is offered again, a yes retries it.
    void aBackgroundInstallFailsThenAYesRunsItAgain() {
        const auto addon = std::make_shared<HostAddon>();
        int runs = 0, exitCode = 1;
        AddonInstallJob job;
        PairStep step;
        step.command = "ADDON curl --max-time 1500 x";
        step.optional = true;
        job.steps = {step};
        job.shell = [&](const SshHost &, std::function<bool()>) {
            auto shell = std::make_unique<ScriptedShell>();
            shell->runs = &runs;
            shell->exitCode = exitCode;
            return std::unique_ptr<RemoteShell>(std::move(shell));
        };
        std::function<void()> queued;
        startAddonInstall(addon, job, [&](std::function<void()> work) { queued = std::move(work); });
        QCOMPARE(addon->state(), HostAddon::State::Installing); // before the worker ran: a run that looks now waits
        QVERIFY(!addon->gate());
        queued();
        QCOMPARE(addon->state(), HostAddon::State::Failed);
        QVERIFY(addon->reason().contains("not enough free space"));
        QCOMPARE(addon->gate().value(), HostAddon::Gate::Offer);
        exitCode = 0;
        QVERIFY(addon->retry()); // the person's yes
        QCOMPARE(addon->state(), HostAddon::State::Installing);
        queued();
        QCOMPARE(addon->state(), HostAddon::State::Installed);
        QCOMPARE(runs, 2);
    }
    // A download curl refused: the reason is curl's line, once, with no sentence around it (each place that says it has its own); the log
    // still gets the whole note.
    void aFailedDownloadsReasonIsCurlsLineOnce() {
        int runs = 0;
        AddonInstallJob job;
        PairStep step;
        step.command = "ADDON curl --max-time 1500 x";
        step.optional = true;
        step.failNote = "ONNX ops run on the pod's processor until it is installed";
        job.steps = {step};
        job.shell = [&](const SshHost &, std::function<bool()>) {
            auto shell = std::make_unique<ScriptedShell>();
            shell->runs = &runs;
            shell->exitCode = 22;
            shell->err = "curl: (22) The requested URL returned error: 403\nDownload ONNX CUDA add-on failed (curl status 22)\n";
            return std::unique_ptr<RemoteShell>(std::move(shell));
        };
        QStringList said;
        job.say = [&](const QString &line) { said << line; };
        QCOMPARE(runAddonInstall(job, [](const QString &) {}), QString("curl: (22) The requested URL returned error: 403"));
        QVERIFY(said.join(' ').contains("processor until it is installed"));
    }
    // A pod's add-on belongs to that pod: another pod's id (or none, the pod ended) forgets what was known, the same pod keeps it.
    void followingAnotherPodForgetsTheOldPodsAddon() {
        HostAddon addon;
        QVERIFY(!addon.follow("podone1"));
        addon.markInstalled();
        QVERIFY(!addon.follow("podone1"));
        QCOMPARE(addon.state(), HostAddon::State::Installed);
        QVERIFY(addon.follow("podtwo2"));
        QCOMPARE(addon.state(), HostAddon::State::Idle);
        QCOMPARE(addon.pod(), QString("podtwo2"));
        addon.skip("curl: (22)", true);
        addon.setRetry([] {});
        QVERIFY(addon.follow(QString()));
        QCOMPARE(addon.state(), HostAddon::State::Idle);
        QVERIFY(!addon.hasRetry());
    }
    // Installing in another process: a run waits (no gate), nothing here can retry it, and its end goes back to Idle for the record to say.
    void anInstallElsewhereWaitsAndEndsIdle() {
        HostAddon addon;
        addon.installingElsewhere();
        QVERIFY(addon.elsewhere());
        QVERIFY(!addon.gate());
        addon.setRetry([] {});
        QVERIFY(!addon.retry());
        addon.elsewhereOver();
        QVERIFY(!addon.elsewhere());
        QCOMPARE(addon.state(), HostAddon::State::Idle);
        addon.expectInstall(); // this process's own install is never taken for another's
        addon.installingElsewhere();
        QVERIFY(!addon.elsewhere());
    }
    void noAddonStepLeavesTheStateOfWhatThePlanFound() {
        HostAddon fine, old, none;
        OnnxAddonDecision decision;
        decision.state = OnnxAddonState::Installed;
        noteAddonDecision(fine, decision);
        QCOMPARE(fine.state(), HostAddon::State::Installed);
        decision.state = OnnxAddonState::DriverTooOld;
        decision.version = "535";
        noteAddonDecision(old, decision);
        QCOMPARE(old.gate().value(), HostAddon::Gate::Unusable);
        decision.state = OnnxAddonState::NotNeeded; // no NVIDIA card: nothing is needed, nothing is waited for
        noteAddonDecision(none, decision);
        QCOMPARE(none.gate().value(), HostAddon::Gate::Ready);
    }
    void aNoteTheHelperInstallLeftInTheSeedIsNotThisInstallsFailure() {
        int runs = 0;
        AddonInstallJob job;
        PairStep step;
        step.command = "ADDON curl --max-time 1500 x";
        step.optional = true;
        job.steps = {step};
        job.seed.notes << "The helper path was set by hand.";
        job.shell = [&](const SshHost &, std::function<bool()>) {
            auto shell = std::make_unique<ScriptedShell>();
            shell->runs = &runs;
            shell->exitCode = 0;
            return std::unique_ptr<RemoteShell>(std::move(shell));
        };
        QStringList said;
        job.say = [&](const QString &line) { said << line; };
        QVERIFY(runAddonInstall(job, [](const QString &) {}).isEmpty());
        QCOMPARE(runs, 1);
        QVERIFY(!said.join(' ').contains("set by hand"));
    }
    void aJobWhoseHostWasForgottenBeforeItsWorkerRanDoesNotInstall() {
        const auto addon = std::make_shared<HostAddon>();
        int runs = 0;
        AddonInstallJob job;
        PairStep step;
        step.command = "ADDON curl --max-time 1500 x";
        step.optional = true;
        job.steps = {step};
        job.shell = [&](const SshHost &, std::function<bool()>) {
            auto shell = std::make_unique<ScriptedShell>();
            shell->runs = &runs;
            return std::unique_ptr<RemoteShell>(std::move(shell));
        };
        std::function<void()> queued;
        startAddonInstall(addon, job, [&](std::function<void()> work) { queued = std::move(work); });
        addon->reset();
        queued();
        QCOMPARE(runs, 0);
        QCOMPARE(addon->state(), HostAddon::State::Idle);
    }
    void resetGoesBackToIdle() {
        HostAddon addon;
        addon.markInstalled();
        addon.reset();
        QCOMPARE(addon.state(), HostAddon::State::Idle);
    }
    // An announced install another process does instead: back to Idle (not known), never Failed; one that runs here is left alone.
    void cancelExpectedUndoesOnlyAnAnnouncedInstall() {
        HostAddon addon;
        addon.expectInstall();
        addon.cancelExpected();
        QCOMPARE(addon.state(), HostAddon::State::Idle);
        addon.markInstalled();
        addon.cancelExpected();
        QCOMPARE(addon.state(), HostAddon::State::Installed);
        HostAddon running;
        running.install([&running](const std::function<void(const QString &)> &) {
            running.cancelExpected();
            return QString();
        });
        QCOMPARE(running.state(), HostAddon::State::Installed);
    }
    // An announced install that found another process's lock on the host: Installing elsewhere, so a waiting run keeps waiting (Idle would
    // let it go to a pod whose add-on is half unpacked); the look that sees the lock free ends it. One that runs here is left alone.
    void anAnnouncedInstallThatFoundAnotherProcesssLockIsInstallingElsewhere() {
        HostAddon addon;
        addon.setRetry([] {});
        addon.expectInstall();
        addon.expectedElsewhere();
        QVERIFY(addon.elsewhere());
        QCOMPARE(addon.gate(), std::nullopt);
        QVERIFY(addon.hasRetry());
        addon.elsewhereOver();
        QCOMPARE(addon.state(), HostAddon::State::Idle);
        HostAddon running;
        running.install([&running](const std::function<void(const QString &)> &) {
            running.expectedElsewhere();
            return QString();
        });
        QCOMPARE(running.state(), HostAddon::State::Installed);
        QVERIFY(!running.elsewhere());
    }
};

QTEST_GUILESS_MAIN(TestHostAddon)
#include "test_host_addon.moc"
