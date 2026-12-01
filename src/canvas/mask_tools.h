#pragma once

// The mask tools (#511): which tool is current and the brush's settings, for every surface that paints a mask: the Canvas
// view and the mask and paint windows (MaskEditor). One tool order, one set of key commands (the registry's `canvas-view.*`),
// one set of steps and limits; MaskToolStrip.qml and MaskOptionsBar.qml draw it, BrushPen.qml is its pointer. It knows nothing
// of what is painted: the surface gives it the tools it has (`words`) and the picture's size, and does undo, invert, the
// overlay and the rest itself.

#include <QObject>
#include <QSize>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

namespace fugue {

class MaskTools : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // The tools this surface has, each with its words: {"brush": {name, tip}}. A surface without layers has no "move", one
    // without a selection no "selbrush", and only the Canvas view has "object" (Object select, #238). The ids: hand, zoom, move,
    // region, lasso, object, selbrush, brush, eraser.
    Q_PROPERTY(QVariantMap words READ words WRITE setWords NOTIFY wordsChanged FINAL)
    // The strip, in the one order: [{tool, command, glyph, name, tip, gap}] of the tools in `words`; `gap` starts a new chunk.
    Q_PROPERTY(QVariantList strip READ strip NOTIFY wordsChanged FINAL)
    Q_PROPERTY(QString tool READ tool WRITE setTool NOTIFY toolChanged FINAL)
    Q_PROPERTY(QString toolName READ toolName NOTIFY toolChanged FINAL)
    // The tool paints with the brush (its ring and settings), or drags a shape.
    Q_PROPERTY(bool brushing READ brushing NOTIFY toolChanged FINAL)
    Q_PROPERTY(bool shaping READ shaping NOTIFY toolChanged FINAL)
    // How a result joins the selection when the tool says nothing else (#238): "replace" (New), "add", "subtract" or "intersect". One
    // state for the task bar's row of a select action, Object select and the lasso: the options bar's row of modes and the bar's row
    // are two views of it. The rectangle and the Selection brush have none (the frame's Shift and Alt are its own; the brush's Alt subtracts).
    Q_PROPERTY(QString selectMode READ selectMode WRITE setSelectMode NOTIFY selectModeChanged FINAL)
    // The tool joins its result to the selection by the mode (the lasso, Object select): the options bar shows the row.
    Q_PROPERTY(bool joining READ joining NOTIFY toolChanged FINAL)
    // The picture's size: a brush is at most its longer side (64 to 2048 px).
    Q_PROPERTY(QSize imageSize READ imageSize WRITE setImageSize NOTIFY imageSizeChanged FINAL)
    Q_PROPERTY(double maxBrush READ maxBrush NOTIFY imageSizeChanged FINAL)
    // The brush: diameter in picture pixels, hardness and opacity 0 to 1. A value out of range is brought into it.
    Q_PROPERTY(double brushSize READ brushSize WRITE setBrushSize NOTIFY brushChanged FINAL)
    Q_PROPERTY(double brushHardness READ brushHardness WRITE setBrushHardness NOTIFY brushChanged FINAL)
    Q_PROPERTY(double brushOpacity READ brushOpacity WRITE setBrushOpacity NOTIFY brushChanged FINAL)
    // The zoom tool's click zooms out (Alt does the other one).
    Q_PROPERTY(bool zoomOut READ zoomOut WRITE setZoomOut NOTIFY zoomOutChanged FINAL)

public:
    explicit MaskTools(QObject *parent = nullptr) : QObject(parent) {}

    QVariantMap words() const { return m_words; }
    void setWords(const QVariantMap &words);
    QVariantList strip() const;
    QString tool() const { return m_tool; }
    void setTool(const QString &tool); // a tool the surface does not have is ignored
    QString toolName() const { return m_words.value(m_tool).toMap().value(QStringLiteral("name")).toString(); }
    bool brushing() const;
    bool shaping() const;
    QString selectMode() const { return m_selectMode; }
    void setSelectMode(const QString &mode); // a word that is not one of the four is ignored
    bool joining() const;
    QSize imageSize() const { return m_imageSize; }
    void setImageSize(const QSize &size);
    double maxBrush() const;
    double brushSize() const { return m_size; }
    void setBrushSize(double size);
    double brushHardness() const { return m_hardness; }
    void setBrushHardness(double hardness);
    double brushOpacity() const { return m_opacity; }
    void setBrushOpacity(double opacity);
    bool zoomOut() const { return m_zoomOut; }
    void setZoomOut(bool out);

    // The tool a command picks ("canvas-view.tool-brush": "brush"); empty when it picks none that this surface has.
    Q_INVOKABLE QString toolOf(const QString &command) const;
    // The mode of one click or drag of a tool that joins its result: Shift adds, Alt subtracts, Shift and Alt together intersect (Krita's,
    // #238), else the row's `selectMode`. `modifiers` are Qt's keyboard modifiers.
    Q_INVOKABLE QString modeFor(int modifiers) const;
    // Does a command of the tools or the brush (pick a tool, swap, smaller, larger, softer, harder). False when it is not one.
    Q_INVOKABLE bool run(const QString &command);

signals:
    void wordsChanged();
    void toolChanged();
    void imageSizeChanged();
    void brushChanged();
    void zoomOutChanged();
    void selectModeChanged();

private:
    QVariantMap m_words;
    QString m_tool = QStringLiteral("brush");
    QString m_selectMode = QStringLiteral("replace");
    QSize m_imageSize;
    double m_size = 64;
    double m_hardness = 0.8;
    double m_opacity = 1;
    bool m_zoomOut = false;
};

} // namespace fugue
