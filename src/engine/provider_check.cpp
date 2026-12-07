#include "engine/provider_check.h"

#include "engine/remote_consent.h"

namespace fugue {

ProviderCheck checkOf(const Result<Description> &described, qint64 now) {
    ProviderCheck check;
    check.at = now;
    if (described.ok()) {
        check.state = CheckState::Answered;
        for (const CapabilityOffer &offer : described.value().capabilities)
            check.models += int(offer.models.size());
        return check;
    }
    const Errors errors = described.errors();
    const QString message = errors.isEmpty() ? QString() : errors.first().message;
    if (message.contains(QLatin1String("refused the key"), Qt::CaseInsensitive)) {
        check.state = CheckState::KeyRefused;
        check.reason = QStringLiteral("it refused the key");
    } else if (message.contains(QLatin1String("not set up"), Qt::CaseInsensitive) || (!errors.isEmpty() && errors.first().code == QLatin1String("file_not_found"))) {
        check.state = CheckState::NotFound;
        check.reason = QStringLiteral("it is not set up on this computer");
    } else if (message.startsWith(QLatin1String("No key "), Qt::CaseInsensitive)) {
        check.state = CheckState::NoAnswer;
        check.reason = QStringLiteral("it has no key on this computer");
    } else if (message.contains(QLatin1String("not paired with"), Qt::CaseInsensitive)) {
        check.state = CheckState::NoAnswer;
        check.reason = QStringLiteral("this computer is not paired with it");
    } else {
        check.state = CheckState::NoAnswer;
        check.reason = message.contains(QLatin1String("said nothing"), Qt::CaseInsensitive) ? QStringLiteral("it did not answer in time") : QStringLiteral("nothing answered at its address");
    }
    return check;
}

ServiceKind serviceKindOf(const ProviderInstance &instance) {
    if (instance.type == QLatin1String("runpod"))
        return ServiceKind::RunPod;
    if (instance.type == QLatin1String("ssh") || instance.address.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive))
        return ServiceKind::Ssh;
    if (instance.type == QLatin1String("omarchy") && instance.address.isEmpty())
        return ServiceKind::FoundLocal;
    if (instance.type == QLatin1String("fugue-helper") && instance.address.isEmpty())
        return ServiceKind::LocalHelper;
    if (placementOf(instance) != Placement::OffMachine && (instance.type == QLatin1String("omarchy") || instance.type == QLatin1String("fugue-helper") || instance.type == QLatin1String("http")))
        return ServiceKind::Network;
    return ServiceKind::Cloud;
}

bool isCheckedOnOpen(const ProviderInstance &instance) {
    const ServiceKind kind = serviceKindOf(instance);
    return instance.enabled && (kind == ServiceKind::FoundLocal || kind == ServiceKind::Network);
}

Readiness readinessOf(ServiceKind kind, const ProviderCheck &check, bool helperInstalled) {
    switch (kind) {
    case ServiceKind::LocalHelper:
        return {helperInstalled ? QStringLiteral("idle") : QStringLiteral("notFound"), helperInstalled ? QString() : QStringLiteral("no Fugue helper is installed here")};
    case ServiceKind::RunPod:
        return {QStringLiteral("stopped"), {}};
    case ServiceKind::Cloud:
    case ServiceKind::Ssh:
        return {QStringLiteral("notChecked"), {}};
    case ServiceKind::FoundLocal:
    case ServiceKind::Network:
        break;
    }
    switch (check.state) {
    case CheckState::Answered:
        if (kind == ServiceKind::FoundLocal)
            return {check.models > 0 ? QStringLiteral("running") : QStringLiteral("runningEmpty"), {}};
        return {QStringLiteral("online"), {}};
    case CheckState::Checking:
        return {QStringLiteral("checking"), {}};
    case CheckState::NoAnswer:
        return {QStringLiteral("notAnswering"), check.reason};
    case CheckState::KeyRefused:
        return {QStringLiteral("keyRefused"), check.reason};
    case CheckState::NotFound:
        return {QStringLiteral("notFound"), check.reason};
    case CheckState::NotChecked:
        break;
    }
    return {QStringLiteral("notChecked"), {}};
}

} // namespace fugue
