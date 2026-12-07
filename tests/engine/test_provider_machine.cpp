// Which machine a provider entry is on, where it came from, and the list in machine order (provider_machine.h).

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/provider_machine.h"
#include "engine/providers.h"

using namespace fugue;

namespace {

ProviderInstance entry(const QString &name, const QString &type, const QString &address = {}, const QJsonObject &settings = {}) {
    ProviderInstance instance;
    instance.name = name;
    instance.type = type;
    instance.address = address;
    instance.settings = settings;
    return instance;
}

QJsonObject paired(const QString &host) { return QJsonObject{{"managed", QJsonObject{{"by", "fugue pair"}, {"host", host}}}}; }

// The owner's providers.json (test3), in its file order.
QList<ProviderInstance> ownersFile() {
    return {entry("This machine", "omarchy"),
            entry("gx10-f5f4", "omarchy", "https://gx10-f5f4.taild10b64.ts.net"),
            entry("Fugue helper", "fugue-helper"),
            entry("RunPod", "runpod"),
            entry("gx10-helper", "fugue-helper", "http://100.84.169.13:8787", paired("gx10-f5f4"))};
}

QStringList names(const QList<ProviderInstance> &list) {
    QStringList result;
    for (const ProviderInstance &instance : list)
        result.append(instance.name);
    return result;
}

} // namespace

class TestProviderMachine : public QObject {
    Q_OBJECT
private slots:
    void theOwnersEntriesFallIntoThreeMachines() {
        const QList<ProviderInstance> file = ownersFile();
        QCOMPARE(machineOf(file[0]).title, QStringLiteral("This computer"));
        QCOMPARE(machineOf(file[2]).id, QStringLiteral("this"));
        QCOMPARE(machineOf(file[1]).title, QStringLiteral("gx10-f5f4")); // the DNS name's first label
        QCOMPARE(machineOf(file[4]).id, machineOf(file[1]).id);          // `managed.host` and the omarchy host's name agree
        QCOMPARE(machineOf(file[1]).kind, MachineKind::Network);
        QCOMPARE(machineOf(file[3]).kind, MachineKind::RunPod);
    }

    void originSaysWhoMadeTheEntry() {
        const QList<ProviderInstance> file = ownersFile();
        QCOMPARE(originOf(file[0]), Origin::None); // this computer's lines carry none
        QCOMPARE(originOf(file[2]), Origin::None);
        QCOMPARE(originOf(file[1]), Origin::Found);
        QCOMPARE(originOf(file[4]), Origin::Paired);
        QCOMPARE(originOf(entry("fal.ai", "fal")), Origin::Added);
        QCOMPARE(originOf(entry("RunPod", "runpod")), Origin::Added);
    }

    void otherKindsOfEntry() {
        QCOMPARE(machineOf(entry("fal.ai", "fal")).kind, MachineKind::Cloud);
        QCOMPARE(machineOf(entry("OpenAI", "http", "https://api.openai.com/v1")).id, QStringLiteral("cloud"));
        QCOMPARE(machineOf(entry("LM Studio", "http", "http://localhost:1234/v1")).kind, MachineKind::ThisComputer);
        QCOMPARE(machineOf(entry("studio", "ssh", "ssh://me@studio")).title, QStringLiteral("studio")); // the host, not the user
        QCOMPARE(machineOf(entry("a helper", "fugue-helper", "http://100.84.1.2:8787")).title, QStringLiteral("100.84.1.2")); // an address stays whole
        QCOMPARE(machineOf(entry("ssh", "ssh")).kind, MachineKind::Network); // no destination yet: not this computer
    }

    void aDestinationIsReducedToItsHost() {
        const auto machine = [](const QString &destination) { return machineOf(entry("h", "ssh", "ssh://" + destination)).title; };
        QCOMPARE(machine("192.168.1.5:22"), QStringLiteral("192.168.1.5"));
        QCOMPARE(machine("me@192.168.1.5"), QStringLiteral("192.168.1.5"));
        QCOMPARE(machine("studio:2222"), QStringLiteral("studio"));
        QCOMPARE(machine("me@studio.example.ts.net:2222"), QStringLiteral("studio"));
        QCOMPARE(machine("[::1]:22"), QStringLiteral("::1"));
        QCOMPARE(machine("me@[fd00::5]"), QStringLiteral("fd00::5"));
        QCOMPARE(machine("fd00::5"), QStringLiteral("fd00::5")); // a bare IPv6 address has no port to cut
    }

    void aHostBehindAJumpIsOffThisMachineLikePlacementOf() {
        const ProviderInstance behind = entry("far", "ssh", "ssh://box", QJsonObject{{"jump", "bastion"}});
        QCOMPARE(machineOf(behind).kind, MachineKind::Cloud);
        QCOMPARE(machineOf(entry("near", "ssh", "ssh://box")).kind, MachineKind::Network);
    }

    void aMachineWithoutADestinationDoesNotTakeItsIdFromTheTitle() {
        const Machine none = machineOf(entry("ssh", "ssh"));
        QCOMPARE(none.id, QStringLiteral("host:"));
        QVERIFY(machineOf(entry("x", "ssh", "ssh://studio")).id != none.id);
    }

    void theMachineFieldWinsAndNeedsNoMigration() {
        const ProviderInstance moved = entry("odd", "fugue-helper", "http://100.84.1.2:8787", QJsonObject{{"machine", "Studio"}});
        QCOMPARE(machineOf(moved).title, QStringLiteral("Studio"));
        QCOMPARE(machineOf(moved).id, machineOf(entry("studio", "ssh", "ssh://studio")).id); // the same machine, whatever the case
        QCOMPARE(machineOf(entry("x", "ssh", "ssh://studio", QJsonObject{{"machine", "This computer"}})).kind, MachineKind::ThisComputer);
    }

    void orderByMachineKeepsEachMachinesEntriesTogetherAndTheirOrder() {
        // Owner's file: gx10-helper moves up beside gx10-f5f4, ahead of RunPod; the order inside a machine is the file's.
        QCOMPARE(names(orderByMachine(ownersFile())),
                 (QStringList{"This machine", "Fugue helper", "gx10-f5f4", "gx10-helper", "RunPod"}));
        QList<ProviderInstance> again = orderByMachine(ownersFile());
        QCOMPARE(names(orderByMachine(again)), names(again)); // stable: ordering an ordered list changes nothing
        QCOMPARE(names(orderByMachine({})), QStringList());
    }

    void aGroupMovedAboveThisComputerStaysAhead() {
        QList<ProviderInstance> list = orderByMachine(ownersFile());
        list = {list[2], list[3], list[0], list[1], list[4]}; // the gx10's group first
        QCOMPARE(names(orderByMachine(list)), (QStringList{"gx10-f5f4", "gx10-helper", "This machine", "Fugue helper", "RunPod"}));
    }

    // The engine orders the list as it loads it, so what a run walks is what the page shows; the file is not rewritten until the next save.
    // What Fugue itself detects is found, by membership: a hand-added entry, even one named like a host, is not; nor is one whose service is gone.
    void foundServicesAreTheOnesFugueDetects() {
        const QList<ProviderInstance> detected{entry("This machine", "omarchy"), entry("Fugue helper", "fugue-helper"),
                                               entry("gx10-f5f4", "omarchy", "https://gx10-f5f4.taild10b64.ts.net")};
        QVERIFY(isFound(entry("This machine", "omarchy"), detected));
        QVERIFY(isFound(entry("Fugue helper", "fugue-helper"), detected));
        QVERIFY(isFound(entry("gx10-f5f4", "omarchy", "https://gx10-f5f4.taild10b64.ts.net"), detected));
        QVERIFY(!isFound(entry("gx10-f5f4", "omarchy", "https://other.example.ts.net"), detected)); // named after a host, but its own address: the person's
        QVERIFY(!isFound(entry("studio", "omarchy", "https://studio.example.ts.net"), detected)); // added by hand, or its host is no longer paired
        QVERIFY(!isFound(entry("Fugue helper 2", "fugue-helper"), detected));
        QVERIFY(!isFound(entry("gx10-helper", "fugue-helper", "http://100.84.169.13:8787", paired("gx10-f5f4")), detected));
        QVERIFY(!isFound(entry("This machine", "omarchy"), {})); // omarchy-local-ai is gone: nothing detects it
    }

    void loadingAFileOrdersItByMachine() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("providers.json");
        QJsonArray array;
        for (const ProviderInstance &instance : ownersFile()) {
            QJsonObject object = instance.settings;
            object.insert("name", instance.name);
            object.insert("type", instance.type);
            if (!instance.address.isEmpty())
                object.insert("address", instance.address);
            array.append(object);
        }
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(QJsonObject{{"providers", array}}).toJson());
        file.close();
        const auto loaded = loadProviderInstances(path);
        QVERIFY(loaded);
        QCOMPARE(names(loaded.value()), (QStringList{"This machine", "Fugue helper", "gx10-f5f4", "gx10-helper", "RunPod"}));
    }
};

QTEST_GUILESS_MAIN(TestProviderMachine)
#include "test_provider_machine.moc"
