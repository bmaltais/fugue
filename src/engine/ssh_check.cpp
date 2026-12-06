#include "engine/ssh_check.h"

#include <QCoreApplication>
#include <QTimer>

#include "engine/host_folders.h"
#include "engine/host_models.h"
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

void checkSshHost(const ProviderInstance &instance, std::function<void(const SshCheck &)> done, bool withFolders) {
    const Result<std::shared_ptr<Provider>> made = createProvider(instance);
    if (!made.ok())
        return done({false, made.error().message, made.error().hint, {}, {}});
    const std::shared_ptr<Provider> provider = made.value();
    const QString name = instance.name;
    provider->describe([provider, instance, name, withFolders, done = std::move(done)](const Result<Description> &described) {
        // The provider is in the middle of its own reply handler: it goes after this call has returned, not inside it.
        QTimer::singleShot(0, [provider] {});
        if (!described.ok())
        {
            SshCheck failed{false, described.error().message, described.error().hint, {}, {}};
            const SshProblem problem = SshSession::forHost(sshHostOf(instance))->lastProblem();
            failed.helperMissing = problem.helperMissing;
            failed.noModelFolders = problem.noModelFolders;
            return done(failed);
        }
        rememberPairedHelper(instance, described.value()); // its build, for "Update <host>" (engine/helper_update.h)
        SshCheck check{true, sshConnectedText(described.value(), name), {}, {}, {}};
        check.described = described.value();
        check.warning = SshSession::forHost(sshHostOf(instance))->notice();
        if (!withFolders)
            return done(check);
        // The model folders and the fetch cache, from the host's `models` answer (kept, so the row shows them after the Test too).
        HostModelCache::shared().refresh(instance, false, {}, [instance, check, done](const HostModelList &list) mutable {
            QStringList lines{check.text};
            if (const QString folders = hostFoldersText(hostFolders(instance, list), list); !folders.isEmpty())
                lines << folders;
            else if (!list.error.isEmpty())
                lines << QCoreApplication::translate("fugue::SshCheck", "Could not list its models: %1").arg(list.error);
            if (const QString cache = hostCacheText(instance, list); !cache.isEmpty())
                lines << cache;
            check.text = lines.join(QLatin1Char('\n'));
            done(check);
        });
    });
}

} // namespace fugue
