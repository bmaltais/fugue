#include "engine/host_folders.h"

#include <QCoreApplication>

#include <algorithm>

namespace fugue {

namespace {

// "310 GB", with one decimal under 10.
QString gigabytes(qint64 bytes) {
    const double gb = double(bytes) / 1e9;
    return gb < 10 ? QStringLiteral("%1 GB").arg(gb, 0, 'f', 1) : QStringLiteral("%1 GB").arg(qRound64(gb));
}

bool samePlace(const QString &setting, const QString &root) {
    if (setting == root)
        return true;
    return setting.startsWith(QLatin1String("~/")) && root.endsWith(setting.mid(1));
}

} // namespace

int HostFolders::found() const {
    return int(std::count_if(folders.cbegin(), folders.cend(), [](const HostFolder &each) { return each.files > 0; }));
}

QStringList HostFolders::empty() const {
    QStringList paths;
    for (const HostFolder &each : folders)
        if (each.files == 0)
            paths << each.path;
    return paths;
}

QStringList hostFolderSetting(const ProviderInstance &instance) {
    return instance.settings.value(QStringLiteral("models")).toString().split(QLatin1Char(':'), Qt::SkipEmptyParts);
}

HostFolders hostFolders(const ProviderInstance &instance, const HostModelList &list) {
    HostFolders result;
    result.known = list.supported && list.known();
    const QStringList setting = hostFolderSetting(instance);
    result.configured = !setting.isEmpty();
    for (const QString &path : setting) {
        int files = 0;
        if (result.known)
            files = int(std::count_if(list.models.cbegin(), list.models.cend(), [&](const HostModel &each) { return samePlace(path, each.root); }));
        result.folders.append({path, files});
    }
    const QString cache = instance.settings.value(QStringLiteral("cache")).toString();
    if (!result.configured && result.known) // the host's own choice: the roots its files are under
        for (const HostModel &each : list.models) {
            // The helper lists its fetch cache as a root too; it is no model folder, and --models must never name it (the helper refuses).
            if (each.root.isEmpty() || (!cache.isEmpty() && samePlace(cache, each.root)))
                continue;
            const auto at = std::find_if(result.folders.begin(), result.folders.end(), [&](const HostFolder &folder) { return folder.path == each.root; });
            if (at == result.folders.end())
                result.folders.append({each.root, 1});
            else
                ++at->files;
        }
    return result;
}

QString hostFoldersText(const HostFolders &folders, const HostModelList &list) {
    const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::HostFolders", text); };
    if (!list.supported)
        return tr("Its helper is too old to list its models");
    if (!folders.known)
        return {};
    if (!folders.configured)
        return folders.folders.isEmpty() ? tr("No model folders found in the host's usual places")
                                         : tr("Model folders found: %1 (the host's usual places)").arg(folders.folders.size());
    QString text = tr("Model folders found: %1 of %2").arg(folders.found()).arg(folders.folders.size());
    if (const QStringList none = folders.empty(); !none.isEmpty())
        text += tr(". No models in %1").arg(none.join(QStringLiteral(", ")));
    return text;
}

QString hostCacheText(const ProviderInstance &instance, const HostModelList &list) {
    const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::HostFolders", text); };
    const QString none = tr("No fetch cache: models must already be on the host");
    if (instance.type == QLatin1String("ssh") && instance.settings.value(QStringLiteral("cache")).toString().isEmpty())
        return none; // the helper is started with no --cache
    if (!list.supported || !list.known())
        return {};
    if (!list.fetchEnabled)
        return none;
    QString text = list.fetchFreeBytes >= 0 ? tr("Fetch cache: %1 free").arg(gigabytes(list.fetchFreeBytes)) : tr("Fetch cache is on");
    if (list.fetchQuotaBytes >= 0)
        text += tr(", limit %1").arg(gigabytes(list.fetchQuotaBytes));
    return text;
}

} // namespace fugue
