#include "engine/prompt_styles.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <algorithm>

#include "engine/paths.h"

namespace fugue {

namespace {

constexpr qsizetype kMostStyles = 2000; // of one file
constexpr int kMostFiles = 200;         // of the user's folder
constexpr qsizetype kLongestName = 80;  // label, category, tag
constexpr qsizetype kLongestText = 4000;
constexpr qsizetype kMostTags = 32;

const QString kPlaceholder = QStringLiteral("{prompt}");

// A string, or a list of strings joined with newlines.
QString textOf(const QJsonValue &value) {
    if (value.isArray()) {
        QStringList lines;
        for (const QJsonValue &line : value.toArray())
            lines << line.toString();
        return lines.join(QLatin1Char('\n')).trimmed();
    }
    return value.toString().trimmed();
}

// Whether `text` ends a sentence, closing quotes and brackets aside.
bool endsSentence(const QString &text) {
    static const QString closing = QStringLiteral("\"')]}”’»」』）");
    static const QString stops = QStringLiteral(".!?…。！？؟۔।");
    qsizetype at = text.size() - 1;
    while (at >= 0 && closing.contains(text.at(at)))
        --at;
    return at >= 0 && stops.contains(text.at(at));
}

// `text` as a sentence something can follow.
QString sentence(QString text) {
    static const QString loose = QStringLiteral(",;:，、；：");
    while (!text.isEmpty() && (loose.contains(text.back()) || text.back().isSpace()))
        text.chop(1);
    if (!text.isEmpty() && !endsSentence(text))
        text += QLatin1Char('.');
    return text;
}

// The description with nothing to put at {prompt}: the placeholder goes with the punctuation
// that was there for it.
QString withoutPlaceholder(QString text) {
    static const QRegularExpression place(QStringLiteral(R"(\{prompt\}[ \t]*[,.;:]?[ \t]*)"));
    static const QRegularExpression trailing(QStringLiteral(R"([\s,;:]+$)"));
    text.remove(place);
    text = text.trimmed();
    text.remove(trailing);
    return text;
}

constexpr int kDeepestGroup = 16;

// The style nodes in `node` (itself, or inside it when it is a group instance), each box named by the input of
// `node` that writes it.
QList<StyleCard> cardsIn(const Document &document, const Node &node, int depth) {
    static constexpr std::pair<const char *, StyleSlot StyleCard::*> kBoxes[] = {{"style", &StyleCard::style},
                                                                               {"use", &StyleCard::use},
                                                                               {"description", &StyleCard::description},
                                                                               {"keep", &StyleCard::keep},
                                                                               {"negative", &StyleCard::negative}};
    if (isStyleNode(node.type)) {
        StyleCard card;
        for (const auto &[name, box] : kBoxes)
            card.*box = {QLatin1String(name), node.inputs.value(QLatin1String(name))};
        return {card};
    }
    const GroupDefinition *group = document.group(node.type);
    if (!group || depth >= kDeepestGroup)
        return {};
    QList<StyleCard> cards;
    for (auto inner = group->nodes.cbegin(); inner != group->nodes.cend(); ++inner)
        for (StyleCard card : cardsIn(document, inner.value(), depth + 1)) {
            for (const auto &each : kBoxes) {
                StyleSlot &slot = card.*each.second;
                const PortRef here{inner.key(), slot.port};
                const auto exposed = std::find_if(group->inputs.cbegin(), group->inputs.cend(), [&](const GroupInput &input) {
                    return !slot.port.isEmpty() && input.targets.contains(here);
                });
                if (exposed == group->inputs.cend()) {
                    slot.port.clear();
                    continue;
                }
                slot.port = exposed->name;
                const InputValue own = node.inputs.value(exposed->name);
                if (!own.isEmpty())
                    slot.held = own;
                else if (exposed->defaultValue)
                    slot.held = *exposed->defaultValue;
            }
            cards << card;
        }
    return cards;
}

} // namespace

QString StyleSlot::text() const { return held.kind() == InputValue::Kind::Literal ? held.literal().toString() : QString(); }

StyleTexts resolvedStyle(const QString &id, StyleUse use, StyleTexts boxes) {
    if (id.isEmpty() || !boxes.description.trimmed().isEmpty())
        return boxes;
    const PromptStyles styles = PromptStyles::load();
    const PromptStyle *style = styles.find(id);
    if (!style)
        return boxes;
    boxes.description = styleText(*style, use);
    if (boxes.keep.trimmed().isEmpty())
        boxes.keep = style->keep;
    if (boxes.negative.trimmed().isEmpty())
        boxes.negative = style->negative;
    return boxes;
}

QList<StyleCard> styleCards(const Document &document, const QString &node, const QString &port) {
    QList<StyleCard> cards = cardsIn(document, document.graph.nodes.value(node), 0);
    cards.removeIf([&port](const StyleCard &card) { return port.isEmpty() || (card.style.port != port && card.use.port != port); });
    return cards;
}

QList<std::pair<QString, QString>> styleWrites(const StyleCard &before, const QString &id, StyleUse use,
                                               const PromptStyles &styles, StyleChange change) {
    QList<std::pair<QString, QString>> writes;
    const PromptStyle *style = styles.find(id);
    if (!style)
        return writes;
    const auto write = [&writes](const StyleSlot &box, const QString &text) {
        if (!box.port.isEmpty() && box.held.kind() != InputValue::Kind::Link)
            writes << std::pair{box.port, text};
    };
    const StyleUse was = styleUseOf(before.use.text());
    if (change == StyleChange::UseSwitched) {
        if (const auto swapped = swappedStyleText(*style, before.description.text(), was, use))
            write(before.description, *swapped);
        return writes;
    }
    const PromptStyle *previous = styles.find(before.style.text());
    // Empty, or still what the style before put there.
    const auto untyped = [previous](const StyleSlot &box, const QString &theirs) {
        return box.text().isEmpty() || (previous && box.text() == theirs);
    };
    if (change == StyleChange::Picked || untyped(before.description, previous ? styleText(*previous, was) : QString()))
        write(before.description, styleText(*style, use));
    if (untyped(before.keep, previous ? previous->keep : QString()))
        write(before.keep, style->keep);
    if (untyped(before.negative, previous ? previous->negative : QString()))
        write(before.negative, style->negative);
    return writes;
}

QString styleRefusal(const StyleCard &card, const QString &id) {
    if (id.isEmpty() || !card.description.port.isEmpty())
        return {};
    return QCoreApplication::translate("PromptStyles",
                                       "This group does not expose the style's Description, so a style cannot be picked on it. "
                                       "Expose Description inside the group.");
}

Errors followStyles(const Document &before, Document &bound, const QList<PortRef> &changed, const QSet<QString> &given,
                    StyleChange change) {
    Errors errors;
    std::optional<PromptStyles> styles;
    QSet<QString> done;
    for (const PortRef &port : changed) {
        const QList<StyleCard> was = styleCards(before, port.node, port.port);
        const QList<StyleCard> now = styleCards(bound, port.node, port.port);
        for (qsizetype i = 0; i < was.size() && i < now.size(); ++i) {
            // A node whose style and use both changed is followed once.
            const QString key = port.node + QLatin1Char('\n') + was.at(i).style.port + QLatin1Char('\n') + was.at(i).use.port
                                + QLatin1Char('\n') + was.at(i).description.port;
            if (done.contains(key))
                continue;
            done.insert(key);
            const QString id = now.at(i).style.text();
            const StyleUse use = styleUseOf(now.at(i).use.text());
            const bool picked = id != was.at(i).style.text();
            if (!picked && use == styleUseOf(was.at(i).use.text()))
                continue;
            if (!styles)
                styles = PromptStyles::load();
            if (picked && styles->find(id))
                if (const QString why = styleRefusal(was.at(i), id); !why.isEmpty()) {
                    errors << makeError(QStringLiteral("usage"), why, QStringLiteral("Expose Description on the group."));
                    continue;
                }
            for (const auto &[input, text] : styleWrites(was.at(i), id, use, *styles, picked ? change : StyleChange::UseSwitched)) {
                Node &node = bound.graph.nodes[port.node];
                if (!given.contains(PortRef{port.node, input}.toString()))
                    node.inputs.insert(input, InputValue::literal(text));
            }
        }
    }
    return errors;
}

PromptStyles PromptStyles::parse(const QByteArray &json, const QString &what, const QString &keep) {
    PromptStyles styles;
    const auto refuse = [&](const QString &why) {
        styles.m_problems << QStringLiteral("%1 %2").arg(what, why);
        return styles;
    };
    if (json.size() > kLargestFile)
        return refuse(QStringLiteral("is larger than %1 MB and is not read.").arg(kLargestFile / (1024 * 1024)));
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject() ||
        document.object().value("prompt_styles").toInt() != 1)
        return refuse(QStringLiteral("is not a style file (version 1)."));
    const QJsonArray entries = document.object().value("styles").toArray();
    if (entries.size() > kMostStyles)
        return refuse(QStringLiteral("holds more than %1 styles and is not read.").arg(kMostStyles));
    const QString fileKeep = textOf(document.object().value("keep")).left(kLongestText);
    styles.m_keep = fileKeep.isEmpty() ? keep : fileKeep;
    static const QRegularExpression idPattern(QStringLiteral("^[a-z0-9]+(-[a-z0-9]+)*$"));
    for (const QJsonValue &value : entries) {
        const QJsonObject entry = value.toObject();
        PromptStyle style;
        style.id = textOf(entry.value("id"));
        style.hidden = entry.value("hidden").toBool();
        style.label = textOf(entry.value("label")).simplified();
        style.category = textOf(entry.value("category")).simplified();
        bool tagsFit = entry.value("tags").toArray().size() <= kMostTags;
        if (tagsFit)
            for (const QJsonValue &each : entry.value("tags").toArray()) {
                const QString tag = each.toString().simplified();
                tagsFit = tagsFit && tag.size() <= kLongestName;
                if (!tag.isEmpty())
                    style.tags << tag;
            }
        style.description = textOf(entry.value("description"));
        style.edit = textOf(entry.value("edit"));
        style.keep = textOf(entry.value("keep"));
        if (style.keep.isEmpty())
            style.keep = styles.m_keep;
        style.negative = textOf(entry.value("negative"));
        style.thumbnail = textOf(entry.value("thumbnail"));
        const qsizetype longest = std::max({style.description.size(), style.edit.size(), style.keep.size(),
                                            style.negative.size(), style.thumbnail.size()});
        QString why;
        if (style.id.size() > kLongestName || !idPattern.match(style.id).hasMatch())
            why = QStringLiteral("its id is not lower case words joined by hyphens");
        else if (styles.find(style.id))
            why = QStringLiteral("its id is used twice");
        else if (style.hidden)
            ; // an id is all that removing one takes
        else if (style.label.isEmpty())
            why = QStringLiteral("it has no label");
        else if (style.description.isEmpty())
            why = QStringLiteral("it has no description");
        else if (style.label.size() > kLongestName || style.category.size() > kLongestName || !tagsFit)
            why = QStringLiteral("its label, category or tags are too long");
        else if (longest > kLongestText)
            why = QStringLiteral("a text of it is longer than %1 characters").arg(kLongestText);
        if (why.isEmpty())
            styles.m_styles << style;
        else
            styles.m_problems << QStringLiteral("%1: %2 is left out: %3.")
                                     .arg(what, style.id.isEmpty() ? QStringLiteral("a style with no id") : style.id.left(kLongestName), why);
    }
    return styles;
}

PromptStyles PromptStyles::load(const QString &userFolder) {
    PromptStyles styles;
    const auto add = [&](const QString &path, const QString &name) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            styles.m_problems << QStringLiteral("%1 cannot be read.").arg(name);
            return;
        }
        const PromptStyles theirs = parse(file.read(kLargestFile + 1), name, styles.m_keep);
        if (path.startsWith(QLatin1Char(':')) && styles.m_keep.isEmpty())
            styles.m_keep = theirs.m_keep;
        styles.merge(theirs);
    };
    for (const QString &name : QDir(QStringLiteral(":/fugue/styles")).entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name))
        add(QStringLiteral(":/fugue/styles/") + name, name);
    const QDir user(userFolder.isEmpty() ? dataDir() + QStringLiteral("/styles") : userFolder);
    const QStringList files = user.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    for (const QString &name : files.mid(0, kMostFiles))
        add(user.filePath(name), name);
    if (files.size() > kMostFiles)
        styles.m_problems << QStringLiteral("Only the first %1 style files are read.").arg(kMostFiles);
    styles.m_styles.removeIf([](const PromptStyle &style) { return style.hidden; });
    return styles;
}

void PromptStyles::merge(const PromptStyles &other) {
    m_problems += other.m_problems;
    for (const PromptStyle &style : other.m_styles) {
        const auto same = std::find_if(m_styles.begin(), m_styles.end(),
                                       [&](const PromptStyle &each) { return each.id == style.id; });
        if (same != m_styles.end())
            *same = style;
        else
            m_styles << style;
    }
}

const PromptStyle *PromptStyles::find(const QString &id) const {
    for (const PromptStyle &style : m_styles)
        if (style.id == id)
            return &style;
    return nullptr;
}

QString composeStyled(const StyleParts &parts) {
    const QString prompt = parts.prompt.trimmed();
    const QString description = parts.description.trimmed();
    const bool placed = description.contains(kPlaceholder);
    const QString filled = !placed ? description
                           : prompt.isEmpty() ? withoutPlaceholder(description)
                                              : QString(description).replace(kPlaceholder, prompt);
    QStringList said;
    if (parts.use == StyleUse::NewPicture) {
        said << (placed ? QString() : prompt) << filled;
    } else {
        // With no instruction, the person's words are the instruction.
        const QString instruction = description.isEmpty() ? prompt : filled;
        const bool also = !placed && !description.isEmpty() && !prompt.isEmpty();
        said << instruction << parts.keep.trimmed() << (also ? QStringLiteral("Also: ") + prompt : QString());
    }
    said.removeAll(QString());
    for (qsizetype i = 0; i + 1 < said.size(); ++i)
        said[i] = sentence(said.at(i));
    return said.join(QLatin1Char(' '));
}

QString styleText(const PromptStyle &style, StyleUse use) {
    return use == StyleUse::Edit && !style.edit.isEmpty() ? style.edit : style.description;
}

std::optional<QString> swappedStyleText(const PromptStyle &style, const QString &box, StyleUse from, StyleUse to) {
    if (box != styleText(style, from))
        return std::nullopt;
    return styleText(style, to);
}

} // namespace fugue
