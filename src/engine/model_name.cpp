#include "engine/model_name.h"

#include <QHash>

namespace fugue {

namespace {
struct Format {
    const char *extension;
    const char *tag;
};
constexpr Format kFormats[] = {{".safetensors", "safetensors"}, {".gguf", "GGUF"}, {".sft", "safetensors"}};
} // namespace

QString modelDisplayName(const QString &name) {
    for (const Format &format : kFormats) {
        const QLatin1String extension(format.extension);
        if (name.size() > extension.size() && name.endsWith(extension, Qt::CaseInsensitive))
            return name.chopped(extension.size());
    }
    return name;
}

QString modelFormatTag(const QString &name) {
    for (const Format &format : kFormats)
        if (name.endsWith(QLatin1String(format.extension), Qt::CaseInsensitive))
            return QLatin1String(format.tag);
    return {};
}

QSet<QString> modelNamesKeepingExtension(const QStringList &names) {
    QHash<QString, QSet<QString>> byDisplay;
    for (const QString &name : names)
        byDisplay[modelDisplayName(name)].insert(name);
    QSet<QString> keep;
    for (const QSet<QString> &same : std::as_const(byDisplay))
        if (same.size() > 1)
            keep.unite(same);
    return keep;
}

QString modelShownName(const QString &name, const QSet<QString> &keep) {
    return keep.contains(name) ? name : modelDisplayName(name);
}

} // namespace fugue
