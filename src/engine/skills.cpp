#include "engine/skills.h"

#include "engine/file_roots.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QStringDecoder>

#include <algorithm>

namespace fugue {

namespace {

const QString kSkillFile = QStringLiteral("SKILL.md");
constexpr qint64 kMaxNotice = 64 * 1024;

Error unusable(const QString &message, const QString &hint = {}) {
    return makeError(QStringLiteral("skill_invalid"), message, hint);
}

// One file of the folder `root` (canonical), at most `limit` bytes of UTF-8 text.
Result<QByteArray> textFile(const QString &root, const QString &relative, qint64 limit) {
    const QString path = QDir(root).filePath(relative);
    const QString real = QFileInfo(path).canonicalFilePath();
    if (real.isEmpty() || !QFileInfo(real).isFile())
        return unusable(QStringLiteral("The skill's %1 is not a file.").arg(relative));
    if (!isInside(real, root))
        return unusable(QStringLiteral("The skill's %1 is a link that leads out of its folder.").arg(relative));
    QFile file(real);
    if (!file.open(QIODevice::ReadOnly))
        return unusable(QStringLiteral("The skill's %1 cannot be read: %2.").arg(relative, file.errorString()));
    const QByteArray bytes = file.read(limit + 1);
    if (bytes.size() > limit)
        return unusable(QStringLiteral("The skill is over %1 KB at %2.").arg(limit / 1024).arg(relative),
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
        if (out->size() >= kMaxSkillFiles)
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

} // namespace

Result<Skill> readSkill(const QString &folder) {
    const QString root = QFileInfo(folder).canonicalFilePath();
    if (root.isEmpty() || !QFileInfo(root).isDir())
        return unusable(QStringLiteral("There is no skill folder %1.").arg(folder),
                        QStringLiteral("Choose a skill, or put one in the skills folder beside the workflow."));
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
        const Result<QByteArray> bytes = textFile(root, path, left);
        if (!bytes)
            return bytes.errors();
        left -= bytes->size();
        skill.files.append({path, bytes.value()});
    }
    for (const QString &path : std::as_const(notices)) {
        const Result<QByteArray> bytes = textFile(root, path, kMaxNotice);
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

QStringList skillNames(const QString &skillsFolder) {
    QStringList names;
    for (const QFileInfo &item : QDir(skillsFolder).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name))
        if (QFileInfo::exists(item.absoluteFilePath() + QLatin1Char('/') + kSkillFile))
            names << item.fileName();
    return names;
}

Errors copySkills(const QString &from, const QString &to, const QString &needed, QHash<QString, QString> *renamed) {
    QList<std::pair<QString, Skill>> skills;
    for (const QString &name : skillNames(from)) {
        const Result<Skill> skill = readSkill(QDir(from).filePath(name));
        if (skill)
            skills.append({name, skill.value()});
        else if (name == needed)
            return skill.errors();
    }
    for (const auto &[name, skill] : std::as_const(skills)) {
        QString target = name;
        for (int n = 2;; ++n) {
            const QFileInfo there(QDir(to).filePath(target));
            if (!there.isSymLink() && (!there.exists() || sameContent(there.filePath(), skill)))
                break;
            target = QStringLiteral("%1-%2").arg(name).arg(n);
        }
        renamed->insert(name, target);
        const QString folder = QDir(to).filePath(target);
        if (QFileInfo::exists(folder))
            continue; // the same content
        // Written whole beside its place, then renamed: a skill is there in full or not at all.
        const QString partial = folder + QStringLiteral(".part");
        QDir(partial).removeRecursively();
        for (const QList<SkillFile> *list : {&skill.files, &skill.notices})
            for (const SkillFile &file : *list) {
                const QString path = QDir(partial).filePath(file.path);
                QDir().mkpath(QFileInfo(path).absolutePath());
                QSaveFile out(path);
                if (!out.open(QIODevice::WriteOnly) || out.write(file.bytes) != file.bytes.size() || !out.commit()) {
                    QDir(partial).removeRecursively();
                    return {makeError(QStringLiteral("node_failed"),
                                      QStringLiteral("Cannot write the skill %1: %2.").arg(name, out.errorString()))};
                }
            }
        if (!QDir().rename(partial, folder) && !sameContent(folder, skill)) {
            QDir(partial).removeRecursively();
            return {makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot put the skill %1 at %2.").arg(name, folder))};
        }
    }
    return {};
}

QString skillsFolderName(const QString &skillsFolder) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &name : skillNames(skillsFolder)) {
        const Result<Skill> skill = readSkill(QDir(skillsFolder).filePath(name));
        if (skill)
            hash.addData(name.toUtf8() + '\0' + skillHash(*skill).toLatin1());
    }
    return QStringLiteral("skills-") + QString::fromLatin1(hash.result().toHex().left(10));
}

QList<SkillChoice> skillChoices(const QString &current, const QString &workflow) {
    const QString beside = workflow.isEmpty() ? QString() : QFileInfo(workflow).absoluteDir().filePath(QStringLiteral("skills"));
    QString folder = beside;
    if (!current.trimmed().isEmpty()) {
        const Result<QString> located = inputFilePath(current, workflow, QString());
        if (located) {
            const QString parent = QFileInfo(located.value()).absolutePath();
            if (!skillNames(parent).isEmpty())
                folder = parent;
        }
    }
    QList<SkillChoice> choices;
    if (folder.isEmpty())
        return choices;
    const bool relative = !beside.isEmpty() && canonicalPath(folder) == canonicalPath(beside);
    for (const QString &name : skillNames(folder)) {
        const Result<Skill> skill = readSkill(folder + QLatin1Char('/') + name);
        choices.append({relative ? QStringLiteral("skills/") + name : folder + QLatin1Char('/') + name, name,
                        skill ? skill->description : skill.error().message});
    }
    return choices;
}

} // namespace fugue
