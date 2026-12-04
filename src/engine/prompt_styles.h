#pragma once

// Prompt styles (spec 14.2): the look a Style node gives a prompt, kept as data. Picking a style
// copies its text into the node's boxes, and the node composes from the boxes, so a workflow
// does not need the library that made it.
//
// Style files are JSON, {"prompt_styles": 1, "keep": "...", "styles": [{...}]}; see
// src/styles/*.json. Fugue's own are compiled in (`:/fugue/styles/*.json`); the person's, in
// dataDir()/styles/*.json, are read after them, as for prompt templates (engine/prompt_templates.h):
// a style with the id of an earlier one replaces it, and {"id", "hidden": true} removes it.
//
// A style needs an `id` (lower case words joined by hyphens), a `label` and a `description` (what
// to say for a new picture). The rest is optional: `category`, `tags`, `edit` (the instruction for
// an editing model), `keep` (what an edit leaves alone; the file's `keep` when the style has none,
// the built-in one when the file has none), `negative`, `thumbnail`. The files may be a
// stranger's: they are size-capped, their text is only ever shown as plain text, and what is left
// out is said in problems().

#include <QByteArray>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <optional>

#include "engine/document.h"
#include "engine/result.h"

namespace fugue {

struct PromptStyle {
    QString id;
    QString label;
    QString category;
    QStringList tags;
    QString description;
    QString edit;
    QString keep;
    QString negative;
    QString thumbnail; // read, not shown yet
    bool hidden = false;
};

class PromptStyles {
public:
    static constexpr qsizetype kLargestFile = 2 * 1024 * 1024; // bytes

    // Fugue's own styles, then the files of `userFolder` (default dataDir()/styles); read each
    // time, so a file dropped in is there at once.
    static PromptStyles load(const QString &userFolder = {});
    // One file's text; `what` names it in problems(). `keep` stands in when the file names none.
    static PromptStyles parse(const QByteArray &json, const QString &what, const QString &keep = {});

    // In the order the files list them; after load(), no hidden one.
    const QList<PromptStyle> &all() const { return m_styles; }
    const PromptStyle *find(const QString &id) const;
    // What was left out, one sentence each, naming the file and the style.
    const QStringList &problems() const { return m_problems; }

    // Adds `other`'s styles: one with the id of a style here replaces it, in its place.
    void merge(const PromptStyles &other);

private:
    QList<PromptStyle> m_styles;
    QStringList m_problems;
    QString m_keep; // the file's
};

// What the node makes: a picture from words, or a change to a photo.
enum class StyleUse { NewPicture, Edit };

// The words of the node's `use` input.
inline const QString kUseNewPicture = QStringLiteral("New picture");
inline const QString kUseEdit = QStringLiteral("Edit a photo");
inline StyleUse styleUseOf(const QString &word) { return word == kUseEdit ? StyleUse::Edit : StyleUse::NewPicture; }

struct StyleParts {
    QString prompt;
    QString description;
    QString keep;
    StyleUse use = StyleUse::NewPicture;
};

// The one prompt. A new picture: every {prompt} of the description is the prompt, literally;
// with none, the prompt, a full stop, then the description. An edit: the instruction, then what
// to keep, then the prompt as "Also: ...". An empty part leaves no punctuation behind.
QString composeStyled(const StyleParts &parts);

// What picking a style puts in the Description box: its `edit` for an edit, when it has one.
QString styleText(const PromptStyle &style, StyleUse use);

// The Description box when `use` changes from `from` to `to`: the style's other text while the
// box still holds the one it was given, else nothing (what was typed stays).
std::optional<QString> swappedStyleText(const PromptStyle &style, const QString &box, StyleUse from, StyleUse to);

// A Description left empty with a style this machine has (a command, a sweep or an agent set `style` alone): the
// library's text for `use`, with its keep and negative where those are empty. Else `boxes` as given.
struct StyleTexts {
    QString description;
    QString keep;
    QString negative;
};
StyleTexts resolvedStyle(const QString &id, StyleUse use, StyleTexts boxes);

// One box of a style node as a card shows it: the node's own input, or on a group instance's card the exposed
// input that leads to it.
struct StyleSlot {
    QString port;    // the card's input that writes it; empty: none does
    InputValue held; // what it holds now: the card's value, else the group's default, else the inner node's
    QString text() const;
};
struct StyleCard {
    StyleSlot style, use, description, keep, negative;
};
// The style nodes that `port` of the node `node` of graph.nodes is the `style` or `use` of: the node itself, or
// those inside it when it is a group instance. None for any other input.
QList<StyleCard> styleCards(const Document &document, const QString &node, const QString &port);

enum class StyleChange {
    Picked,     // from a picker or a form: Description always takes the style's text
    Set,        // by a command or a sweep: Description only while it holds no typed words
    UseSwitched // the style stays: Description follows `use` while it is the style's own
};
// What the boxes of `before` (the card as it was) take when its style is now `id` and its use `use`: the card's
// input and the text. Every writer of a style asks this. Keep and Negative are replaced only while empty or still
// holding the text of the style before; a linked box, or one the card has no input for, is left alone.
QList<std::pair<QString, QString>> styleWrites(const StyleCard &before, const QString &id, StyleUse use,
                                               const PromptStyles &styles, StyleChange change);

// Why `id` cannot be picked on this card (a group that does not expose Description would take the id alone and
// send the old text); empty when it can.
QString styleRefusal(const StyleCard &card, const QString &id);

// `bound` has its values in: where a `style` or `use` among `changed` differs from `before`'s, the boxes follow.
// `given` names ("node.input") what the caller set itself, which stays.
Errors followStyles(const Document &before, Document &bound, const QList<PortRef> &changed, const QSet<QString> &given,
                    StyleChange change);

// The two nodes with the boxes a style fills (`style`, `use`, `description`, `keep`, `negative`).
inline bool isStyleNode(const QString &type) {
    return type == QLatin1String("fugue/style") || type == QLatin1String("fugue/style-blend");
}

} // namespace fugue
