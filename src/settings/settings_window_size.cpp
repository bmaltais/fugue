#include "settings/settings_window_size.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <algorithm>

#include "engine/json.h"
#include "engine/paths.h"

namespace fugue {

SettingsWindowSize::SettingsWindowSize(QObject *parent) : SettingsWindowSize(stateDir() + QStringLiteral("/settings-window.json"), parent) {}

SettingsWindowSize::SettingsWindowSize(QString path, QObject *parent) : QObject(parent), m_path(std::move(path)) {
    const Result<QJsonObject> read = readJsonObject(m_path);
    if (!read)
        return;
    const int width = read->value("width").toInt(), height = read->value("height").toInt();
    if (width <= 0 || height <= 0) // one half is no size
        return;
    m_width = std::clamp(width, kMin, kMax);
    m_height = std::clamp(height, kMin, kMax);
}

void SettingsWindowSize::remember(int width, int height) {
    width = std::clamp(width, kMin, kMax);
    height = std::clamp(height, kMin, kMax);
    if (width == m_width && height == m_height)
        return;
    m_width = width;
    m_height = height;
    QDir().mkpath(QFileInfo(m_path).path());
    writeJsonFile(m_path, QJsonObject{{"width", m_width}, {"height", m_height}});
}

} // namespace fugue
