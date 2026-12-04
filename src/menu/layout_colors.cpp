#include "menu/layout_colors.h"

#include <QJsonArray>
#include <QJsonObject>

#include "canvas/canvas_model.h"
#include "engine/layout_color.h"
#include "menu/menu_commands.h"

namespace fugue {

bool LayoutColors::apply(const QString &hex, const QVariantMap &target) {
    const QString color = normalizeHex(hex);
    if (color.isEmpty())
        return false;
    applyLayoutColor(m_canvas, color, target);
    return true;
}

QString LayoutColors::current(const QVariantMap &target) const {
    const Document document = m_canvas.scopeDocument();
    const QString panel = target.value("panel").toString(), frame = target.value("frame").toString();
    QString color;
    if (!panel.isEmpty()) {
        const int section = target.value("value", -1).toInt();
        for (const QVariant &entry : m_canvas.panels()) {
            const QVariantMap found = entry.toMap();
            if (found.value("id").toString() == panel)
                color = (section < 0 ? found : found.value("sections").toList().value(section).toMap()).value("color").toString();
        }
    } else if (!frame.isEmpty()) {
        for (const QJsonValue &entry : document.layout.value("frames").toArray())
            if (entry.toObject().value("id").toString() == frame)
                color = entry.toObject().value("color").toString();
    } else if (const QStringList selected = m_canvas.selectedIds(); !selected.isEmpty()) {
        color = document.layout.value("nodes").toObject().value(selected.first()).toObject().value("color").toString();
    }
    return isHexColor(color) ? color.toLower() : QString();
}

} // namespace fugue
