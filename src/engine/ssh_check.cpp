#include "engine/ssh_check.h"

#include <QCoreApplication>
#include <QTimer>

#include "engine/ssh_session.h"

#include <memory>

namespace fugue {

QString sshConnectedText(const Description &description, const QString &name) {
    const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::SshCheck", text); };
    QString gpu = description.gpu;
    if (gpu.isEmpty())
        gpu = tr("no GPU reported");
    QString text = tr("Connected: %1").arg(gpu);
    if (description.helperVersion.isEmpty()) {
        text += tr(", an older helper (it reports no build)");
    } else {
        text += tr(", helper %1").arg(description.helperVersion);
        if (!description.engineFork.isEmpty())
            text += tr(", engine %1").arg(description.engineFork.left(7));
        if (description.buildMatches())
            text += tr(" (matches this Fugue)");
        else if (const QString reason = description.linkedJobsOffReason(name); !reason.isEmpty())
            text += QStringLiteral(" (%1)").arg(reason);
    }
    return text;
}

void checkSshHost(const ProviderInstance &instance, std::function<void(const SshCheck &)> done) {
    const Result<std::shared_ptr<Provider>> made = createProvider(instance);
    if (!made.ok())
        return done({false, made.error().message, made.error().hint, {}, {}});
    const std::shared_ptr<Provider> provider = made.value();
    const QString name = instance.name;
    provider->describe([provider, instance, name, done = std::move(done)](const Result<Description> &described) {
        // The provider is in the middle of its own reply handler: it goes after this call has returned, not inside it.
        QTimer::singleShot(0, [provider] {});
        if (!described.ok())
            return done({false, described.error().message, described.error().hint, {}, {}});
        rememberPairedHelper(instance, described.value()); // its build, for "Update <host>" (engine/helper_update.h)
        SshCheck check{true, sshConnectedText(described.value(), name), {}, {}, {}};
        check.described = described.value();
        check.warning = SshSession::forHost(sshHostOf(instance))->notice();
        done(check);
    });
}

} // namespace fugue
