#include "cli/run_text.h"

#include "engine/json.h"

namespace fugue::cli {

RunText::RunText(const RunFolder &folder, Context &context, bool terminal) : m_folder(folder), m_context(context), m_terminal(terminal) {}

void RunText::read() { m_read += m_folder.live(&m_offset); }

bool RunText::event(const QJsonObject &event) {
    const QString kind = event.value("event").toString(), node = event.value("node").toString();
    // A line of its own for what stdout shows on the same screen, and after the last words.
    const auto finish = [&] {
        if (m_terminal && !m_context.json)
            endLine();
        return true;
    };
    if (kind == QLatin1String("node.running")) { // (again, after a retry)
        m_nodes.insert(node, Node{{}, {}, event.value("time").toString()});
        return finish();
    }
    if (kind == QLatin1String("run.done"))
        endLine();
    const auto found = m_nodes.find(node);
    if (found == m_nodes.end())
        return finish();
    const bool done = kind == QLatin1String("node.done"), item = kind == QLatin1String("node.item");
    const bool over = done || kind == QLatin1String("node.cached") || kind == QLatin1String("node.error") ||
                      kind == QLatin1String("node.skipped") || kind == QLatin1String("node.waiting");
    if (item)
        found->ended.insert(event.value("item").toInt(-1));
    const LiveText shown = found->text;
    // What is missing of the answer that was being shown: of the node, or of the item that ended.
    if (!shown.isEmpty() && ((done && shown.item < 0) || (item && event.value("item").toInt(-1) == shown.item))) {
        const QString answer = event.value("outputs").toObject().value("text").toString();
        if (!answer.isEmpty() && shown.text != answer) {
            const bool more = answer.startsWith(shown.text);
            QJsonObject last{{"event", "node.text"}, {"node", node}, {"text", more ? answer.mid(shown.text.size()) : answer},
                             {"run", m_folder.id()}, {"time", event.value("time")}};
            if (!more)
                last.insert("reset", true);
            if (shown.item >= 0)
                last.insert("item", shown.item);
            say(last);
        }
        m_nodes[node].text = {};
        endLine();
    }
    if (over) {
        m_nodes.remove(node);
        endLine();
    } else if (kind == QLatin1String("node.progress") && m_terminal && !m_context.json && !shown.isEmpty()) {
        return false;
    }
    return finish();
}

void RunText::show() {
    // Only of a node that runs as far as the printed events go, and of an item of it that has not ended: the rest came before an end that has
    // been printed, with the whole answer. A line from before the node's start is of an attempt that ended.
    for (const QJsonObject &text : std::exchange(m_read, {})) {
        const auto found = m_nodes.constFind(text.value("node").toString());
        if (found == m_nodes.cend() || text.value("time").toString() < found->since)
            continue;
        if (text.contains("item") && found->ended.contains(text.value("item").toInt()))
            continue;
        say(text);
    }
}

void RunText::say(const QJsonObject &given) {
    const QString node = given.value("node").toString();
    LiveText &live = m_nodes[node].text;
    const QString was = live.stage;
    const bool restarts = given.value("reset").toBool() && !live.text.isEmpty();
    live.take(given);
    if (m_context.json) {
        if (m_context.line)
            m_context.line(terminalSafe(compactJson(given)));
        return;
    }
    if (!m_context.words)
        return;
    const QString words = given.value("text").toString();
    const QString who = live.item >= 0 ? QStringLiteral("%1 #%2").arg(node).arg(live.item + 1) : node;
    if (m_speaker != who || restarts) {
        endLine();
        if (words.isEmpty() && live.stage.isEmpty())
            return;
        m_context.words(QStringLiteral("[%1]\n").arg(who));
        m_speaker = who;
    }
    if (!live.stage.isEmpty() && live.stage != was)
        m_context.words(live.stage == QLatin1String("thinking") ? QStringLiteral("(thinking…)\n") : QStringLiteral("(writing…)\n"));
    if (words.isEmpty())
        return;
    m_context.words(words);
    m_midLine = !words.endsWith(QLatin1Char('\n'));
}

void RunText::endLine() {
    if (m_midLine && m_context.words)
        m_context.words(QStringLiteral("\n"));
    m_midLine = false;
}

QByteArray terminalSafe(const QByteArray &json) {
    QByteArray out;
    out.reserve(json.size());
    const auto escape = [&out](uint code) { out += "\\u" + QByteArray::number(code, 16).rightJustified(4, '0'); };
    for (qsizetype i = 0; i < json.size(); ++i) {
        const uchar a = uchar(json[i]);
        const uchar b = i + 1 < json.size() ? uchar(json[i + 1]) : 0, c = i + 2 < json.size() ? uchar(json[i + 2]) : 0;
        if (a == 0x7f) {
            escape(a);
        } else if (a == 0xc2 && b >= 0x80 && b <= 0x9f) {
            escape(b);
            i += 1;
        } else if (a == 0xe2 && ((b == 0x80 && c >= 0xaa && c <= 0xae) || (b == 0x81 && c >= 0xa6 && c <= 0xa9))) {
            escape(0x2000u + ((b & 0x3fu) << 6) + (c & 0x3fu));
            i += 2;
        } else {
            out += char(a);
        }
    }
    return out;
}

} // namespace fugue::cli
