#include "cli/run_text.h"

#include "engine/json.h"

namespace fugue::cli {

RunText::RunText(const RunFolder &folder, Context &context, bool terminal) : m_folder(folder), m_context(context), m_terminal(terminal) {}

void RunText::read() { m_read += m_folder.live(&m_offset); }

bool RunText::event(const QJsonObject &event) {
    const QString kind = event.value("event").toString(), node = event.value("node").toString();
    const bool running = kind == QLatin1String("node.running");
    if (running) // (again, after a retry)
        m_texts.remove(node);
    if (running || !m_texts.contains(node)) {
        // Another node's line is printed on a line of its own; only the run's end closes the words of a node that never ended.
        if (kind == QLatin1String("run.done"))
            endLine();
        else if (m_terminal && !m_context.json)
            endLine();
        if (running)
            m_texts.insert(node, {});
        return true;
    }
    const bool item = kind == QLatin1String("node.item");
    if (kind == QLatin1String("node.done") || (item && event.value("item").toInt(-2) == m_texts.value(node).item)) {
        const QString answer = event.value("outputs").toObject().value("text").toString();
        const LiveText shown = m_texts.value(node);
        if (!shown.isEmpty() && !answer.isEmpty() && shown.text != answer) {
            const bool more = answer.startsWith(shown.text);
            QJsonObject last{{"event", "node.text"}, {"node", node}, {"text", more ? answer.mid(shown.text.size()) : answer}, {"run", m_folder.id()},
                             {"time", event.value("time")}};
            if (!more)
                last.insert("reset", true);
            if (shown.item >= 0)
                last.insert("item", shown.item);
            say(last);
        }
        m_texts[node] = {};
    }
    const bool over = kind == QLatin1String("node.done") || kind == QLatin1String("node.cached") || kind == QLatin1String("node.error") ||
                      kind == QLatin1String("node.skipped") || kind == QLatin1String("node.waiting");
    if (over)
        m_texts.remove(node);
    if (over || item)
        endLine();
    if (kind == QLatin1String("node.progress") && m_terminal && !m_context.json && !m_texts.value(node).isEmpty())
        return false;
    if (m_terminal && !m_context.json)
        endLine();
    return true;
}

void RunText::show() {
    // Only of a node that runs as far as the printed events go: what came after its end is not its answer's.
    for (const QJsonObject &text : std::exchange(m_read, {}))
        if (m_texts.contains(text.value("node").toString()))
            say(text);
}

void RunText::say(const QJsonObject &text) {
    const QString node = text.value("node").toString();
    LiveText &live = m_texts[node];
    const bool wasThinking = live.thinking, restarts = text.value("reset").toBool() && !live.text.isEmpty();
    live.take(text);
    if (m_context.json) {
        if (m_context.line)
            m_context.line(terminalSafe(compactJson(text)));
        return;
    }
    if (!m_context.words)
        return;
    const QString words = text.value("text").toString();
    if (m_speaker != node || restarts) {
        endLine();
        if (!words.isEmpty() || live.thinking)
            m_context.words(QStringLiteral("[%1]\n").arg(node));
        m_speaker = node;
    }
    if (live.thinking && !wasThinking)
        m_context.words(QStringLiteral("(thinking…)\n"));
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
