// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStyleHints>

namespace {

// Without Omarchy the palette follows the system's color scheme: a dark surface with Omarchy's fallback yellow, or
// (light, and also when the system says nothing) Omarchy's Catppuccin Latte with its blue as the accent, since a
// yellow accent does not read on a light surface (2026-12-02, AppImage catalog review of test13).
const QHash<QString, QColor> &fallbackColors(bool light = false) {
    static const QHash<QString, QColor> dark{
        {"accent", QColor("#FFD60A")},  {"background", QColor("#0e0e10")}, {"foreground", QColor("#e6e6e9")},
        {"selection", QColor("#3a3a40")}, {"muted", QColor("#5c5c66")},    {"red", QColor("#f7768e")},
        {"green", QColor("#9ece6a")},   {"yellow", QColor("#e0af68")},     {"orange", QColor("#ff9e64")},
        {"blue", QColor("#7aa2f7")},    {"magenta", QColor("#bb9af7")},    {"cyan", QColor("#7dcfff")},
    };
    static const QHash<QString, QColor> bright{
        {"accent", QColor("#1e66f5")},  {"background", QColor("#eff1f5")}, {"foreground", QColor("#4c4f69")},
        {"selection", QColor("#ccd0da")}, {"muted", QColor("#acb0be")},   {"red", QColor("#d20f39")},
        {"green", QColor("#40a02b")},   {"yellow", QColor("#df8e1d")},     {"orange", QColor("#d84e2b")},
        {"blue", QColor("#1e66f5")},    {"magenta", QColor("#ea76cb")},    {"cyan", QColor("#179299")},
    };
    return light ? bright : dark;
}


// Older and hand-made themes name some colors differently. Each key takes the
// first of its other names the theme has, in the order omarchy-theme-color
// (Omarchy's full resolver) tries them.
const QList<QStringList> &aliases() {
    static const QList<QStringList> aliases{
        {"background", "bg", "color0"}, {"foreground", "fg", "color7"}, {"red", "color1"},
        {"green", "color2"}, {"yellow", "color3"}, {"blue", "color4"}, {"magenta", "color5", "purple"},
        {"cyan", "color6"}, {"muted", "color8", "dark_foreground"},
        {"selection", "selection_background", "color8", "background"}, {"orange", "yellow"},
    };
    return aliases;
}

} // namespace

Theme::Theme(const QString &directory, QObject *parent, const QString &hyprctl, const QString &hyprlandEvents)
    : QObject(parent),
      m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory),
      // The user's own shell.toml; tests keep theirs in the directory they pass.
      m_shellFile(directory.isEmpty() ? QDir::homePath() + "/.config/omarchy/shell.toml" : directory + "/shell.toml"),
      m_look(new CanvasLook(this)) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    // The first change of a burst arms the timer and later ones leave it running: the watched parents (the temporary
    // folder, ~/.config) change all the time, and a timer restarted by each of those never fired (2026-11-27: with a
    // file made in /tmp every 20 ms the test never saw shell.toml). A change after the reload starts a new round.
    const auto armed = [this] {
        if (!m_debounce.isActive())
            m_debounce.start();
    };
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, armed);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, armed);
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);
    // The fallback palette follows the system's scheme live; an Omarchy theme ignores it (reload decides).
    if (qGuiApp) {
        m_scheme = QGuiApplication::styleHints()->colorScheme();
        connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this, &Theme::setSystemScheme);
    }
    // The real session's portal only for the real theme: a test passes a directory and decides what the portal says.
    if (directory.isEmpty())
        followPortal(QDBusConnection::sessionBus());

    // Corners follow Hyprland's effective rounding, which themes and personal
    // overrides can both set, so ask hyprctl rather than reading its config.
    // Without Hyprland the corners stay sharp, like Omarchy's default.
    const bool hyprland = directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl : hyprland ? QStandardPaths::findExecutable("hyprctl") : QString();
    // The query runs beside the event loop, so the wait only gives up on a hyprctl that hangs;
    // half a second dropped answers on a busy machine and left the corners as they were.
    m_roundingTimeout.setSingleShot(true);
    m_roundingTimeout.setInterval(5000);
    connect(&m_roundingTimeout, &QTimer::timeout, &m_roundingProcess, &QProcess::kill);
    connect(&m_roundingProcess, &QProcess::errorOccurred, this, [this] { m_roundingTimeout.stop(); });
    connect(&m_roundingProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_roundingTimeout.stop();
        const auto value = QJsonDocument::fromJson(m_roundingProcess.readAllStandardOutput()).object().value("int");
        if (code == 0 && status == QProcess::NormalExit && value.isDouble() && value.toInt(-1) >= 0
            && value.toInt() != m_radius) {
            m_radius = value.toInt();
            refreshLook();
            emit changed();
        }
        if (m_roundingAgain) {
            m_roundingAgain = false;
            refreshRounding();
        }
    });

    // Hyprland announces a reload on its event socket once the new values are
    // in effect (a theme switch, the user's own config), so ask again then
    // rather than polling.
    const QString events = !hyprlandEvents.isEmpty() ? hyprlandEvents
                         : hyprland ? qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/"
                                          + qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket2.sock"
                                    : QString();
    connect(&m_events, &QLocalSocket::readyRead, this, [this] {
        while (m_events.canReadLine())
            if (m_events.readLine().startsWith("configreloaded>>"))
                refreshRounding();
    });
    // Asked again on every connection, since a reload may have come between.
    connect(&m_events, &QLocalSocket::connected, this, [this] {
        m_reconnect.setInterval(1000);
        refreshRounding();
    });
    // A socket that can't be reached or drops is tried again, less often each time.
    m_reconnect.setSingleShot(true);
    m_reconnect.setInterval(1000);
    connect(&m_events, &QLocalSocket::disconnected, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_events, &QLocalSocket::errorOccurred, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_reconnect, &QTimer::timeout, this, [this, events] {
        m_reconnect.setInterval(std::min(m_reconnect.interval() * 2, 60000));
        m_events.abort();
        m_events.connectToServer(events, QIODevice::ReadOnly);
    });
    // Hyprland starting again makes its socket anew in the same folder: connect then, not at
    // the next retry, which may be a minute away.
    connect(&m_eventsFolder, &QFileSystemWatcher::directoryChanged, this, [this, events] {
        if (m_events.state() != QLocalSocket::UnconnectedState || !QFileInfo::exists(events))
            return;
        m_reconnect.stop();
        m_events.abort();
        m_events.connectToServer(events, QIODevice::ReadOnly);
    });
    if (!events.isEmpty()) {
        if (QFileInfo(events).dir().exists())
            m_eventsFolder.addPath(QFileInfo(events).absolutePath());
        m_events.connectToServer(events, QIODevice::ReadOnly);
    }
    refreshRounding();
    reload();
}

Theme::~Theme() {
    // Nothing reconnects or asks again while the members go.
    m_eventsFolder.disconnect();
    m_events.disconnect();
    m_roundingProcess.disconnect();
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingProcess.kill();
        m_roundingProcess.waitForFinished(1000);
    }
}

void Theme::refreshRounding() {
    if (m_hyprctl.isEmpty())
        return;
    // A query still running may have read the value from before the reload.
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingAgain = true;
        return;
    }
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

// Every `key = "#rrggbb"` in a colors.toml, quoted or bare, with or without a
// trailing comment, and whether the theme is light: its `mode`, a light.mode
// file beside it, or failing both a light background, as Omarchy decides it.
Theme::Palette Theme::readThemeColors(const QString &path) {
    Palette palette;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return palette;
    static const QRegularExpression entry(R"re(^\s*([a-z0-9_]+)\s*=\s*(["']?)(#[0-9a-fA-F]{6}|light|dark)\2\s*(#.*)?$)re");
    QHash<QString, QString> modes;
    while (!file.atEnd()) {
        const auto match = entry.match(QString::fromUtf8(file.readLine()).trimmed());
        if (!match.hasMatch())
            continue;
        const QString key = match.captured(1), value = match.captured(3);
        if (value.startsWith('#'))
            palette.colors.insert(key, QColor(value));
        else
            modes.insert(key, value);
    }
    for (const QStringList &names : aliases())
        for (const QString &name : names.mid(1))
            if (!palette.colors.contains(names.first()) && palette.colors.contains(name))
                palette.colors.insert(names.first(), palette.colors.value(name));

    QString mode = modes.value("mode", modes.value("theme_type"));
    if (mode.isEmpty() && QFileInfo::exists(QFileInfo(path).absolutePath() + "/light.mode"))
        mode = "light";
    if (mode.isEmpty() && palette.colors.contains("background")) {
        const QColor background = palette.colors.value("background");
        mode = background.red() + background.green() + background.blue() > 382 ? "light" : "dark";
    }
    palette.light = mode == "light";
    return palette;
}

void Theme::setSystemScheme(Qt::ColorScheme scheme) {
    if (scheme == m_scheme)
        return;
    m_scheme = scheme;
    reload();
    emit systemSchemeChanged();
}

void Theme::setPortalScheme(Qt::ColorScheme scheme) {
    if (scheme == m_portalScheme)
        return;
    m_portalScheme = scheme;
    reload();
    emit systemSchemeChanged();
}

void Theme::followPortal(const QDBusConnection &bus) {
    delete m_portal;
    m_portal = new fugue::PortalColorScheme(bus, this);
    connect(m_portal, &fugue::PortalColorScheme::schemeChanged, this, &Theme::setPortalScheme);
}

Theme::Palette Theme::fallbackPalette(bool light) { return {fallbackColors(light), light}; }

int Theme::readTextSize(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return 0;
    static const QRegularExpression section(R"(^\s*\[([^\]]*)\])");
    static const QRegularExpression size(R"(^\s*base-size\s*=\s*([0-9]+)(?:\.[0-9]+)?\s*(?:#.*)?$)");
    bool inFont = false;
    for (const QByteArray &raw : file.readAll().split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (const auto match = section.match(line); match.hasMatch())
            inFont = match.captured(1).trimmed() == "font";
        else if (const auto match = size.match(line); inFont && match.hasMatch()) {
            const int value = match.captured(1).toInt();
            return value >= 6 && value <= 72 ? value : 0;
        }
    }
    return 0;
}

QColor Theme::color(const QString &key) const {
    if (const auto it = m_colors.constFind(key); it != m_colors.constEnd())
        return *it;
    const auto &fallback = fallbackColors(m_fallbackLight);
    return fallback.value(key, fallback.value("foreground"));
}

QVariantMap Theme::colors() const {
    QVariantMap colors;
    const auto &fallback = fallbackColors(m_fallbackLight);
    for (auto it = fallback.begin(); it != fallback.end(); ++it)
        colors.insert(it.key(), it.value());
    for (auto it = m_colors.begin(); it != m_colors.end(); ++it)
        colors.insert(it.key(), it.value());
    return colors;
}

// Black or white, whichever reads on the accent (WCAG relative luminance).
QColor Theme::accentForeground() const {
    return fugue::look::luminance(accent()) > .179 ? QColor("black") : QColor("white");
}

void Theme::reload() {
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);

    // A theme switch replaces symlinks and files, so watch the parents too and
    // re-arm after every change. Watching the nearest existing ancestor means
    // installing Omarchy later works without restarting the app.
    QString ancestor = m_directory;
    while (!QFileInfo::exists(ancestor) && ancestor != "/")
        ancestor = QFileInfo(ancestor).absolutePath();
    QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), m_directory,
                           m_directory + "/theme", m_directory + "/theme/colors.toml",
                           m_directory + "/theme/shell.toml", m_shellFile};
    // The user's config directory, so a shell.toml created later is seen.
    QString configDirectory = QFileInfo(m_shellFile).absolutePath();
    while (!QFileInfo::exists(configDirectory) && configDirectory != "/")
        configDirectory = QFileInfo(configDirectory).absolutePath();
    candidates << configDirectory;
    candidates.removeDuplicates();
    for (const auto &path : candidates)
        if (QFileInfo::exists(path))
            m_watcher.addPath(path);

    // The user's shell.toml sits over the theme's own, as Omarchy layers them.
    int textSize = readTextSize(m_shellFile);
    if (!textSize)
        textSize = readTextSize(m_directory + "/theme/shell.toml");
    if (!textSize)
        textSize = 12;
    const bool sizeChanged = textSize != m_textSize;
    m_textSize = textSize;

    const Palette palette = readThemeColors(m_directory + "/theme/colors.toml");
    // With no Omarchy theme the system's scheme picks the fallback; a theme, however partial, keeps the dark fallback
    // under its own colors and says itself whether it is light.
    // Dark only when the system says dark: Qt's own answer first, the portal's when Qt has none. No answer at all (no
    // desktop, no portal, "no preference") reads as light, as the catalog's test system expects.
    const Qt::ColorScheme scheme = m_scheme != Qt::ColorScheme::Unknown ? m_scheme : m_portalScheme;
    const bool fallbackLight = palette.colors.isEmpty() && scheme != Qt::ColorScheme::Dark;
    const bool light = palette.colors.isEmpty() ? fallbackLight : palette.light;
    const bool first = m_look->tokens().canvas == QColor();
    if (palette.colors != m_colors || light != m_light || fallbackLight != m_fallbackLight || sizeChanged || first) {
        m_colors = palette.colors;
        m_light = light;
        m_fallbackLight = fallbackLight;
        refreshLook();
        emit changed();
    }
}

void Theme::refreshLook() {
    QHash<QString, QColor> colors;
    const QVariantMap all = this->colors();
    for (auto it = all.cbegin(); it != all.cend(); ++it)
        colors.insert(it.key(), it.value().value<QColor>());
    m_look->update(colors, m_light, fugue::look::corners(m_cornerSlider, m_cornerFollow, m_radius), m_textSize);
    pushSliders();
}

void Theme::setFrost(double frost) { m_look->setFrost(frost); }

void Theme::setNodeStyle(const QString &style) { m_look->setNodeStyle(style); }

void Theme::setLookSliders(const fugue::look::Sliders &sliders) {
    m_sliders = sliders;
    pushSliders();
}

void Theme::pushSliders() {
    fugue::look::Sliders sliders = m_sliders;
    sliders.corners = m_cornerSlider;
    sliders.cornerScale = fugue::look::omarchyCornerScale(m_cornerFollow, m_radius);
    m_look->setSliders(sliders);
}

void Theme::setLookFile(const QString &path) { m_look->setLookFile(path); }

void Theme::setLookPreset(const QVariantMap &params) { m_look->setPreset(params); }

void Theme::setCorners(double slider, bool followOmarchy) {
    if (slider == m_cornerSlider && followOmarchy == m_cornerFollow)
        return;
    m_cornerSlider = slider;
    m_cornerFollow = followOmarchy;
    refreshLook();
}

QColor Theme::mix(const QColor &a, const QColor &b, double toB) {
    return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * toB, a.greenF() + (b.greenF() - a.greenF()) * toB,
                            a.blueF() + (b.blueF() - a.blueF()) * toB);
}

// A surface a step toward the text color, so it lifts off the background on
// dark and light themes alike.
QColor Theme::panel() const { return mix(background(), foreground(), .07); }

QColor Theme::border() const { return mix(background(), foreground(), .25); }

// Secondary text: the theme's own muted gray is often too faint to read, so
// take a fixed share of the text color instead.
QColor Theme::muted() const { return mix(background(), foreground(), .65); }

QColor Theme::portColor(const QString &type) const { return m_look->portColor(type); }

QVariantMap Theme::portColors() const {
    QVariantMap colors;
    for (const QString &type : QStringList{"text", "number", "boolean", "image", "video", "audio", "declared"})
        colors.insert(type, portColor(type));
    return colors;
}
