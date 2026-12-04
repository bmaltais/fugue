#pragma once

// Skills (spec 14.2, Prompt Skill): a folder with SKILL.md (frontmatter `name` and `description`) and an optional
// references/ folder of text files. The text goes to a language model; nothing in the folder is run.
//
// A workflow and the folder around it may be a stranger's, so a node's `skill` input (widget "skill") holds a name and
// nothing else, and the one folder it can mean is `skills/<name>` of the workflow's own folder (skillHome, findSkill).
// Whatever runs, lists, copies or packs a skill finds it through those two.

#include "engine/result.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace fugue {

struct Document;
struct FileRoots;
class Registry;

// The top-level key of an unsaved workflow made from a template: the 10 hex of what the template's skills hold, which
// names the copy of them in the inputs folder. A saved workflow has its own folder and ignores the key.
inline constexpr const char *kSkillStoreKey = "skill_store";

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

// The folder whose `skills/` the names of a workflow mean: the one holding the file `workflow`; for an unsaved one, the
// store its `document` (its JSON, or its unknown top-level keys) names by kSkillStoreKey; empty when it has neither.
QString skillHome(const QString &workflow, const QJsonObject &document);

// The canonical folder `skills/<name>` of `home`. Refused (skill_invalid): a name with a separator, `~` or a leading dot,
// no such folder, and a `skills` or `skills/<name>` that is a link leading out of `home`.
Result<QString> findSkill(const QString &home, const QString &name);

// Reads the skill in `folder` (one findSkill gave). Refused, naming the file: a folder with no SKILL.md, a frontmatter
// without name or description, a link that leaves the folder, a file that is not UTF-8 text, and more than the limits.
Result<Skill> readSkill(const QString &folder);

// A hex SHA-256 of every file's path and bytes: what a result made with the skill is keyed by, wherever the folder is.
QString skillHash(const Skill &skill);

// The names of `home` that findSkill takes and that hold a SKILL.md, sorted.
QStringList skillNames(const QString &home);

// Copies each skill the document's nodes name from `from`'s skills into `to`'s, and no other. A skill already there with
// the same content is reused; another one under the name keeps it, the copy takes `-2`, `-3`... and the node's value
// follows. One that cannot be taken is a skill_invalid warning and its node keeps the name; a failed write is an error.
// `made` gets the folders written, for a caller that has to undo.
Errors carrySkills(Document &document, const Registry &registry, const QString &from, const QString &to,
                   QStringList *made = nullptr);

// For a template's `folder` opening as an unsaved workflow: copies all its skills into a store in the inputs folder,
// which the document then names (kSkillStoreKey), so each stays to be chosen. Any key the document came with goes.
Errors storeSkills(Document &document, const Registry &registry, const QString &folder, const FileRoots &roots);

// One skill a `skill` input can be set to.
struct SkillChoice {
    QString name;        // the folder's name, which the input then holds
    QString description; // its SKILL.md's, or why it cannot be read
};

QList<SkillChoice> skillChoices(const QString &home);

} // namespace fugue
