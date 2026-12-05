#include "engine/skills.h"

#include "engine/document.h"
#include "engine/file_inputs.h"
#include "engine/file_roots.h"
#include "engine/paths.h"
#include "engine/project.h"
#include "engine/template_feed.h"
#include "engine/templates.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QLocale>
#include <QLockFile>
#include <QSet>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringDecoder>
#include <QUuid>

#include <algorithm>

namespace fugue {

namespace {

const QString kSkillFile = QStringLiteral("SKILL.md");
const QString kOwnFolder = QStringLiteral("skills");           // beside a workflow
const QString kPersonFolder = QStringLiteral("prompt-skills"); // in Fugue's data folder

// A folder of templates whose `skills/` holds built-in skills.
struct Shipped {
    QString root;
    bool fetched; // the online copy the feed switched to
};

// The roots of the built-in skills, in order: those of the templates that are not a person's own.
QList<Shipped> shippedRoots() {
    QList<Shipped> list;
    for (const TemplateRoot &root : TemplateLibrary::standardRoots()) {
        if (root.own)
            continue;
        const bool fetched = root.online && root.path.isEmpty();
        const QString path = fetched ? TemplateFeed::currentRoot() : root.path;
        if (!path.isEmpty())
            list.append({path, fetched});
    }
    return list;
}

// One folder that may hold skills: `<home>/<folder>/<name>`.
struct Place {
    QString home;
    QString folder;
    SkillSource source;
};

// The sources a name is looked for in, in order, but for the built-in ones.
QList<Place> places(const QString &home) {
    QList<Place> list;
    if (!home.isEmpty())
        list.append({home, kOwnFolder, SkillSource::Workflow});
    list.append({dataDir(), kPersonFolder, SkillSource::Person});
    // A project that inherits `prompts` (spec 1.4.2) also reads the Default's, after its own.
    if (sessionInherits().contains(QStringLiteral("prompts")) && QDir::cleanPath(baseDataDir()) != QDir::cleanPath(dataDir()))
        list.append({baseDataDir(), kPersonFolder, SkillSource::Default});
    return list;
}

bool hasEntry(const Place &place, const QString &name) {
    const QFileInfo entry(place.home + QLatin1Char('/') + place.folder + QLatin1Char('/') + name);
    return entry.exists() || entry.isSymLink();
}

// The canonical folder of `<home>/<folder>/<name>`, or empty when its skills folder or itself is a link leading out of
// the folder that holds it.
QString containedFolder(const Place &place, const QString &name) {
    const QString root = canonicalPath(place.home);
    const QString skills = canonicalPath(root + QLatin1Char('/') + place.folder);
    const QString folder = canonicalPath(skills + QLatin1Char('/') + name);
    if (root.isEmpty() || skills.isEmpty() || folder.isEmpty() || !isInside(skills, root) || !isInside(folder, root))
        return {};
    return folder;
}

Place shippedPlace(const Shipped &shipped) { return {shipped.root, kOwnFolder, SkillSource::BuiltIn}; }

// Whether a person's, the Default's or a built-in skill has `name`, a refused one too.
bool takenElsewhere(const QString &name) {
    for (const Place &place : places(QString()))
        if (hasEntry(place, name))
            return true;
    for (const Shipped &shipped : shippedRoots())
        if (hasEntry(shippedPlace(shipped), name))
            return true;
    return false;
}

QStringList foldersIn(const QString &folder) {
    return QDir(folder).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name);
}
constexpr qint64 kMaxNotice = 64 * 1024;

Error unusable(const QString &message, const QString &hint = {}) {
    return makeError(QStringLiteral("skill_invalid"), message, hint);
}

Error unwritten(const QString &name, const QString &why) {
    return makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot write the skill %1: %2.").arg(name, why));
}

// One file of the folder `root` (canonical) as UTF-8 text, at most `left` bytes: what remains of the `cap` it shares.
Result<QByteArray> textFile(const QString &root, const QString &relative, qint64 left, qint64 cap) {
    const QString path = QDir(root).filePath(relative);
    const QString real = QFileInfo(path).canonicalFilePath();
    if (real.isEmpty() || !QFileInfo(real).isFile())
        return unusable(QStringLiteral("The skill's %1 is not a file.").arg(relative));
    if (!isInside(real, root))
        return unusable(QStringLiteral("The skill's %1 is a link that leads out of its folder.").arg(relative));
    QFile file(real);
    if (!file.open(QIODevice::ReadOnly))
        return unusable(QStringLiteral("The skill's %1 cannot be read: %2.").arg(relative, file.errorString()));
    const QByteArray bytes = file.read(left + 1);
    if (bytes.size() > left)
        return unusable(QStringLiteral("The skill is over %1 KB at %2.").arg(cap / 1024).arg(relative),
                        QStringLiteral("Shorten the skill: a model reads all of it each time."));
    QStringDecoder utf8(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    const QString decoded = utf8(bytes);
    if (utf8.hasError() || bytes.contains('\0'))
        return unusable(QStringLiteral("The skill's %1 is not a UTF-8 text file.").arg(relative),
                        QStringLiteral("references/ holds text only."));
    return bytes;
}

// The files under `relative` of `root`, by path. Hidden files are left out; a linked folder is refused.
Errors filesUnder(const QString &root, const QString &relative, QStringList *out, int depth = 0) {
    const QFileInfoList items = QDir(QDir(root).filePath(relative))
                                    .entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name);
    for (const QFileInfo &item : items) {
        const QString inside = relative + QLatin1Char('/') + item.fileName();
        if (item.isDir()) {
            if (item.isSymLink() || depth >= 4)
                return {unusable(QStringLiteral("The skill's %1 is a linked or too deep folder.").arg(inside))};
            if (Errors failed = filesUnder(root, inside, out, depth + 1); !failed.isEmpty())
                return failed;
        } else {
            out->append(inside);
        }
        if (out->size() > kMaxSkillFiles)
            return {unusable(QStringLiteral("The skill has more than %1 files.").arg(kMaxSkillFiles))};
    }
    return {};
}

// `name` and `description` of a `---` frontmatter: "key: value" lines, a value of ">" or "|" (or none) continued by
// the indented lines after it.
QHash<QString, QString> frontmatter(const QString &text) {
    QHash<QString, QString> fields;
    const QStringList lines = text.split(QLatin1Char('\n'));
    if (lines.isEmpty() || lines.first().trimmed() != QLatin1String("---"))
        return fields;
    QString key;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QString line = lines.at(i);
        if (line.trimmed() == QLatin1String("---"))
            return fields;
        if (!key.isEmpty() && (line.startsWith(QLatin1Char(' ')) || line.startsWith(QLatin1Char('\t')))) {
            fields[key] = (fields.value(key) + QLatin1Char(' ') + line.trimmed()).trimmed();
            continue;
        }
        const qsizetype colon = line.indexOf(QLatin1Char(':'));
        if (colon <= 0)
            continue;
        key = line.left(colon).trimmed();
        QString value = line.mid(colon + 1).trimmed();
        if (value == QLatin1String(">") || value == QLatin1String("|") || value == QLatin1String(">-") || value == QLatin1String("|-"))
            value.clear();
        if (value.size() >= 2 && (value.front() == u'"' || value.front() == u'\'') && value.back() == value.front())
            value = value.mid(1, value.size() - 2);
        fields.insert(key, value);
    }
    return {}; // no closing line: not a frontmatter
}

bool sameContent(const QString &folder, const Skill &skill) {
    const Result<Skill> there = readSkill(folder);
    return there && skillHash(*there) == skillHash(skill);
}

// Writes `skill` as the folder `skills/<target>`: whole in a new folder beside it, then renamed, so a skill is there in
// full or not at all. Only that new folder is ever removed.
Errors writeSkillFolder(const Skill &skill, const QString &name, const QString &skills, const QString &target) {
    const QString folder = QDir(skills).filePath(target);
    const QString partial = QDir(skills).filePath(QStringLiteral(".part-") + QUuid::createUuid().toString(QUuid::WithoutBraces));
    if (!QDir().mkdir(partial))
        return {unwritten(name, QStringLiteral("no folder can be made in %1").arg(skills))};
    for (const QList<SkillFile> *list : {&skill.files, &skill.notices})
        for (const SkillFile &file : *list) {
            const QString path = QDir(partial).filePath(file.path);
            QDir().mkpath(QFileInfo(path).absolutePath());
            QSaveFile out(path);
            if (!out.open(QIODevice::WriteOnly) || out.write(file.bytes) != file.bytes.size() || !out.commit()) {
                QDir(partial).removeRecursively();
                return {unwritten(name, out.errorString())};
            }
        }
    if (QDir().rename(partial, folder))
        return {};
    QDir(partial).removeRecursively();
    if (sameContent(folder, skill))
        return {}; // another save put it there meanwhile
    return {unwritten(name, QStringLiteral("%1 cannot be made").arg(folder))};
}

// What a copy's name may already mean to the folder it goes into.
enum class Names {
    Private, // an unsaved workflow's store, read by it alone: only what the store holds counts
    Shared,  // a folder other workflows may be in: a name that means another skill to them is taken
    Fresh,   // a name that means nothing there yet, so that no other workflow comes to use the copy
};

// Writes `skill`, known as `name`, into the skills of `to` and returns the name it has there.
Result<QString> placeSkill(const Skill &skill, const QString &name, const QString &to, Names names, QStringList *made) {
    const QString root = canonicalPath(to);
    const QString skills = canonicalPath(root + QStringLiteral("/skills"));
    if (root.isEmpty() || skills.isEmpty() || !isInside(skills, root))
        return unusable(QStringLiteral("%1/skills is a link that leads out of its folder.").arg(to));
    if (!QDir().mkpath(skills))
        return unwritten(name, QStringLiteral("%1 cannot be made").arg(skills));
    const QString wanted = name.trimmed();
    QString target = wanted;
    for (int n = 2;; ++n) {
        const QFileInfo there(QDir(skills).filePath(target));
        if (!there.isSymLink() && !there.exists()) {
            // A new folder here must not change what `target` means to a workflow beside this one.
            if (names == Names::Private || !takenElsewhere(target))
                break;
            const Result<QString> meant = findSkill(QString(), target);
            if (names == Names::Shared && meant && sameContent(*meant, skill))
                break;
        } else if (names != Names::Fresh && !there.isSymLink() && sameContent(there.filePath(), skill)) {
            return target;
        }
        target = QStringLiteral("%1-%2").arg(wanted).arg(n);
    }
    if (Errors failed = writeSkillFolder(skill, wanted, skills, target); !failed.isEmpty())
        return failed;
    if (made)
        made->append(QDir(skills).filePath(target));
    return target;
}

// Copies the skill `name` means to `from` into the skills of `to` and returns the name it has there.
Result<QString> copySkill(const QString &from, const QString &name, const QString &to, Names names, QStringList *made) {
    const Result<QString> source = findSkill(from, name);
    if (!source)
        return source.errors();
    const Result<Skill> skill = readSkill(*source);
    if (!skill)
        return skill.errors();
    return placeSkill(*skill, name, to, names, made);
}

// A skill that cannot be taken does not stop what takes it: the node keeps the name and says what is wrong.
Error notTaken(Error error, const QString &node, const QString &input) {
    if (error.code == QLatin1String("skill_invalid"))
        error.severity = Error::Severity::Warning;
    error.node = node;
    error.input = input;
    return error;
}

// What the skills of `home` hold, as 10 hex.
QString skillsDigest(const QString &home, const QStringList &names) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &name : names) {
        const Result<QString> folder = findSkill(home, name);
        const Result<Skill> skill = folder ? readSkill(*folder) : Result<Skill>(folder.errors());
        hash.addData(name.toUtf8() + '\0' + (skill ? skillHash(*skill).toLatin1() : QByteArray()) + '\0');
    }
    return QString::fromLatin1(hash.result().toHex().left(10));
}

} // namespace

Result<Skill> readSkill(const QString &folder) {
    const QString root = QFileInfo(folder).canonicalFilePath();
    if (root.isEmpty() || !QFileInfo(root).isDir())
        return unusable(QStringLiteral("There is no skill folder %1.").arg(folder),
                        QStringLiteral("Choose a skill in the list."));
    if (!QFileInfo::exists(QDir(root).filePath(kSkillFile)))
        return unusable(QStringLiteral("%1 has no SKILL.md.").arg(folder));
    QStringList paths{kSkillFile};
    QStringList notices;
    for (const QFileInfo &item : QDir(root).entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name)) {
        if (item.fileName() == QLatin1String("references")) {
            if (item.isSymLink() || !item.isDir())
                return unusable(QStringLiteral("The skill's references is not a plain folder."));
            if (Errors failed = filesUnder(root, item.fileName(), &paths); !failed.isEmpty())
                return failed;
        } else if (item.isFile()
                   && (item.fileName().startsWith(QLatin1String("LICENSE")) || item.fileName().startsWith(QLatin1String("NOTICE")))) {
            notices << item.fileName();
        }
    }
    Skill skill;
    qint64 left = kMaxSkillBytes;
    for (const QString &path : std::as_const(paths)) {
        const Result<QByteArray> bytes = textFile(root, path, left, kMaxSkillBytes);
        if (!bytes)
            return bytes.errors();
        left -= bytes->size();
        skill.files.append({path, bytes.value()});
    }
    for (const QString &path : std::as_const(notices)) {
        const Result<QByteArray> bytes = textFile(root, path, kMaxNotice, kMaxNotice);
        if (!bytes)
            return bytes.errors();
        skill.notices.append({path, bytes.value()});
    }
    const QHash<QString, QString> fields = frontmatter(QString::fromUtf8(skill.files.first().bytes));
    skill.name = fields.value(QStringLiteral("name"));
    skill.description = fields.value(QStringLiteral("description"));
    if (skill.name.isEmpty() || skill.description.isEmpty())
        return unusable(QStringLiteral("%1's SKILL.md needs a frontmatter with a name and a description.").arg(QFileInfo(root).fileName()));
    return skill;
}

QString skillHash(const Skill &skill) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QList<SkillFile> *list : {&skill.files, &skill.notices})
        for (const SkillFile &file : *list) {
            hash.addData(file.path.toUtf8() + '\0' + QByteArray::number(file.bytes.size()) + '\0');
            hash.addData(file.bytes);
        }
    return QString::fromLatin1(hash.result().toHex());
}

QString skillHome(const QString &workflow, const QJsonObject &document) {
    if (!workflow.isEmpty())
        return QFileInfo(workflow).absolutePath();
    static const QRegularExpression digest(QStringLiteral("^[0-9a-f]{10}$"));
    const QString id = document.value(QLatin1String(kSkillStoreKey)).toString();
    return digest.match(id).hasMatch() ? inputsDir() + QStringLiteral("/skills-") + id : QString();
}

QString userSkillsDir() { return dataDir() + QLatin1Char('/') + kPersonFolder; }

Result<FoundSkill> locateSkill(const QString &home, const QString &name) {
    const QString wanted = name.trimmed();
    const QString choose = QStringLiteral("Choose one of the skills in the list.");
    if (wanted.isEmpty())
        return unusable(QStringLiteral("No skill is chosen."), choose);
    if (wanted.startsWith(QLatin1Char('.')) || wanted.startsWith(QLatin1Char('~')) || wanted.startsWith(QLatin1Char(':'))
        || wanted.contains(QLatin1Char('/')) || wanted.contains(QLatin1Char('\\')) || wanted.contains(QChar(0)))
        return unusable(QStringLiteral("%1 is not the name of a skill: a skill is named by its folder, not by a path.").arg(wanted),
                        choose);
    for (const Place &place : places(home)) {
        if (!hasEntry(place, wanted))
            continue;
        const QString folder = containedFolder(place, wanted);
        if (folder.isEmpty())
            return unusable(QStringLiteral("The skill %1 in %2 is a link that leads out of %3.")
                                .arg(wanted, place.home + QLatin1Char('/') + place.folder, place.home),
                            choose);
        if (!QFileInfo(folder).isDir())
            return unusable(QStringLiteral("%1/%2/%3 is not a skill folder.").arg(place.home, place.folder, wanted), choose);
        return FoundSkill{folder, place.source, {}};
    }
    // The first built-in copy this Fugue can read; when none can be, the first there is, so that it says why.
    std::optional<FoundSkill> unreadable;
    std::optional<Error> refused;
    for (const Shipped &shipped : shippedRoots()) {
        const Place place = shippedPlace(shipped);
        if (!hasEntry(place, wanted))
            continue;
        const QString folder = containedFolder(place, wanted);
        if (folder.isEmpty() || !QFileInfo(folder).isDir()) {
            refused = unusable(QStringLiteral("The built-in skill %1 in %2 is a link that leads out, or no folder.")
                                   .arg(wanted, shipped.root),
                               choose);
            continue;
        }
        const FoundSkill found{folder, SkillSource::BuiltIn, shipped.fetched ? QFileInfo(shipped.root).fileName() : QString()};
        if (readSkill(folder).ok())
            return found;
        if (!unreadable)
            unreadable = found;
    }
    if (unreadable)
        return *unreadable;
    if (refused)
        return *refused;
    return unusable(QStringLiteral("There is no skill %1.").arg(wanted),
                    QStringLiteral("Choose one in the list, or put one in a skills folder beside the workflow or in %1.")
                        .arg(userSkillsDir()));
}

Result<QString> findSkill(const QString &home, const QString &name) {
    const Result<FoundSkill> found = locateSkill(home, name);
    if (!found)
        return found.errors();
    return found->folder;
}

QStringList skillNames(const QString &home) {
    QStringList names;
    if (home.isEmpty())
        return names;
    for (const QString &name : foldersIn(home + QLatin1Char('/') + kOwnFolder)) {
        const Result<QString> folder = findSkill(home, name);
        if (folder && QFileInfo::exists(*folder + QLatin1Char('/') + kSkillFile))
            names << name;
    }
    return names;
}

namespace {

// Whether `to` has something of its own under `name` that is not the skill in `folder`.
bool shadows(const QString &to, const QString &name, const QString &folder) {
    const Place own{to, kOwnFolder, SkillSource::Workflow};
    if (to.isEmpty() || !hasEntry(own, name))
        return false;
    const Result<Skill> skill = readSkill(folder);
    return skill && !sameContent(to + QLatin1Char('/') + kOwnFolder + QLatin1Char('/') + name, *skill);
}

} // namespace

Result<QString> copySkillHere(const QString &home, const QString &name) {
    if (home.isEmpty())
        return unusable(QStringLiteral("The workflow is not saved yet, so it has no skills folder."),
                        QStringLiteral("Save the workflow first."));
    const Result<FoundSkill> found = locateSkill(home, name);
    if (!found)
        return found.errors();
    if (found->source == SkillSource::Workflow)
        return name.trimmed();
    return copySkill(home, name, home, Names::Fresh, nullptr);
}

Errors carrySkills(Document &document, const Registry &registry, const QString &from, const QString &to, QStringList *made) {
    Errors errors;
    forEachSkillLiteral(document, registry, [&](const QString &node, const QString &input, InputValue &value) {
        const QString text = value.literal().toString().trimmed();
        if (text.isEmpty())
            return;
        const Result<FoundSkill> found = locateSkill(from, text);
        // A person's or built-in skill is found from anywhere, unless the new folder has another of that name.
        if (found && found->source != SkillSource::Workflow && !shadows(to, text, found->folder))
            return;
        // An unsaved workflow with no store has nothing to copy: a name `to` already has is then simply right.
        if (!found && from.isEmpty() && findSkill(to, text))
            return;
        const Result<QString> name = copySkill(from, text, to, Names::Shared, made);
        if (!name)
            errors << notTaken(name.error(), node, input);
        else if (*name != text)
            value = InputValue::literal(*name);
    });
    return errors;
}

Errors storeSkills(Document &document, const Registry &registry, const QString &folder, const FileRoots &roots) {
    document.extra.remove(QLatin1String(kSkillStoreKey));
    const QStringList names = skillNames(folder);
    if (names.isEmpty())
        return {};
    const QString digest = skillsDigest(folder, names);
    const QString store = inputsDir() + QStringLiteral("/skills-") + digest;
    if (const Result<QString> allowed = roots.checkWrite(store, QStringLiteral("skill")); !allowed)
        return allowed.errors();
    Errors errors;
    QHash<QString, QString> renamed; // only where the stored copy was changed by hand
    for (const QString &name : names) {
        const Result<QString> stored = copySkill(folder, name, store, Names::Private, nullptr);
        if (!stored)
            errors << notTaken(stored.error(), {}, {});
        else if (*stored != name)
            renamed.insert(name, *stored);
    }
    forEachSkillLiteral(document, registry, [&](const QString &, const QString &, InputValue &value) {
        if (const auto it = renamed.constFind(value.literal().toString().trimmed()); it != renamed.constEnd())
            value = InputValue::literal(*it);
    });
    document.extra.insert(QLatin1String(kSkillStoreKey), digest);
    return errors;
}

QString skillSourceName(SkillSource source) {
    switch (source) {
    case SkillSource::Workflow:
        return QCoreApplication::translate("Skills", "This workflow");
    case SkillSource::Person:
        return QCoreApplication::translate("Skills", "Your skills");
    case SkillSource::Default:
        return QCoreApplication::translate("Skills", "Default project");
    case SkillSource::BuiltIn:
        return QCoreApplication::translate("Skills", "Built in");
    }
    return {};
}

QList<SkillChoice> skillChoices(const QString &home) {
    QList<SkillChoice> choices;
    QStringList seen;
    const auto add = [&](const QString &name) {
        if (seen.contains(name))
            return;
        seen << name;
        // The source a run would take it from: one refused there lists nothing, no later one stands in.
        const Result<FoundSkill> found = locateSkill(home, name);
        if (!found || !QFileInfo::exists(found->folder + QLatin1Char('/') + kSkillFile))
            return;
        const Result<Skill> skill = readSkill(found->folder);
        choices.append({name, skill ? skill->description : skill.error().message, found->source});
    };
    for (const Place &place : places(home))
        for (const QString &name : foldersIn(place.home + QLatin1Char('/') + place.folder))
            add(name);
    for (const Shipped &shipped : shippedRoots())
        for (const QString &name : foldersIn(shipped.root + QLatin1Char('/') + kOwnFolder))
            add(name);
    // A name a later source listed may have been found in an earlier one (a link there is not a folder): keep the order.
    std::stable_sort(choices.begin(), choices.end(), [](const SkillChoice &a, const SkillChoice &b) {
        return a.source != b.source ? a.source < b.source : a.name < b.name;
    });
    return choices;
}

QString shortSkillVersion(const QString &hash) { return hash.left(10); }

QString skillOrigin(const FoundSkill &found) {
    const QString source = skillSourceName(found.source);
    if (found.source != SkillSource::BuiltIn)
        return source;
    if (found.commit.isEmpty())
        return QCoreApplication::translate("Skills", "%1 · installed with Fugue %2").arg(source, QCoreApplication::applicationVersion());
    // The feed has no commit date: the day this copy was fetched, which is when its folder was made.
    const QDate fetched = QFileInfo(TemplateFeed::storeDir() + QLatin1Char('/') + found.commit).lastModified().date();
    return QCoreApplication::translate("Skills", "%1 · updated online, fetched %2, commit %3")
        .arg(source, QLocale().toString(fetched, QLocale::ShortFormat), found.commit.left(7));
}

QJsonObject skillRecord(const QString &name, const FoundSkill &found, const QString &hash) {
    static const char *const sources[] = {"workflow", "person", "default", "built-in"};
    QJsonObject record{{"name", name}, {"source", QLatin1String(sources[int(found.source)])}, {"version", hash}};
    if (!found.commit.isEmpty())
        record.insert(QStringLiteral("commit"), found.commit);
    else if (found.source == SkillSource::BuiltIn)
        record.insert(QStringLiteral("fugue"), QCoreApplication::applicationVersion());
    return record;
}

namespace {

QString memoryDir() { return stateDir() + QStringLiteral("/skill-memory"); }

QString memoryFile(const QString &workflow) {
    const QByteArray path = QFileInfo(workflow).absoluteFilePath().toUtf8();
    return memoryDir() + QLatin1Char('/') + QString::fromLatin1(QCryptographicHash::hash(path, QCryptographicHash::Sha1).toHex())
           + QStringLiteral(".json");
}

QJsonObject readMemory(const QString &file) {
    QFile in(file);
    return in.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(in.readAll()).object() : QJsonObject();
}

bool isVersion(const QString &text) {
    static const QRegularExpression digest(QStringLiteral("^[0-9a-f]{64}$"));
    return digest.match(text).hasMatch();
}

QString keptFolder(const QString &version) { return memoryDir() + QStringLiteral("/texts/") + version; }

// Drops the kept texts no workflow's memory names, and the memory of workflows that are gone.
void pruneMemory() {
    QSet<QString> used;
    for (const QFileInfo &item : QDir(memoryDir()).entryInfoList({QStringLiteral("*.json")}, QDir::Files)) {
        const QJsonObject memory = readMemory(item.filePath());
        if (!QFileInfo::exists(memory.value(QLatin1String("workflow")).toString())) {
            QFile::remove(item.filePath());
            continue;
        }
        for (const QJsonValue entry : memory.value(QLatin1String("nodes")).toObject())
            used.insert(entry.toObject().value(QLatin1String("version")).toString());
    }
    for (const QString &version : foldersIn(memoryDir() + QStringLiteral("/texts")))
        if (isVersion(version) && !used.contains(version))
            QDir(keptFolder(version)).removeRecursively();
}

} // namespace

void rememberSkill(const QString &workflow, const QString &node, const QString &input, const QString &name, const FoundSkill &found,
                   const QString &version) {
    if (workflow.isEmpty() || !isVersion(version))
        return;
    const QString file = memoryFile(workflow);
    const QString key = node + QLatin1Char('/') + input;
    const bool forget = found.source == SkillSource::Workflow;
    if (forget && !QFileInfo::exists(file))
        return;
    if (!QDir().mkpath(memoryDir() + QStringLiteral("/texts")))
        return;
    QLockFile lock(memoryDir() + QStringLiteral("/.lock"));
    if (!lock.tryLock(2000))
        return;
    QJsonObject memory = readMemory(file);
    QJsonObject nodes = memory.value(QLatin1String("nodes")).toObject();
    const QJsonObject before = nodes.value(key).toObject();
    const QJsonObject now{{"name", name.trimmed()}, {"version", version}};
    if (forget ? before.isEmpty() : before == now && QFileInfo::exists(keptFolder(version)))
        return;
    if (forget) {
        nodes.remove(key);
    } else {
        if (!QFileInfo::exists(keptFolder(version))) {
            // The text that was read, or nothing: one changed meanwhile is not kept under this version.
            const Result<Skill> skill = readSkill(found.folder);
            if (skill && skillHash(*skill) == version)
                writeSkillFolder(*skill, name, memoryDir() + QStringLiteral("/texts"), version);
        }
        nodes.insert(key, now);
    }
    memory = {{"workflow", QFileInfo(workflow).absoluteFilePath()}, {"nodes", nodes}};
    QSaveFile out(file);
    if (out.open(QIODevice::WriteOnly) && out.write(QJsonDocument(memory).toJson()) >= 0 && out.commit() && !before.isEmpty())
        pruneMemory();
}

std::optional<SkillChange> changedSkill(const QString &workflow, const QString &node, const QString &input, const QString &name) {
    if (workflow.isEmpty())
        return std::nullopt;
    const QJsonObject entry = readMemory(memoryFile(workflow))
                                  .value(QLatin1String("nodes"))
                                  .toObject()
                                  .value(node + QLatin1Char('/') + input)
                                  .toObject();
    const QString version = entry.value(QLatin1String("version")).toString();
    if (!isVersion(version) || entry.value(QLatin1String("name")).toString() != name.trimmed())
        return std::nullopt;
    const Result<QString> folder = findSkill(skillHome(workflow, {}), name);
    const Result<Skill> skill = folder ? readSkill(*folder) : Result<Skill>(folder.errors());
    if (skill && skillHash(*skill) == version)
        return std::nullopt;
    const Result<Skill> kept = readSkill(keptFolder(version));
    return SkillChange{version, kept && skillHash(*kept) == version};
}

Result<QString> keepPreviousSkill(const QString &workflow, const QString &node, const QString &input, const QString &name) {
    const std::optional<SkillChange> change = changedSkill(workflow, node, input, name);
    if (!change || !change->kept)
        return unusable(QStringLiteral("There is no previous version of %1 to keep.").arg(name.trimmed()));
    const Result<Skill> skill = readSkill(keptFolder(change->version));
    if (!skill)
        return skill.errors();
    return placeSkill(*skill, name.trimmed(), skillHome(workflow, {}), Names::Shared, nullptr);
}

} // namespace fugue
