#pragma once

// Skills (spec 14.2, Prompt Skill): a folder with SKILL.md (frontmatter `name` and `description`) and an optional
// references/ folder of text files. The text goes to a language model; nothing in the folder is run.
//
// A workflow and the folder around it may be a stranger's, so a node's `skill` input (widget "skill") holds a name and
// nothing else. The name means the first of: `skills/<name>` of the workflow's own folder (skillHome), the person's
// `prompt-skills/<name>` in Fugue's data folder (then the Default's, in a project that inherits `prompts`), and the
// built-in skill of that name: `skills/<name>` of the templates (the fugue-workflows repo), looked for in the roots the
// templates come from (TemplateLibrary::standardRoots), the fetched online copy before the installed one. Whatever runs,
// lists, copies or packs a skill finds it through locateSkill.

#include "engine/result.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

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

// Where a name was found, in the order they are looked at.
enum class SkillSource { Workflow, Person, Default, BuiltIn };

struct FoundSkill {
    QString folder; // canonical
    SkillSource source = SkillSource::Workflow;
    QString commit; // a built-in one of the fetched online templates: the commit of that copy; else empty
};

// The person's skills folder: <dataDir>/prompt-skills.
QString userSkillsDir();

// The skill `name` means to a workflow whose folder is `home` (empty: it has none). The first source that has anything
// of the name decides: one that is refused there is never passed over for a later one. Refused (skill_invalid): a name
// with a separator, `~` or a leading dot, no such skill, and a skills folder or skill that is a link leading out of
// the folder that holds it (`home`, Fugue's data folder).
Result<FoundSkill> locateSkill(const QString &home, const QString &name);

// locateSkill's folder.
Result<QString> findSkill(const QString &home, const QString &name);

// Reads the skill in `folder` (one findSkill gave). Refused, naming the file: a folder with no SKILL.md, a frontmatter
// without name or description, a link that leaves the folder, a file that is not UTF-8 text, and more than the limits.
Result<Skill> readSkill(const QString &folder);

// A hex SHA-256 of every file's path and bytes: what a result made with the skill is keyed by, wherever the folder is.
QString skillHash(const Skill &skill);

// The names of `home`'s own skills folder that findSkill takes and that hold a SKILL.md, sorted.
QStringList skillNames(const QString &home);

// Copies the skill `name` means to `home` into `home`'s own skills folder, so it can be edited, or stays as it is when
// Fugue is updated, and returns the copy's name: `<name>-2` or the next that means nothing yet, since other workflows
// may be in the folder and `name` keeps its meaning to them. The folder's own skill is not copied: `name` comes back.
Result<QString> copySkillHere(const QString &home, const QString &name);

// Copies each skill the document's nodes name from `from`'s own skills into `to`'s, and no other. A person's or built-in
// skill stays by name, unless `to` has a different one of that name, which would take its place. A name is also taken
// when it means a different person's, Default or built-in skill: `to` may hold workflows that use that one. A skill already there with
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
    SkillSource source = SkillSource::Workflow;
};

// What a skill's version is shown as: the first 10 of its skillHash.
QString shortSkillVersion(const QString &hash);

// Where `found` is from, as View skill says it: the source, and for a built-in one when its copy was fetched and from
// which commit, or the Fugue it was installed with.
QString skillOrigin(const FoundSkill &found);

// What a run records of a skill it read: name, source ("workflow", "person", "default" or "built-in"), version
// (skillHash), and for a built-in one `commit` (fetched) or `fugue` (installed).
QJsonObject skillRecord(const QString &name, const FoundSkill &found, const QString &hash);

// The memory of what a node last ran with (state folder, skill-memory/), so a changed skill can be said and the old one
// kept. It is this machine's, by the workflow's file and the node's path: nothing is written into a workflow, so an
// older Fugue reads and runs it as before and a run never marks it changed. A workflow with no file has none. A skill of
// the workflow's own folder is the person's to edit: it is forgotten, not remembered. The text of each remembered
// version is kept beside, and dropped when nothing remembers it.
void rememberSkill(const QString &workflow, const QString &node, const QString &input, const QString &name, const FoundSkill &found,
                   const QString &version);

struct SkillChange {
    QString version; // what the node last ran with
    bool kept = false; // its text is here to be kept
};

// Set when the node last ran with another version of `name` than it means now.
std::optional<SkillChange> changedSkill(const QString &workflow, const QString &node, const QString &input, const QString &name);

// Copies the version the node last ran with into the workflow's own skills folder and returns the copy's name.
Result<QString> keepPreviousSkill(const QString &workflow, const QString &node, const QString &input, const QString &name);

// A source as the window names it: "This workflow", "Your skills", "Default project", "Built in".
QString skillSourceName(SkillSource source);

// Every name any source has, once each: by source in the lookup order, then by name.
QList<SkillChoice> skillChoices(const QString &home);

} // namespace fugue
