// The state of the ONNX CUDA add-on on one host while it installs in the background (engine/host_addon.h): the install with a fake
// installer, a run that waits for it with a fake clock, and what is offered when it failed or was skipped. No ssh, no real time.

#include <QtTest>

#include <thread>

#include "engine/addon_install.h"
#include "engine/host_addon.h"

using namespace fugue;

namespace {
struct FakeClock {
    qint64 now = 0;
    int sleeps = 0;
    std::function<void()> onSleep;
    HostAddon::Clock clock() {
        return {[this] { return now; }, [this](int ms) { now += ms; ++sleeps; if (onSleep) onSleep(); }};
    }
};
struct ScriptedShell : RemoteShell {
    int *runs;
    int exitCode;
    RemoteResult run(const QString &, const QByteArray &, const std::function<void(const QString &)> &) override {
        ++*runs;
        return RemoteResult{exitCode, {}, exitCode ? QStringLiteral("not enough free space") : QString()};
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
        FakeClock fake;
        HostAddon timed(fake.clock());
        timed.install([](const auto &) { return QString("x"); });
        QCOMPARE(timed.wait(1000, {}, {}), HostAddon::Gate::Offer);
    }
    void aSkipIsOfferableOnlyWhenAYesCouldMendIt() {
        FakeClock fake;
        HostAddon noTime(fake.clock()), noCard(fake.clock());
        noTime.skip("too little of the start time was left", true);
        noCard.skip("no NVIDIA card", false);
        QCOMPARE(noTime.wait(1000, {}, {}), HostAddon::Gate::Offer);
        QCOMPARE(noCard.wait(1000, {}, {}), HostAddon::Gate::Unusable);
    }
    void aRunThatDoesNotNeedItNeverWaitsAndAnIdleOrInstalledHostIsReady() {
        FakeClock fake;
        HostAddon addon(fake.clock());
        QCOMPARE(addon.wait(1000, {}, {}), HostAddon::Gate::Ready); // never asked
        addon.markInstalled();
        QCOMPARE(addon.wait(1000, {}, {}), HostAddon::Gate::Ready);
        QCOMPARE(fake.sleeps, 0);
    }
    void aRunWaitsForTheInstallAndSeesItsProgress() {
        FakeClock fake;
        HostAddon addon(fake.clock());
        QStringList shown;
        // The "installer" is another thread that is held until the waiting run has slept three times, then finishes.
        std::mutex gate;
        std::condition_variable cv;
        bool release = false, started = false;
        std::thread installer([&] {
            addon.install([&](const std::function<void(const QString &)> &progress) {
                progress("Download ONNX CUDA add-on  400 / 1,200 MB");
                { std::lock_guard<std::mutex> lock(gate); started = true; }
                cv.notify_all();
                std::unique_lock<std::mutex> lock(gate);
                cv.wait(lock, [&] { return release; });
                return QString();
            });
        });
        { std::unique_lock<std::mutex> lock(gate); cv.wait(lock, [&] { return started; }); }
        fake.onSleep = [&] {
            if (fake.sleeps == 3) {
                { std::lock_guard<std::mutex> lock(gate); release = true; }
                cv.notify_all();
                installer.join(); // finished before the waiting run looks again
            }
        };
        const auto gateResult = addon.wait(60000, {}, [&](const QString &line) { shown << line; });
        QCOMPARE(gateResult, HostAddon::Gate::Ready);
        QCOMPARE(shown, QStringList{"Download ONNX CUDA add-on  400 / 1,200 MB"}); // told once, not at every look
        QCOMPARE(fake.sleeps, 3);
    }
    void aWaitStopsWhenTheRunIsCancelledOrTheLimitIsReached() {
        FakeClock fake;
        HostAddon addon(fake.clock());
        std::mutex hold;
        std::condition_variable cv;
        bool release = false, started = false;
        std::thread installer([&] {
            addon.install([&](const auto &) {
                { std::lock_guard<std::mutex> lock(hold); started = true; }
                cv.notify_all();
                std::unique_lock<std::mutex> lock(hold);
                cv.wait(lock, [&] { return release; });
                return QString();
            });
        });
        { std::unique_lock<std::mutex> lock(hold); cv.wait(lock, [&] { return started; }); }
        QCOMPARE(addon.wait(1000, {}, {}), HostAddon::Gate::TimedOut);
        QCOMPARE(fake.now, qint64(1000));
        int looks = 0;
        QCOMPARE(addon.wait(60000, [&] { return ++looks > 2; }, {}), HostAddon::Gate::Cancelled);
        { std::lock_guard<std::mutex> lock(hold); release = true; }
        cv.notify_all();
        installer.join();
        QCOMPARE(addon.state(), HostAddon::State::Installed);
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
    void resetGoesBackToIdle() {
        HostAddon addon;
        addon.markInstalled();
        addon.reset();
        QCOMPARE(addon.state(), HostAddon::State::Idle);
    }
};

QTEST_GUILESS_MAIN(TestHostAddon)
#include "test_host_addon.moc"
