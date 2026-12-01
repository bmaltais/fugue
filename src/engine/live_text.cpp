#include "engine/live_text.h"

#include <QStringList>

namespace fugue {

void LiveText::take(const QJsonObject &event) {
    if (event.value(QStringLiteral("reset")).toBool())
        text.clear();
    text += event.value(QStringLiteral("text")).toString().left(kMost - text.size());
    thinking = event.value(QStringLiteral("thinking")).toBool();
    item = event.value(QStringLiteral("item")).toInt(-1);
}

QString LiveText::tail(qsizetype most) const {
    if (text.size() <= most)
        return text;
    const qsizetype from = text.size() - most;
    return text.mid(text.at(from).isLowSurrogate() ? from + 1 : from);
}

QString LiveTexts::take(const QJsonObject &event) {
    const QString kind = event.value(QStringLiteral("event")).toString();
    if (kind == QLatin1String("run.started") || kind == QLatin1String("run.done")) {
        clear();
        return {};
    }
    const QString path = event.value(QStringLiteral("node")).toString();
    if (kind == QLatin1String("node.text")) {
        m_texts[path].take(event);
        m_newest = path;
        return path;
    }
    static const QStringList over{QStringLiteral("node.running"), QStringLiteral("node.item"),    QStringLiteral("node.done"), QStringLiteral("node.cached"),
                                  QStringLiteral("node.waiting"), QStringLiteral("node.skipped"), QStringLiteral("node.error")};
    if (!over.contains(kind) || !m_texts.remove(path))
        return {};
    if (m_newest == path)
        m_newest = m_texts.isEmpty() ? QString() : m_texts.cbegin().key();
    return path;
}

LiveText LiveTexts::of(const QString &path) const {
    if (const auto own = m_texts.constFind(path); own != m_texts.cend())
        return *own;
    const QString inside = path + QLatin1Char('/');
    if (m_newest.startsWith(inside))
        return m_texts.value(m_newest);
    for (auto it = m_texts.cbegin(); it != m_texts.cend(); ++it)
        if (it.key().startsWith(inside))
            return *it;
    return {};
}

void LiveTexts::clear() {
    m_texts.clear();
    m_newest.clear();
}

} // namespace fugue
