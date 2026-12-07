// What a Providers line may honestly say about a service: from its kind and what a describe came to (provider_check.h).

#include <QtTest>

#include "engine/provider_check.h"

using namespace fugue;

namespace {

ProviderInstance entry(const QString &type, const QString &address = {}) {
    ProviderInstance instance;
    instance.name = type;
    instance.type = type;
    instance.address = address;
    return instance;
}

Result<Description> answered(int models) {
    Description description;
    CapabilityOffer offer;
    offer.capability = QStringLiteral("text.generate");
    for (int at = 0; at < models; ++at)
        offer.models.append(OfferedModel{});
    description.capabilities.append(offer);
    return Result<Description>(description);
}

Result<Description> failed(const QString &message, const QString &code = QStringLiteral("provider_unreachable")) {
    return Result<Description>(makeError(code, message));
}

} // namespace

class TestProviderCheck : public QObject {
    Q_OBJECT
private slots:
    void anAnswerCountsItsModels() {
        const ProviderCheck check = checkOf(answered(3), 1000);
        QCOMPARE(check.state, CheckState::Answered);
        QCOMPARE(check.models, 3);
        QCOMPARE(check.at, qint64(1000));
        QVERIFY(check.reason.isEmpty());
    }

    void aFailureSaysWhy() {
        QCOMPARE(checkOf(failed("gx10 is not answering at https://gx10 (Host not found)."), 0).state, CheckState::NoAnswer);
        QCOMPARE(checkOf(failed("gx10 said nothing for 6 seconds."), 0).reason, QStringLiteral("it did not answer in time"));
        const ProviderCheck refused = checkOf(failed("omarchy-local-ai refused the key (HTTP 401)."), 0);
        QCOMPARE(refused.state, CheckState::KeyRefused);
        QVERIFY(!refused.reason.isEmpty());
        const ProviderCheck absent = checkOf(failed("Omarchy's local models are not set up on this machine (no status.json)."), 0);
        QCOMPARE(absent.state, CheckState::NotFound);
        QVERIFY(!absent.reason.isEmpty());
    }

    void eachWayToNotAnswerHasItsOwnSentence() {
        const ProviderCheck noKey = checkOf(failed("No key to talk to Omarchy's model servers (no ~/.config/omarchy/agent-local/key)."), 0);
        const ProviderCheck unpaired = checkOf(failed("This machine is not paired with gx10-f5f4.taild10b64.ts.net."), 0);
        const ProviderCheck silent = checkOf(failed("gx10 is not answering at https://gx10."), 0);
        QCOMPARE(noKey.state, CheckState::NoAnswer);
        QCOMPARE(unpaired.state, CheckState::NoAnswer);
        QVERIFY(noKey.reason != unpaired.reason);
        QVERIFY(noKey.reason != silent.reason);
        QVERIFY(unpaired.reason != silent.reason);
    }

    void runningWithNoModelsSaysSo() {
        QCOMPARE(readinessOf(ServiceKind::FoundLocal, checkOf(answered(0), 0), false).id, QStringLiteral("runningEmpty"));
        QCOMPARE(readinessOf(ServiceKind::Network, checkOf(answered(0), 0), false).id, QStringLiteral("online"));
    }

    void theKindOfAnEntryDecidesWhatIsAsked() {
        QCOMPARE(serviceKindOf(entry("omarchy")), ServiceKind::FoundLocal);
        QCOMPARE(serviceKindOf(entry("fugue-helper")), ServiceKind::LocalHelper);
        QCOMPARE(serviceKindOf(entry("omarchy", "https://gx10-f5f4.taild10b64.ts.net")), ServiceKind::Network);
        QCOMPARE(serviceKindOf(entry("fugue-helper", "http://100.84.169.13:8787")), ServiceKind::Network);
        QCOMPARE(serviceKindOf(entry("http", "http://192.168.1.20:8080")), ServiceKind::Network);
        QCOMPARE(serviceKindOf(entry("http", "https://api.openai.com/v1")), ServiceKind::Cloud);
        QCOMPARE(serviceKindOf(entry("runpod")), ServiceKind::RunPod);
        QCOMPARE(serviceKindOf(entry("ssh", "ssh://studio")), ServiceKind::Ssh);

        QVERIFY(isCheckedOnOpen(entry("omarchy")));
        QVERIFY(isCheckedOnOpen(entry("omarchy", "https://gx10-f5f4.taild10b64.ts.net")));
        QVERIFY(!isCheckedOnOpen(entry("fugue-helper"))); // asking would start it
        QVERIFY(!isCheckedOnOpen(entry("ssh", "ssh://studio"))); // an ssh session is opened by its own Test only
        QVERIFY(!isCheckedOnOpen(entry("http", "https://api.openai.com/v1"))); // nothing is sent to a cloud service to learn what its key says
        ProviderInstance off = entry("omarchy");
        off.enabled = false;
        QVERIFY(!isCheckedOnOpen(off));
    }

    void aServiceIsReadyOnlyOnceItAnswered() {
        const ProviderCheck none;
        QCOMPARE(readinessOf(ServiceKind::Network, none, false).id, QStringLiteral("notChecked"));
        QCOMPARE(readinessOf(ServiceKind::FoundLocal, none, false).id, QStringLiteral("notChecked"));
        QCOMPARE(readinessOf(ServiceKind::Network, ProviderCheck{CheckState::Checking, {}, 0, 0}, false).id, QStringLiteral("checking"));
        QCOMPARE(readinessOf(ServiceKind::Network, checkOf(answered(1), 0), false).id, QStringLiteral("online"));
        QCOMPARE(readinessOf(ServiceKind::FoundLocal, checkOf(answered(1), 0), false).id, QStringLiteral("running"));
        const Readiness silent = readinessOf(ServiceKind::Network, checkOf(failed("x is not answering at y."), 0), false);
        QCOMPARE(silent.id, QStringLiteral("notAnswering"));
        QVERIFY(!silent.reason.isEmpty());
        QCOMPARE(readinessOf(ServiceKind::Network, checkOf(failed("x refused the key."), 0), false).id, QStringLiteral("keyRefused"));
        QCOMPARE(readinessOf(ServiceKind::FoundLocal, checkOf(failed("not set up on this machine"), 0), false).id, QStringLiteral("notFound"));
    }

    void whatIsNotAskedIsNotClaimed() {
        QCOMPARE(readinessOf(ServiceKind::Cloud, ProviderCheck{}, false).id, QStringLiteral("notChecked"));
        QCOMPARE(readinessOf(ServiceKind::Ssh, ProviderCheck{}, false).id, QStringLiteral("notChecked"));
        QCOMPARE(readinessOf(ServiceKind::LocalHelper, ProviderCheck{}, true).id, QStringLiteral("idle"));
        const Readiness none = readinessOf(ServiceKind::LocalHelper, ProviderCheck{}, false);
        QCOMPARE(none.id, QStringLiteral("notFound"));
        QVERIFY(!none.reason.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestProviderCheck)
#include "test_provider_check.moc"
