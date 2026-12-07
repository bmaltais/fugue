// The state of the ONNX CUDA add-on on one host while it installs in the background (engine/host_addon.h): the install with a fake
// installer, a run that waits for it with a fake clock, and what is offered when it failed or was skipped. No ssh, no real time.

#include <QtTest>

#include <thread>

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
    void resetGoesBackToIdle() {
        HostAddon addon;
        addon.markInstalled();
        addon.reset();
        QCOMPARE(addon.state(), HostAddon::State::Idle);
    }
};

QTEST_GUILESS_MAIN(TestHostAddon)
#include "test_host_addon.moc"
