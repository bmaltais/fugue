#include "engine/onnx_addon.h"

#include <QRegularExpression>

namespace fugue {

QString onnxAddonAsset(const QString &arch) {
    if (arch == QLatin1String("x86_64") || arch == QLatin1String("aarch64"))
        return QStringLiteral("fugue-helper-onnx-cuda-%1-linux.tar.zst").arg(arch);
    return {};
}

int driverMajorOf(const QString &text) {
    static const QRegularExpression version(QStringLiteral("^([0-9]{1,4})(\\.[0-9.]*)?$"));
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;
        const QRegularExpressionMatch match = version.match(trimmed);
        return match.hasMatch() ? match.captured(1).toInt() : 0;
    }
    return 0;
}

OnnxAddonDecision decideOnnxAddon(const OnnxAddonHost &host, const QString &releaseSha) {
    OnnxAddonDecision decision;
    decision.version = host.installed ? host.installedVersion : QString();
    const QString asset = onnxAddonAsset(host.arch);
    // The add-on in place now is kept unless it is replaced below: an old host with a card its driver cannot run still shows what it has.
    const auto standing = [&] { return host.installed ? OnnxAddonState::Installed : OnnxAddonState::NotInstalled; };
    if (host.os != QLatin1String("Linux") || asset.isEmpty() || !host.nvidia) {
        decision.state = OnnxAddonState::NotNeeded;
        return decision;
    }
    if (host.driverMajor > 0 && host.driverMajor < kOnnxAddonMinDriver) {
        decision.state = OnnxAddonState::DriverTooOld;
        decision.note = QStringLiteral("driver %1 is too old for the ONNX CUDA add-on (needs %2)").arg(host.driverMajor).arg(kOnnxAddonMinDriver);
        decision.version = QString::number(host.driverMajor); // the status line names the driver
        return decision;
    }
    if (host.driverMajor == 0) { // the card answered but not its driver: nothing is installed on a guess
        decision.state = standing();
        return decision;
    }
    if (releaseSha.isEmpty()) {
        decision.state = standing();
        if (!host.installed) {
            decision.state = OnnxAddonState::NotInRelease;
            decision.note = QStringLiteral("this release has no ONNX CUDA add-on for %1").arg(host.arch);
        }
        return decision;
    }
    if (host.installed && host.installedSha == releaseSha) {
        decision.state = OnnxAddonState::Installed;
        return decision;
    }
    decision.state = host.installed ? OnnxAddonState::Outdated : OnnxAddonState::NotInstalled;
    decision.install = true;
    decision.asset = asset;
    decision.sha256 = releaseSha;
    decision.needKb = host.installed ? kOnnxAddonReplaceKb : kOnnxAddonFreshKb;
    return decision;
}

QString onnxAddonStatusText(const OnnxAddonDecision &decision) {
    const QString head = QStringLiteral("ONNX CUDA add-on: ");
    switch (decision.state) {
    case OnnxAddonState::NotNeeded: return head + QStringLiteral("not needed (no GPU)");
    case OnnxAddonState::DriverTooOld:
        return head + QStringLiteral("driver too old (%1; needs %2)").arg(decision.version, QString::number(kOnnxAddonMinDriver));
    case OnnxAddonState::NotInRelease: return head + QStringLiteral("not installed (this release has none)");
    case OnnxAddonState::NotInstalled: return head + QStringLiteral("not installed");
    case OnnxAddonState::Outdated:
        return head + QStringLiteral("installed v%1, an older build").arg(decision.version);
    case OnnxAddonState::Installed:
        return head + (decision.version.isEmpty() ? QStringLiteral("installed") : QStringLiteral("installed v%1").arg(decision.version));
    }
    return head;
}

QString onnxAddonStateName(OnnxAddonState state) {
    switch (state) {
    case OnnxAddonState::NotNeeded: return QStringLiteral("not_needed");
    case OnnxAddonState::DriverTooOld: return QStringLiteral("driver_too_old");
    case OnnxAddonState::NotInRelease: return QStringLiteral("not_in_release");
    case OnnxAddonState::NotInstalled: return QStringLiteral("not_installed");
    case OnnxAddonState::Outdated: return QStringLiteral("outdated");
    case OnnxAddonState::Installed: return QStringLiteral("installed");
    }
    return {};
}

bool capabilityNeedsOnnxAddon(const QString &capability) {
    static const QStringList kCapabilities{QStringLiteral("image.depth"),      QStringLiteral("image.removebg"), QStringLiteral("image.segment"),
                                           QStringLiteral("image.find"),       QStringLiteral("image.object3d"), QStringLiteral("image.removeobject"), QStringLiteral("image.reconstruct")};
    return kCapabilities.contains(capability);
}

QString onnxAddonOfferText(const QStringList &hosts, bool needed) {
    const QString names = hosts.size() > 1 ? QStringLiteral("%1 and %2").arg(hosts.mid(0, hosts.size() - 1).join(QStringLiteral(", ")), hosts.last()) : hosts.value(0);
    return QStringLiteral("%1 %2 no ONNX CUDA add-on, %3. Install it now? It is about 1.1 GB and takes a few minutes (2 to 10, by the host's connection).")
        .arg(names, hosts.size() > 1 ? QStringLiteral("have") : QStringLiteral("has"),
             needed ? QStringLiteral("which this step needs") : QStringLiteral("which this step runs faster with (without it, it runs on the processor)"));
}

} // namespace fugue
