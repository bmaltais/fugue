#include "photocraft/photocraft_theme.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>

#include "look_params.h"

namespace fugue {

namespace {

// share/photocraft/craft-theme.json, read once per process.
const QJsonObject &craftTheme() {
    static const QJsonObject theme = [] {
        QFile file(QStringLiteral(":/fugue/photocraft/craft-theme.json"));
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
    }();
    return theme;
}

// Inter, registered once per process and only when this window's theme is first made.
const QString &interFamily() {
    static const QString family = [] {
        if (!qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
            return QString();
        QString name;
        for (const QString &path : {QStringLiteral(":/fonts/inter-regular.ttf"), QStringLiteral(":/fonts/inter-semibold.ttf")}) {
            const int id = QFontDatabase::addApplicationFont(path);
            if (id >= 0 && name.isEmpty())
                name = QFontDatabase::applicationFontFamilies(id).value(0);
        }
        return name;
    }();
    return family;
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// How far a TOML line opens (+) or closes (-) arrays: its brackets outside strings, up to a comment.
int bracketDepth(const QString &line) {
    int depth = 0;
    QChar quote;
    for (qsizetype i = 0; i < line.size(); ++i) {
        const QChar c = line.at(i);
        if (!quote.isNull()) {
            if (c == QLatin1Char('\\') && quote == QLatin1Char('"'))
                ++i;
            else if (c == quote)
                quote = QChar();
        } else if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            quote = c;
        } else if (c == QLatin1Char('#')) {
            break;
        } else if (c == QLatin1Char('[')) {
            ++depth;
        } else if (c == QLatin1Char(']')) {
            --depth;
        }
    }
    return depth;
}

// The string keys of a TOML file's [interface] table (PhotoCraft writes `key = "value"` lines); nothing else is needed from it.
// A header may carry a comment (`[interface] # x`), and a line of an array that spans lines is not a header even when it starts
// with `[` (`recent = [` then `["a"],`).
QHash<QString, QString> interfaceKeys(const QByteArray &toml) {
    static const QRegularExpression keyValue(QStringLiteral(R"(^\s*([A-Za-z0-9_]+)\s*=\s*"([^"]*)\")"));
    static const QRegularExpression header(QStringLiteral(R"(^\[\s*([^\[\]]*?)\s*\]\s*(#.*)?$)"));
    QHash<QString, QString> keys;
    bool inside = false;
    int depth = 0; // > 0 inside an array that spans lines
    for (const QByteArray &raw : toml.split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (depth > 0) {
            depth += bracketDepth(line);
            continue;
        }
        if (line.startsWith(QLatin1Char('['))) {
            const QRegularExpressionMatch match = header.match(line);
            inside = match.hasMatch() && match.captured(1) == QLatin1String("interface");
            continue;
        }
        if (const QRegularExpressionMatch match = keyValue.match(line); inside && match.hasMatch())
            keys.insert(match.captured(1), match.captured(2));
        depth = qMax(0, bracketDepth(line));
    }
    return keys;
}

} // namespace

QString photoCraftConfigFolder() {
    const QString own = qEnvironmentVariable("PHOTOCRAFT_CONFIG_DIR");
    return own.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/photocraft") : own;
}

PhotoCraftTheme::PhotoCraftTheme(QObject *parent)
    : QObject(parent),
      m_config(photoCraftConfigFolder() + QStringLiteral("/config.toml")),
      m_selection(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/ArtCraft/themes/selection.json")),
      m_look(new CanvasLook(this)) {
    // The Flat look (no glow, frost or depth) with PhotoCraft's corners, in u at text size 12 (u = 4 px): a field 3 px, a card 6.
    const look::Preset flat = look::loadPreset(QStringLiteral("flat"));
    QVariantMap params = flat.params;
    params.insert(QStringLiteral("areaLayout"), QStringLiteral("cards"));
    params.insert(QStringLiteral("controlColour"), QStringLiteral("accent"));
    for (const char *name : {"cornerWell", "cornerChip", "cornerSegment"})
        params.insert(QLatin1String(name), 0.75);
    params.insert(QStringLiteral("cornerGroup"), 1.0);
    params.insert(QStringLiteral("cornerCard"), 1.5);
    m_look->setPreset(params);
    look::Sliders sliders;
    sliders.colour = flat.sliders.value(QStringLiteral("colour"), sliders.colour).toDouble();
    sliders.glow = flat.sliders.value(QStringLiteral("glow"), sliders.glow).toDouble();
    sliders.depth = flat.sliders.value(QStringLiteral("depth"), sliders.depth).toDouble();
    m_look->setSliders(sliders); // corners and spacing at their defaults: the corners above are exact
    m_look->setFrost(0);
    m_look->setProperty("tooltipDelay", 600); // PhotoCraft's tooltips show after 600 ms (panel spec 4.2); Fugue's own wait 700

    // PhotoCraft saves by replacing its file: the folders are watched too, and the files again after each change.
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &PhotoCraftTheme::reload);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &PhotoCraftTheme::reload);
    reload();
    apply();
}

PhotoCraftTheme::Choice PhotoCraftTheme::choose(const QByteArray &configToml, const QByteArray &selectionJson, bool systemDark) {
    const QHash<QString, QString> own = interfaceKeys(configToml);
    const QJsonObject suite = QJsonDocument::fromJson(selectionJson).object().value(QLatin1String("suite")).toObject();
    const QJsonObject suiteTheme = suite.value(QLatin1String("theme")).toObject();
    const auto pick = [&](const QString &key, const QString &suiteValue, const QString &fallback) {
        const QString value = own.value(key);
        return !value.isEmpty() ? value : !suiteValue.isEmpty() ? suiteValue : fallback;
    };
    const QString mode = pick(QStringLiteral("appearanceMode"), suite.value(QLatin1String("mode")).toString(), QStringLiteral("dark"));
    Choice choice;
    choice.light = mode == QLatin1String("light") || (mode == QLatin1String("system") && !systemDark);
    const QString fallback = choice.light ? QStringLiteral("craft.pro") : QStringLiteral("craft.artcraft");
    choice.theme = choice.light ? pick(QStringLiteral("lightTheme"), suiteTheme.value(QLatin1String("light")).toString(), fallback)
                                : pick(QStringLiteral("darkTheme"), suiteTheme.value(QLatin1String("dark")).toString(), fallback);
    if (!craftTheme().value(QLatin1String("themes")).toObject().contains(choice.theme))
        choice.theme = fallback;
    return choice;
}

void PhotoCraftTheme::setTextSize(int size) {
    if (size <= 0 || size == m_textSize)
        return;
    m_textSize = size;
    apply();
}

void PhotoCraftTheme::setSystemDark(bool dark) {
    if (dark == m_systemDark)
        return;
    m_systemDark = dark;
    reload();
}

QString PhotoCraftTheme::font() const { return interFamily(); }

void PhotoCraftTheme::reload() {
    // Each file that is there, and the nearest folder of each that is there: a PhotoCraft run for the first time makes its folder
    // while the panel is open. A folder watched only while a nearer one was missing is let go once that one appears.
    QStringList files, folders;
    for (const QString &path : {m_config, m_selection}) {
        if (QFileInfo::exists(path))
            files.append(path);
        QString folder = QFileInfo(path).absolutePath();
        while (!QDir(folder).exists() && QFileInfo(folder).absolutePath() != folder)
            folder = QFileInfo(folder).absolutePath();
        folders.append(folder);
    }
    for (const QString &path : m_watcher.files() + m_watcher.directories())
        if (!files.contains(path) && !folders.contains(path))
            m_watcher.removePath(path);
    for (const QString &path : files + folders)
        if (!m_watcher.files().contains(path) && !m_watcher.directories().contains(path))
            m_watcher.addPath(path);
    const Choice choice = choose(readFile(m_config), readFile(m_selection), m_systemDark);
    if (choice == m_choice && !m_colors.isEmpty())
        return;
    m_choice = choice;
    apply();
}

void PhotoCraftTheme::apply() {
    const QJsonObject palette = craftTheme().value(QLatin1String("themes")).toObject().value(m_choice.theme).toObject()
                                    .value(m_choice.light ? QLatin1String("light") : QLatin1String("dark")).toObject();
    m_colors.clear();
    for (auto it = palette.begin(); it != palette.end(); ++it)
        m_colors.insert(it.key(), QColor(it.value().toString()));
    const double scale = m_textSize / 12.0;
    m_sizes.clear();
    const QJsonObject sizes = craftTheme().value(QLatin1String("sizes")).toObject();
    for (auto it = sizes.begin(); it != sizes.end(); ++it)
        m_sizes.insert(it.key(), it.value().toDouble() * scale);

    const auto colour = [this](const char *name) { return m_colors.value(QLatin1String(name)).value<QColor>(); };
    // The look's own rules derive the rest from these four; the colours the kit controls draw with are then set to PhotoCraft's own.
    const QHash<QString, QColor> base{{QStringLiteral("background"), colour("surfacePanel")}, {QStringLiteral("foreground"), colour("textNormal")},
                                      {QStringLiteral("accent"), colour("accentSolid")}, {QStringLiteral("red"), colour("statusBadSolid")},
                                      {QStringLiteral("green"), colour("statusGoodSolid")}, {QStringLiteral("yellow"), colour("statusWarnSolid")},
                                      {QStringLiteral("blue"), colour("statusInfoSolid")}};
    const int corner = qRound(m_sizes.value(QStringLiteral("radiusSurface")).toDouble());
    m_look->update(base, m_choice.light, look::Corners{corner, corner}, m_textSize);
    const std::pair<const char *, const char *> pins[] = {
        {"body", "surfacePanel"}, {"popup", "surfacePanel"}, {"kitGroup", "surfacePanel"}, {"well", "surfaceSunken"}, {"kitWell", "surfaceSunken"},
        {"label", "textMuted"}, {"text", "textNormal"}, {"hairline", "lineDivider"}, {"hairlineStrong", "lineControlEdge"},
        {"kitTrack", "lineControlEdge"}, {"kitKnob", "surfaceKnob"}, {"kitChip", "surfaceControl"}, {"kitChipHover", "stateHover"},
        {"menuRow", "stateHover"}, {"selectedRow", "stateSelected"}, {"accentForeground", "textOnStrong"},
    };
    for (const auto &[property, token] : pins)
        m_look->setProperty(property, colour(token));
    emit changed();
}

} // namespace fugue
