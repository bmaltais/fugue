#include "engine/provider_machine.h"

#include "engine/remote_consent.h"
#include "engine/ssh_session.h"

#include <QCoreApplication>
#include <algorithm>
#include <QHostAddress>
#include <QJsonObject>
#include <QUrl>

namespace fugue {

namespace {

Machine named(const QString &name, const QString &title) {
    return Machine{QStringLiteral("host:") + name.toLower(), title, MachineKind::Network};
}
Machine named(const QString &name) { return named(name, name); }

Machine thisComputer() {
    return Machine{QStringLiteral("this"), QCoreApplication::translate("fugue::ProviderMachine", "This computer"), MachineKind::ThisComputer};
}

QString managedHost(const ProviderInstance &instance) {
    return instance.settings.value(QStringLiteral("managed")).toObject().value(QStringLiteral("host")).toString().trimmed();
}

// The host of "user@host", "host:2222", "[::1]:22", "192.168.1.5:22" or a bare IPv6 address: no user, no port.
QString hostPart(QString text) {
    text = text.mid(text.indexOf(QLatin1Char('@')) + 1);
    if (text.startsWith(QLatin1Char('['))) {
        const qsizetype close = text.indexOf(QLatin1Char(']'));
        return close < 0 ? text.mid(1) : text.mid(1, close - 1);
    }
    if (text.count(QLatin1Char(':')) == 1)
        text = text.section(QLatin1Char(':'), 0, 0);
    return text;
}

// "gx10-f5f4.taild10b64.ts.net" is gx10-f5f4; an address stays whole.
QString shortName(const QString &destination) {
    const QString host = hostPart(destination);
    QHostAddress address;
    return address.setAddress(host) ? host : host.section(QLatin1Char('.'), 0, 0);
}

} // namespace

Machine machineOf(const ProviderInstance &instance) {
    const QString chosen = instance.settings.value(QStringLiteral("machine")).toString().trimmed();
    if (!chosen.isEmpty()) {
        // Matched by the untranslated name and by the translated one, so a file written in one language reads in another.
        if (chosen.compare(QLatin1String("This computer"), Qt::CaseInsensitive) == 0 || chosen.compare(thisComputer().title, Qt::CaseInsensitive) == 0)
            return thisComputer();
        return named(chosen);
    }
    if (instance.type == QLatin1String("runpod"))
        return Machine{QStringLiteral("runpod"), QStringLiteral("RunPod"), MachineKind::RunPod};
    if (instance.type == QLatin1String("ssh")) {
        // Through a jump host the person's network is the jump's: placementOf says off this machine, so this goes with the cloud services.
        // Only the `jump` setting is read: a ProxyJump in ssh's own config would need `ssh -G`, and ordering the list must never start ssh.
        if (!instance.settings.value(QStringLiteral("jump")).toString().trimmed().isEmpty())
            return Machine{QStringLiteral("cloud"), QCoreApplication::translate("fugue::ProviderMachine", "Cloud services"), MachineKind::Cloud};
        const QString destination = sshDestinationOf(instance.address);
        // No destination yet: its own machine, by an id that is not the translated title.
        return destination.isEmpty() ? named(QString(), QCoreApplication::translate("fugue::ProviderMachine", "Not set up yet")) : named(shortName(destination));
    }
    const QString paired = managedHost(instance);
    if (!paired.isEmpty())
        return named(shortName(paired));
    switch (placementOf(instance)) {
    case Placement::ThisMachine:
        return thisComputer();
    case Placement::OwnHost: {
        const QString host = hostOf(instance);
        return named(host.isEmpty() ? instance.name : shortName(host));
    }
    case Placement::OffMachine:
        break;
    }
    return Machine{QStringLiteral("cloud"), QCoreApplication::translate("fugue::ProviderMachine", "Cloud services"), MachineKind::Cloud};
}

QString serviceProduct(const ProviderInstance &instance) {
    if (instance.type == QLatin1String("omarchy"))
        return QStringLiteral("omarchy-local-ai");
    if (instance.type == QLatin1String("fugue-helper"))
        return QCoreApplication::translate("fugue::ProviderMachine", "Fugue helper");
    if (instance.type == QLatin1String("ssh"))
        return QCoreApplication::translate("fugue::ProviderMachine", "Fugue helper over ssh");
    if (instance.type == QLatin1String("runpod"))
        return QCoreApplication::translate("fugue::ProviderMachine", "Fugue helper on a pod");
    return {};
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

bool isFound(const ProviderInstance &instance, const QList<ProviderInstance> &detected) {
    return std::any_of(detected.cbegin(), detected.cend(), [&](const ProviderInstance &each) {
        return each.name == instance.name && each.type == instance.type && each.address == instance.address;
    });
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
