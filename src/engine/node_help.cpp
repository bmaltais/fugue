#include "engine/node_help.h"

#include "engine/note_text.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonValue>
#include <QRegularExpression>

#include <algorithm>

namespace fugue {
namespace {

constexpr qsizetype maxDeclaredText = 600; // a purpose or a description
constexpr qsizetype maxShownChoices = 40;
constexpr double anyInteger = 9007199254740991.0; // 2^53 - 1: a seed's "no limit", not said

struct NodeHelp {
    Q_DECLARE_TR_FUNCTIONS(NodeHelp)
};

// A manifest's string as one line of plain words in Markdown: no break, no hidden character, and every character that could start
// markup (a link, a picture, code, emphasis, HTML, an entity, a table, a heading or a list) escaped. The GitHub dialect also links a
// bare address (a scheme, `www.`, an e-mail), so its mark is escaped too: nothing of a manifest is ever a link.
QString words(const QString &text, qsizetype limit = maxDeclaredText) {
    QString line = cleanNoteText(text).simplified();
    if (line.size() > limit)
        line = cutAtGrapheme(line, limit) + QStringLiteral("…");
    static const QRegularExpression markup(QStringLiteral("([\\\\`*_\\[\\]<>&|~])"));
    line.replace(markup, QStringLiteral("\\\\1"));
    line.replace(QLatin1Char(':'), QLatin1String("\\:"));
    line.replace(QLatin1Char('@'), QLatin1String("\\@"));
    static const QRegularExpression www(QStringLiteral("(www)\\."), QRegularExpression::CaseInsensitiveOption);
    line.replace(www, QStringLiteral("\\1\\."));
    static const QRegularExpression blockStart(QStringLiteral("^(?:([#+=-])|(\\d{1,9})([.)]))"));
    const QRegularExpressionMatch match = blockStart.match(line);
    if (match.hasMatch())
        line.insert(match.hasCaptured(1) ? 0 : match.capturedLength(2), QLatin1Char('\\'));
    return line;
}

QString number(double value) { return QString::number(value, 'g', 16); }

QString valueText(const QJsonValue &value) {
    if (value.isBool())
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    if (value.isDouble())
        return number(value.toDouble());
    return value.toString();
}

QString typeText(const PortSpec &spec) {
    const QString name = spec.type.toString();
    return spec.list ? NodeHelp::tr("list of %1").arg(nodeHelpCode(name)) : nodeHelpCode(name);
}

// "- **Label** `name`: type, facts. Description"
QString portLine(const QString &name, const QString &label, const QStringList &facts, const QString &description) {
    QString line = QStringLiteral("- ");
    if (!label.isEmpty())
        line += QStringLiteral("**%1** ").arg(words(label, 80));
    line += nodeHelpCode(name) + QStringLiteral(": ") + facts.join(QStringLiteral(", "));
    if (!description.isEmpty())
        line += QStringLiteral(". ") + words(description);
    return line + QLatin1Char('\n');
}

QString inputLine(const InputSpec &input, const QString &name) {
    QStringList facts{typeText(input.type)};
    if (!input.defaultValue.isUndefined()) {
        const QString value = valueText(input.defaultValue);
        facts << (value.isEmpty() ? NodeHelp::tr("default empty") : NodeHelp::tr("default %1").arg(nodeHelpCode(value)));
    } else {
        facts << (input.optional ? NodeHelp::tr("optional") : NodeHelp::tr("required"));
    }
    if (input.min && input.max && *input.max < anyInteger)
        facts << NodeHelp::tr("%1 to %2").arg(number(*input.min), number(*input.max));
    else if (input.min)
        facts << NodeHelp::tr("at least %1").arg(number(*input.min));
    else if (input.max && *input.max < anyInteger)
        facts << NodeHelp::tr("at most %1").arg(number(*input.max));
    if (input.choices && !input.choices->isEmpty()) {
        QStringList shown;
        for (const QString &choice : input.choices->mid(0, maxShownChoices))
            shown << nodeHelpCode(choice);
        if (input.choices->size() > maxShownChoices)
            shown << NodeHelp::tr("and %1 more").arg(input.choices->size() - maxShownChoices);
        facts << NodeHelp::tr("one of %1").arg(shown.join(QStringLiteral(" ")));
    }
    return portLine(name, input.label, facts, input.description);
}

} // namespace

QString nodeHelpCode(const QString &text) {
    const QString line = cleanNoteText(text).simplified();
    if (line.isEmpty() || line.contains(QLatin1Char('`')) || line.size() > 80)
        return words(line, 80);
    return QLatin1Char('`') + line + QLatin1Char('`');
}

QString nodeHelpGuide(const NodeType &type) {
    if (type.dir.isEmpty())
        return {};
    const QFileInfo info(type.dir + QStringLiteral("/help.md"));
    if (info.isSymLink() || !info.isFile())
        return {};
    QFile file(info.filePath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray bytes = file.read(kMaxNodeHelpBytes + 1);
    qsizetype end = std::min<qsizetype>(bytes.size(), kMaxNodeHelpBytes);
    while (end > 0 && end < bytes.size() && (static_cast<unsigned char>(bytes.at(end)) & 0xC0) == 0x80)
        --end; // never inside a UTF-8 character
    QString text = cleanNoteText(QString::fromUtf8(bytes.left(end))).trimmed();
    if (bytes.size() > kMaxNodeHelpBytes)
        text += QStringLiteral("\n\n…");
    return text;
}

QString nodeHelpPage(const NodeType &type) {
    QString page = QStringLiteral("# %1\n\n").arg(words(type.name, 120));
    if (!type.description.isEmpty())
        page += words(type.description, 2000) + QStringLiteral("\n\n");
    const qsizetype slash = type.id.indexOf(QLatin1Char('/'));
    QStringList about{nodeHelpCode(type.id)};
    if (type.version.major || type.version.minor || type.version.patch) { // a group's face has none
        about << NodeHelp::tr("version %1").arg(type.version.toString());
        QString pack = type.id.left(slash);
        if (!type.packVersion.isEmpty())
            pack += QLatin1Char(' ') + type.packVersion;
        about << NodeHelp::tr("pack %1").arg(nodeHelpCode(pack));
    }
    page += about.join(QStringLiteral(" · ")) + QStringLiteral("\n\n");

    page += QStringLiteral("## %1\n\n").arg(NodeHelp::tr("Inputs"));
    QString inputs;
    const auto addRepeats = [&](qsizetype position) {
        for (const RepeatSpec &repeat : type.repeats) {
            if (repeat.position != position)
                continue;
            for (const InputSpec &item : repeat.items)
                inputs += inputLine(item, NodeType::rowInputName(item.name, 1));
            inputs += QStringLiteral("- ") + NodeHelp::tr("The rows repeat: filling one adds the next, up to %1.").arg(repeat.max) + QLatin1Char('\n');
        }
    };
    for (qsizetype at = 0; at < type.inputs.size(); ++at) {
        addRepeats(at);
        if (!type.inputs.at(at).internal)
            inputs += inputLine(type.inputs.at(at), type.inputs.at(at).name);
    }
    addRepeats(type.inputs.size());
    page += inputs.isEmpty() ? NodeHelp::tr("None.") + QLatin1Char('\n') : inputs;

    page += QStringLiteral("\n## %1\n\n").arg(NodeHelp::tr("Outputs"));
    for (const OutputSpec &output : type.outputs) {
        QStringList facts{typeText(output.type)};
        if (output.optional)
            facts << NodeHelp::tr("may be empty");
        page += portLine(output.name, output.label, facts, output.description);
    }
    if (type.outputs.isEmpty())
        page += NodeHelp::tr("None.") + QLatin1Char('\n');

    if (const QString guide = nodeHelpGuide(type); !guide.isEmpty())
        page += QStringLiteral("\n## %1\n\n").arg(NodeHelp::tr("Guide")) + guide + QLatin1Char('\n');
    return page;
}

} // namespace fugue
