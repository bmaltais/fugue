// Save Character and Load Character (spec 14.7): a refined splat kept as a folder in the documents (engine/characters.h), so it
// outlives the results cache and a later workflow can start from it. The splat's PLY is copied byte for byte (its header
// comments, the predicted camera, travel with it); meta.json holds the splat's meta as it came (the fitted pose, the photo's
// identity) with the name, the time, Fugue's version, the notes and the optional photo and matte beside it as PNG files.

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "engine/atomic_file.h"
#include "engine/characters.h"
#include "engine/file_roots.h"
#include "engine/json.h"
#include "engine/media.h"
#include "nodes/kernels.h"
#include "nodes/save_files.h"

namespace fugue::nodes {

namespace {

const QString kSplat = QStringLiteral("splat");
const QString kName = QStringLiteral("name");

// A file of the folder written whole under its name, replacing one there.
Errors putFile(const FolderFd &dir, const char *leaf, const QByteArray &bytes) {
    const QString shown = QDir(dir.path()).filePath(QLatin1String(leaf));
    PartialFile partial(dir, QLatin1String(leaf));
    if (const Errors written = partial.write(bytes, shown); hasErrors(written))
        return written;
    const Result<bool> committed = partial.commit(shown, Overwrite::Replace);
    return committed ? Errors{} : committed.errors();
}

// A file of the folder read whole, through the folder's descriptor and never through a link; nothing when it is not there.
std::optional<QByteArray> readFile(const FolderFd &dir, const char *leaf) {
    const int fd = ::openat(dir.fd(), leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFile::AutoCloseHandle))
        return std::nullopt;
    return file.readAll();
}

Error alreadySaved(const QString &name) {
    return makeInputError(QStringLiteral("permission_denied"), kName,
                          QStringLiteral("The character \"%1\" is already saved, so it is not replaced.").arg(name),
                          QStringLiteral("Turn Overwrite on to replace it, or use another name."));
}

class SaveCharacterKernel : public NodeKernel {
public:
    // Under validate: the name is one a character can have.
    Errors check(const NodeContext &context) const override {
        if (const Value name = context.input(kName); context.inputs.contains(kName) && !name.isEmpty())
            if (const Result<QString> valid = characterName(name.text()); !valid)
                return valid.errors();
        return {};
    }

    Result<Values> run(const NodeContext &context) override {
        const Result<QString> name = characterName(context.input(kName).text());
        if (!name)
            return name.errors();
        const QString path = context.input(kSplat).json().toObject().value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            return makeInputError(QStringLiteral("missing_input"), kSplat, QStringLiteral("No splat is given."));
        QFile file(path);
        const QByteArray ply = file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        if (!ply.startsWith("ply"))
            return makeInputError(QStringLiteral("media_unreadable"), kSplat, QStringLiteral("%1 is not a splat file.").arg(path));
        file.close();

        // The pictures first: a failure here leaves nothing made.
        QByteArray photo, matte;
        for (const auto &[input, bytes] : {std::pair{"photo", &photo}, std::pair{"matte", &matte}}) {
            const Value value = context.input(QLatin1String(input));
            if (value.isEmpty())
                continue;
            const Result<MediaHandle> png = scratchPng(context, value.media(), QLatin1String(input));
            if (!png)
                return png.errors();
            QFile written(png->path());
            if (!written.open(QIODevice::ReadOnly))
                return makeError(QStringLiteral("internal"), QStringLiteral("Cannot read back %1.").arg(png->path()));
            *bytes = written.readAll();
            written.close();
            QFile::remove(png->path());
        }

        const Result<FolderFd> parent = parentFolder(context);
        if (!parent)
            return parent.errors();
        const bool replace = context.input(QStringLiteral("overwrite")).json().toBool();
        const QByteArray leaf = QFile::encodeName(name.value());
        struct stat info {};
        const bool exists = ::fstatat(parent->fd(), leaf.constData(), &info, AT_SYMLINK_NOFOLLOW) == 0;
        if (exists && !replace)
            return alreadySaved(name.value());
        if (!exists && ::mkdirat(parent->fd(), leaf.constData(), 0777) != 0)
            return errno == EEXIST ? Result<Values>(alreadySaved(name.value()))
                                   : Result<Values>(makeInputError(writeFailureCode(errno), kName,
                                                                   QStringLiteral("Cannot make the folder for %1: %2.")
                                                                       .arg(name.value(), QString::fromLocal8Bit(std::strerror(errno)))));
        const Result<FolderFd> dir = parent->below(name.value(), false);
        if (!dir)
            return dir.errors();
        const Errors written = write(*dir, context, name.value(), ply, photo, matte);
        if (hasErrors(written)) {
            if (!exists) // a character that was not there is not left half made
                QDir(dir->path()).removeRecursively();
            return written;
        }
        return Values{{QStringLiteral("path"), Value(dir->path())}};
    }

private:
    // charactersDir() made and opened, inside the run's write roots.
    static Result<FolderFd> parentFolder(const NodeContext &context) {
        const QString folder = canonicalPath(charactersDir());
        if (folder.isEmpty())
            return makeInputError(QStringLiteral("node_failed"), kName, QStringLiteral("The folder %1 goes through links that loop.").arg(charactersDir()));
        if (context.roots)
            if (const Result<QString> allowed = context.roots->checkWrite(folder, kName); !allowed)
                return allowed.errors();
        return FolderFd::open(folder, true);
    }

    // The files of the character: the splat, the pictures that were given, meta.json last; a picture not given this time is taken away, so
    // a replaced character is never part the old one.
    static Errors write(const FolderFd &dir, const NodeContext &context, const QString &name, const QByteArray &ply, const QByteArray &photo,
                        const QByteArray &matte) {
        if (const Errors made = putFile(dir, kCharacterSplat, ply); hasErrors(made))
            return made;
        for (const auto &[leaf, bytes] : {std::pair{kCharacterPhoto, &photo}, std::pair{kCharacterMatte, &matte}}) {
            if (bytes->isEmpty()) {
                ::unlinkat(dir.fd(), leaf, 0);
                continue;
            }
            if (const Errors made = putFile(dir, leaf, *bytes); hasErrors(made))
                return made;
        }
        const QJsonObject record{{"format", 1},
                                 {"name", name},
                                 {"created", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                                 {"fugue", QCoreApplication::applicationVersion()},
                                 {"notes", context.input(QStringLiteral("notes")).text()},
                                 {"meta", context.input(kSplat).json().toObject().value(QStringLiteral("meta")).toObject()}};
        return putFile(dir, kCharacterMeta, compactJson(record));
    }
};

class LoadCharacterKernel : public NodeKernel {
public:
    Errors check(const NodeContext &context) const override {
        if (const Value name = context.input(kName); context.inputs.contains(kName) && !name.isEmpty())
            if (const Result<QString> valid = characterName(name.text()); !valid)
                return valid.errors();
        return {};
    }

    // The files are not an input: what they are now is part of the key, so a character saved over is read again.
    QString keyExtraFor(const NodeContext &context) const override {
        const Result<QString> name = characterName(context.input(kName).text());
        if (!name)
            return {};
        QStringList parts;
        for (const char *leaf : {kCharacterSplat, kCharacterPhoto, kCharacterMatte, kCharacterMeta}) {
            const QFileInfo info(characterFolder(name.value()) + QLatin1Char('/') + QLatin1String(leaf));
            parts << QStringLiteral("%1:%2").arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
        }
        return parts.join(QLatin1Char(' '));
    }

    Result<Values> run(const NodeContext &context) override {
        const Result<QString> name = characterName(context.input(kName).text());
        if (!name)
            return name.errors();
        QString folder = canonicalPath(characterFolder(name.value()));
        if (context.roots) {
            const Result<QString> allowed = context.roots->checkRead(folder, kName);
            if (!allowed)
                return allowed.errors();
            folder = allowed.value();
        }
        const Result<FolderFd> dir = FolderFd::open(folder, false);
        const std::optional<QByteArray> ply = dir ? readFile(*dir, kCharacterSplat) : std::nullopt;
        if (!ply)
            return notFound(name.value());

        const QString splat = QDir(context.workDir).filePath(QStringLiteral("splat.ply"));
        if (const Errors copied = replaceFile(splat, *ply, splat); hasErrors(copied))
            return copied;
        QJsonObject record;
        Errors warnings;
        if (const std::optional<QByteArray> text = readFile(*dir, kCharacterMeta)) {
            QJsonParseError bad;
            record = QJsonDocument::fromJson(*text, &bad).object();
            if (bad.error != QJsonParseError::NoError)
                warnings << warning(QStringLiteral("The record of the character \"%1\" cannot be read, so its camera and notes are missing.").arg(name.value()));
        }
        Values values{{QStringLiteral("splat"), Value(QJsonObject{{"data", QStringLiteral("fugue/splat")},
                                                                   {"path", splat},
                                                                   {"meta", record.value(QStringLiteral("meta")).toObject()}})},
                      {QStringLiteral("notes"), Value(record.value(QStringLiteral("notes")).toString())}};
        for (const auto &[output, leaf] : {std::pair{"photo", kCharacterPhoto}, std::pair{"matte", kCharacterMatte}}) {
            const Result<MediaHandle> picture = MediaHandle::probeIn(MediaType::Image, *dir, QLatin1String(leaf), *context.hashes);
            if (picture)
                values.insert(QLatin1String(output), Value(picture.value()));
            else if (picture.error().code != QLatin1String("file_not_found"))
                return picture.errors();
        }
        return Result<Values>(values, warnings);
    }

private:
    static Error warning(const QString &message) {
        Error error = makeError(QStringLiteral("character_record"), message, QStringLiteral("Save the character again."));
        error.severity = Error::Severity::Warning;
        return error;
    }

    static Error notFound(const QString &name) {
        const QStringList kept = characterNames();
        return makeInputError(QStringLiteral("file_not_found"), kName,
                              QStringLiteral("There is no character \"%1\" in %2.").arg(name, charactersDir()),
                              kept.isEmpty() ? QStringLiteral("Save one with Save Character first.")
                                             : QStringLiteral("Saved: %1.").arg(kept.mid(0, 8).join(QStringLiteral(", "))));
    }
};

} // namespace

void addCharacterKernels(Kernels &kernels) {
    kernels.add("fugue/save-character", std::make_shared<SaveCharacterKernel>());
    kernels.add("fugue/load-character", std::make_shared<LoadCharacterKernel>());
}

} // namespace fugue::nodes
