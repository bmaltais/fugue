#include "canvas/mask_tools.h"

#include <algorithm>
#include <cmath>

#include <QStringList>

namespace fugue {

namespace {

// The one order (Photoshop's toolbar, spec 14.5): the view's tools, the layer's, the shapes and brushes. A number per chunk.
struct Tool {
    const char *id;
    const char *command;
    const char *glyph;
    int chunk;
};
constexpr Tool kTools[] = {
    {"hand", "canvas-view.tool-hand", "hand", 0},
    {"zoom", "canvas-view.tool-zoom", "zoom-in", 0},
    {"move", "canvas-view.tool-move", "move", 1},
    {"region", "canvas-view.tool-region", "square-dashed", 2},
    {"lasso", "canvas-view.tool-lasso", "lasso-select", 3},
    {"object", "canvas-view.tool-object", "square-dashed-mouse-pointer", 3},
    {"selbrush", "canvas-view.tool-selection-brush", "paintbrush", 3},
    {"brush", "canvas-view.tool-brush", "brush", 3},
    {"eraser", "canvas-view.tool-eraser", "eraser", 3},
};

double percent(double v, double least) { return std::clamp(std::round(v * 100) / 100, least, 1.0); }

} // namespace

void MaskTools::setWords(const QVariantMap &words) {
    if (words == m_words)
        return;
    m_words = words;
    emit wordsChanged();
    emit toolChanged(); // the name of the current tool
}

QVariantList MaskTools::strip() const {
    QVariantList list;
    int chunk = -1;
    for (const Tool &tool : kTools) {
        const QVariant words = m_words.value(QLatin1String(tool.id));
        if (!words.isValid())
            continue;
        QVariantMap entry = words.toMap();
        entry["tool"] = QLatin1String(tool.id);
        entry["command"] = QLatin1String(tool.command);
        entry["glyph"] = QLatin1String(tool.glyph);
        entry["gap"] = chunk >= 0 && tool.chunk != chunk;
        chunk = tool.chunk;
        list << entry;
    }
    return list;
}

void MaskTools::setTool(const QString &tool) {
    // Before the words are set (QML sets properties in no fixed order) any tool is taken.
    if (tool == m_tool || (!m_words.isEmpty() && !m_words.contains(tool)))
        return;
    m_tool = tool;
    emit toolChanged();
}

bool MaskTools::brushing() const { return m_tool == QLatin1String("brush") || m_tool == QLatin1String("eraser") || m_tool == QLatin1String("selbrush"); }

bool MaskTools::shaping() const { return m_tool == QLatin1String("lasso") || m_tool == QLatin1String("region"); }

bool MaskTools::joining() const { return m_tool == QLatin1String("lasso") || m_tool == QLatin1String("object"); }

void MaskTools::setSelectMode(const QString &mode) {
    static const QStringList modes{QStringLiteral("replace"), QStringLiteral("add"), QStringLiteral("subtract"), QStringLiteral("intersect")};
    if (mode == m_selectMode || !modes.contains(mode))
        return;
    m_selectMode = mode;
    emit selectModeChanged();
}

QString MaskTools::modeFor(int modifiers) const {
    const bool shift = modifiers & Qt::ShiftModifier, alt = modifiers & Qt::AltModifier;
    return shift && alt ? QStringLiteral("intersect") : alt ? QStringLiteral("subtract") : shift ? QStringLiteral("add") : m_selectMode;
}

void MaskTools::setImageSize(const QSize &size) {
    if (size == m_imageSize)
        return;
    m_imageSize = size;
    emit imageSizeChanged();
}

double MaskTools::maxBrush() const { return std::max(64, std::min(2048, std::max(m_imageSize.width(), m_imageSize.height()))); }

void MaskTools::setBrushSize(double size) {
    size = std::clamp(std::round(size), 1.0, maxBrush());
    if (size == m_size)
        return;
    m_size = size;
    emit brushChanged();
}

void MaskTools::setBrushHardness(double hardness) {
    hardness = percent(hardness, 0);
    if (hardness == m_hardness)
        return;
    m_hardness = hardness;
    emit brushChanged();
}

void MaskTools::setBrushOpacity(double opacity) {
    opacity = percent(opacity, 0.01);
    if (opacity == m_opacity)
        return;
    m_opacity = opacity;
    emit brushChanged();
}

void MaskTools::setZoomOut(bool out) {
    if (out == m_zoomOut)
        return;
    m_zoomOut = out;
    emit zoomOutChanged();
}

QString MaskTools::toolOf(const QString &command) const {
    for (const Tool &tool : kTools)
        if (command == QLatin1String(tool.command))
            return m_words.contains(QLatin1String(tool.id)) ? QString::fromLatin1(tool.id) : QString();
    return {};
}

bool MaskTools::run(const QString &command) {
    if (const QString tool = toolOf(command); !tool.isEmpty()) {
        setTool(tool);
    } else if (command == QLatin1String("canvas-view.brush-swap")) {
        // With another tool in hand X does nothing, as Photoshop's X never picks a tool.
        if (m_tool == QLatin1String("brush"))
            setTool(QStringLiteral("eraser"));
        else if (m_tool == QLatin1String("eraser"))
            setTool(QStringLiteral("brush"));
    } else if (command == QLatin1String("canvas-view.brush-smaller")) {
        setBrushSize(std::min(m_size - 1, m_size / 1.25));
    } else if (command == QLatin1String("canvas-view.brush-larger")) {
        setBrushSize(std::max(m_size + 1, m_size * 1.25));
    } else if (command == QLatin1String("canvas-view.brush-softer")) {
        setBrushHardness(m_hardness - 0.1);
    } else if (command == QLatin1String("canvas-view.brush-harder")) {
        setBrushHardness(m_hardness + 0.1);
    } else {
        return false;
    }
    return true;
}

} // namespace fugue
