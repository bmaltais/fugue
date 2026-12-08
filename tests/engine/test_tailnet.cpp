// The Tailscale network for the computer field (engine/tailnet.h): the parser on recorded `tailscale status --json` answers (the shape of
// tailscale 1.90, names made up), the runner's failures, and the rows the field shows. No real tailscale is run.

#include <QFile>
#include <QtTest>

#include "engine/tailnet.h"

using namespace fugue;

namespace {

QByteArray fixture(const QString &name) {
    QFile file(QFINDTESTDATA("data/tailnet/" + name));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QStringList names(const QList<TailnetPeer> &peers) {
    QStringList list;
    for (const TailnetPeer &peer : peers)
        list << peer.name;
    return list;
}

TailnetChoice rowNamed(const TailnetChoices &choices, const QString &name) {
    for (const TailnetChoice &row : choices.rows)
        if (row.peer.name == name)
            return row;
    return {};
}

ProviderInstance entry(const QString &name, const QString &type, const QString &address = {}) {
    ProviderInstance instance;
    instance.name = name;
    instance.type = type;
    instance.address = address;
    return instance;
}

TailnetRun ran(bool started, bool finished, int exitCode = -1, const QByteArray &out = {}, const QByteArray &err = {}) {
    TailnetRun run;
    run.started = started;
    run.finished = finished;
    run.exitCode = exitCode;
    run.out = out;
    run.err = err;
    return run;
}

const QDateTime kNow = QDateTime(QDate(2026, 12, 7), QTime(10, 5), QTimeZone::UTC);

} // namespace

class TestTailnet : public QObject {
    Q_OBJECT

private slots:
    // Running: every peer but this computer, by its MagicDNS short name (an iPhone's HostName is "localhost"), in name order.
    void aRunningNetworkListsItsPeersButThisComputer() {
        const Tailnet tailnet = parseTailnetStatus(fixture("running.json"));
        QCOMPARE(tailnet.state, TailnetState::Running);
        QCOMPARE(names(tailnet.peers), (QStringList{"gamer", "gx10-f5f4", "iphone-15", "lab", "macbook", "pixel-8", "studio"}));
        const TailnetPeer lab = tailnet.peers.at(3);
        QCOMPARE(lab.dns, QStringLiteral("lab.tail1234.ts.net"));
        QCOMPARE(lab.os, QStringLiteral("linux"));
        QVERIFY(!lab.online);
        QCOMPARE(lab.lastSeen.date(), QDate(2026, 12, 4));
        QVERIFY(!tailnet.peers.at(6).lastSeen.isValid()); // online: tailscale says year 1
    }

    void aLoggedOutOrEmptyNetwork() {
        const Tailnet out = parseTailnetStatus(fixture("logged-out.json"));
        QCOMPARE(out.state, TailnetState::LoggedOut);
        QVERIFY(out.peers.isEmpty());
        const Tailnet alone = parseTailnetStatus(fixture("no-peers.json"));
        QCOMPARE(alone.state, TailnetState::Running);
        QVERIFY(alone.peers.isEmpty());
        QCOMPARE(parseTailnetStatus("not json").state, TailnetState::Failed);
        QCOMPARE(parseTailnetStatus("{}").state, TailnetState::Failed);
    }

    // The runner: no tailscale, one that overran 2 s, a daemon that is not running (its stderr is the detail), a good answer.
    void theRunnersAnswers() {
        QStringList asked;
        int limit = 0;
        const auto runner = [&](TailnetRun run) {
            return [&, run](const QStringList &arguments, int timeoutMs) {
                asked = arguments;
                limit = timeoutMs;
                return run;
            };
        };
        QCOMPARE(tailnetPeers(runner(ran(false, false))).state, TailnetState::NotInstalled);
        QCOMPARE(asked, (QStringList{"status", "--json"}));
        QCOMPARE(limit, 2000);
        QCOMPARE(tailnetPeers(runner(ran(true, false))).state, TailnetState::Failed);
        const Tailnet down = tailnetPeers(runner(ran(true, true, 1, {}, "failed to connect to local tailscaled; it doesn't appear to be running\n")));
        QCOMPARE(down.state, TailnetState::Failed);
        QCOMPARE(down.detail, QStringLiteral("failed to connect to local tailscaled; it doesn't appear to be running"));
        QCOMPARE(tailnetPeers(runner(ran(true, true, 0, fixture("running.json")))).peers.size(), 7);
    }

    // The rows: online Linux, offline Linux (greyed, still choosable), then macOS and Windows (not choosable: the helper needs Linux);
    // phones and tablets only counted; omarchy-local-ai's hosts said; a machine already in the list marked Added with its entry.
    void theFieldsRows() {
        const QList<TailnetPeer> peers = parseTailnetStatus(fixture("running.json")).peers;
        const QList<ProviderInstance> instances{entry("This machine", "omarchy"), entry("gx10-f5f4", "omarchy", "https://gx10-f5f4.tail1234.ts.net"),
                                                entry("SSH host", "ssh", "ssh://me@studio")};
        const TailnetChoices choices = tailnetChoices(peers, instances, {"gx10-f5f4"}, kNow);
        QStringList order;
        for (const TailnetChoice &row : choices.rows)
            order << row.peer.name;
        QCOMPARE(order, (QStringList{"gx10-f5f4", "studio", "lab", "gamer", "macbook"}));
        QCOMPARE(choices.devices, 2);

        QCOMPARE(rowNamed(choices, "studio").line, QStringLiteral("Linux · online"));
        QCOMPARE(rowNamed(choices, "lab").line, QStringLiteral("Linux · offline, last seen 3 days ago"));
        QVERIFY(rowNamed(choices, "lab").choosable);
        QCOMPARE(rowNamed(choices, "macbook").line, QStringLiteral("macOS · the Fugue helper needs Linux"));
        QVERIFY(!rowNamed(choices, "macbook").choosable);
        QCOMPARE(rowNamed(choices, "gamer").line, QStringLiteral("Windows · the Fugue helper needs Linux"));
        QCOMPARE(rowNamed(choices, "gx10-f5f4").line, QStringLiteral("Linux · online · omarchy-local-ai found there"));

        // Added through machineOf: the found omarchy entry by its address, the ssh entry by its destination's host.
        QCOMPARE(rowNamed(choices, "gx10-f5f4").added, QStringLiteral("gx10-f5f4"));
        QCOMPARE(rowNamed(choices, "studio").added, QStringLiteral("SSH host"));
        QVERIFY(rowNamed(choices, "lab").added.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestTailnet)
#include "test_tailnet.moc"
