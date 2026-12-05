// The help page a node of the graph, or a node type of the search, is shown by (spec 12.15, engine/node_help.h).

#include "canvas/canvas_model.h"

#include "engine/groups.h"
#include "engine/node_help.h"
#include "engine/registry.h"

QString CanvasModel::nodeHelpPage(const QString &node) const {
    if (!m_document.graph.nodes.contains(node))
        return {};
    const fugue::Node &found = m_document.graph.nodes.value(node);
    if (m_document.group(found.type)) {
        static const fugue::Registry none;
        return fugue::nodeHelpPage(fugue::groupFace(m_document, m_registry ? *m_registry : none, found.type));
    }
    if (const fugue::NodeType *type = m_registry ? m_registry->nodeTypeFor(found.type, found.version.major) : nullptr)
        return fugue::nodeHelpPage(*type);
    // A placeholder: only its id is known, and the id is the file's own text, so it is written in a code span or not at all.
    const QString id = found.type.contains(QLatin1Char('`')) || found.type.contains(QLatin1Char('\n')) ? QString() : found.type;
    return tr("This node type is not installed, so it has no help page.") + (id.isEmpty() ? QString() : QStringLiteral("\n\n`%1`").arg(id));
}

QString CanvasModel::typeHelpPage(const QString &typeId) const {
    const fugue::NodeType *type = m_registry ? m_registry->nodeType(typeId) : nullptr;
    return type ? fugue::nodeHelpPage(*type) : QString();
}
