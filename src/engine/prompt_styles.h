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
#include <QString>
#include <QStringList>

#include <optional>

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

// The two nodes with the boxes a style fills (`style`, `use`, `description`, `keep`, `negative`).
inline bool isStyleNode(const QString &type) {
    return type == QLatin1String("fugue/style") || type == QLatin1String("fugue/style-blend");
}

} // namespace fugue
