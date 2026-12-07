#include "engine/provider_machine.h"

#include "engine/remote_consent.h"
#include "engine/ssh_session.h"

#include <QCoreApplication>
#include <QHostAddress>
#include <QJsonObject>
#include <QUrl>

namespace fugue {

namespace {

Machine named(const QString &name) {
    return Machine{QStringLiteral("host:") + name.toLower(), name, MachineKind::Network};
}

QString managedHost(const ProviderInstance &instance) {
    return instance.settings.value(QStringLiteral("managed")).toObject().value(QStringLiteral("host")).toString().trimmed();
}

// "gx10-f5f4.taild10b64.ts.net" is gx10-f5f4; an address stays whole.
QString shortName(const QString &host) {
    QHostAddress address;
    return address.setAddress(host) ? host : host.section(QLatin1Char('.'), 0, 0);
}

} // namespace

Machine machineOf(const ProviderInstance &instance) {
    const QString chosen = instance.settings.value(QStringLiteral("machine")).toString().trimmed();
    if (!chosen.isEmpty()) {
        if (chosen.compare(QLatin1String("This computer"), Qt::CaseInsensitive) == 0)
            return Machine{QStringLiteral("this"), QCoreApplication::translate("fugue::ProviderMachine", "This computer"), MachineKind::ThisComputer};
        return named(chosen);
    }
    if (instance.type == QLatin1String("runpod"))
        return Machine{QStringLiteral("runpod"), QStringLiteral("RunPod"), MachineKind::RunPod};
    if (instance.type == QLatin1String("ssh")) {
        QString destination = sshDestinationOf(instance.address);
        destination = destination.mid(destination.indexOf(QLatin1Char('@')) + 1); // user@host: the host
        return named(destination.isEmpty() ? QCoreApplication::translate("fugue::ProviderMachine", "Not set up yet") : shortName(destination));
    }
    const QString paired = managedHost(instance);
    if (!paired.isEmpty())
        return named(shortName(paired));
    switch (placementOf(instance)) {
    case Placement::ThisMachine:
        return Machine{QStringLiteral("this"), QCoreApplication::translate("fugue::ProviderMachine", "This computer"), MachineKind::ThisComputer};
    case Placement::OwnHost: {
        const QString host = hostOf(instance);
        return named(host.isEmpty() ? instance.name : shortName(host));
    }
    case Placement::OffMachine:
        break;
    }
    return Machine{QStringLiteral("cloud"), QCoreApplication::translate("fugue::ProviderMachine", "Cloud services"), MachineKind::Cloud};
}

Origin originOf(const ProviderInstance &instance) {
    if (machineOf(instance).kind == MachineKind::ThisComputer)
        return Origin::None;
    if (instance.type == QLatin1String("omarchy"))
        return Origin::Found;
    if (!managedHost(instance).isEmpty())
        return Origin::Paired;
    return Origin::Added;
}

bool isFound(const ProviderInstance &instance) {
    if (instance.type == QLatin1String("omarchy")) {
        if (instance.address.isEmpty())
            return true;
        const QString host = QUrl(instance.address).host();
        return !host.isEmpty() && instance.name == shortName(host); // `network.json` names the entry after its host; one the person added has its own name
    }
    return instance.type == QLatin1String("fugue-helper") && instance.address.isEmpty() && instance.name == QLatin1String("Fugue helper");
}

QList<ProviderInstance> orderByMachine(QList<ProviderInstance> instances) {
    QList<QString> order; // machine ids, as they first appear
    QList<QList<ProviderInstance>> groups;
    for (ProviderInstance &instance : instances) {
        const QString id = machineOf(instance).id;
        qsizetype at = order.indexOf(id);
        if (at < 0) {
            order.append(id);
            groups.append(QList<ProviderInstance>());
            at = order.size() - 1;
        }
        groups[at].append(std::move(instance));
    }
    QList<ProviderInstance> ordered;
    for (QList<ProviderInstance> &group : groups)
        ordered += std::move(group);
    return ordered;
}

} // namespace fugue
