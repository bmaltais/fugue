#pragma once

// Skills (spec 14.2, Prompt Skill): a folder with SKILL.md (frontmatter `name` and `description`) and an optional
// references/ folder of text files, kept in a `skills/` folder beside a workflow or a template. A node's `skill`
// input (widget "skill") names one such folder. The text goes to a language model; nothing in the folder is run.

#include "engine/result.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace fugue {

// What SKILL.md and references/ may come to together: about 32 000 tokens, which a served model's context holds
// beside the pictures and the answer.
inline constexpr qint64 kMaxSkillBytes = 128 * 1024;
inline constexpr int kMaxSkillFiles = 32;

struct SkillFile {
    QString path; // inside the skill folder, with "/": "SKILL.md", "references/layout.md"
    QByteArray bytes;
};

struct Skill {
    QString name;
    QString description;
    QList<SkillFile> files;   // what the model reads: SKILL.md first, then references/ by path
    QList<SkillFile> notices; // LICENSE* and NOTICE* at the top: carried with the skill, not sent
};

// Reads the skill in `folder`. Refused, naming the file: a folder with no SKILL.md, a frontmatter without name or
// description, a link that leaves the folder, a file that is not UTF-8 text, and more than the limits above.
Result<Skill> readSkill(const QString &folder);

// A hex SHA-256 of every file's path and bytes: what a result made with the skill is keyed by, wherever the folder is.
QString skillHash(const Skill &skill);

// The folders in `skillsFolder` that hold a SKILL.md, by name, sorted. Linked folders are left out.
QStringList skillNames(const QString &skillsFolder);

// Copies every skill of `from` (a skills folder) into `to`, which is made when needed. A skill already there with the
// same content is reused; another one under the name keeps it and the copy takes `-2`, `-3`... `renamed` gets the
// folder name each skill of `from` has in `to`. A skill that cannot be read is refused, unless it is not `needed`.
Errors copySkills(const QString &from, const QString &to, const QString &needed, QHash<QString, QString> *renamed);

// A name for the skills of `skillsFolder` that changes when they do ("skills-<10 hex>"): where a template's go.
QString skillsFolderName(const QString &skillsFolder);

// One skill a `skill` input can be set to.
struct SkillChoice {
    QString value;       // what the input then holds: `skills/<name>` beside a saved workflow, else the folder
    QString name;        // the folder's name
    QString description; // its SKILL.md's
};

// The skills to choose from for an input holding `current` in the workflow file `workflow` (empty when unsaved): those
// beside the one it holds, else those of the `skills` folder beside the workflow.
QList<SkillChoice> skillChoices(const QString &current, const QString &workflow);

} // namespace fugue
