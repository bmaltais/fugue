// Save Character, Load Character and Add View (spec 14.7): a refined splat kept as a folder in the documents (engine/characters.h), so it
// outlives the results cache and a later workflow can start from it. The splat's PLY is copied byte for byte (its header
// comments, the predicted camera, travel with it); meta.json holds the splat's meta as it came (the fitted pose, the photo's
// identity) with the name, the time, Fugue's version, the notes and the optional photo and matte beside it as PNG files.
// Add View adds a training view (a cut-out picture and its camera) under views/ with an entry in views.json.

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <vips/vips8>

#include "engine/atomic_file.h"
#include "engine/characters.h"
#include "engine/file_roots.h"
#include "engine/json.h"
#include "engine/media.h"
#include "engine/vips.h"
#include "nodes/camera_view.h"
#include "nodes/kernels.h"
#include "nodes/save_files.h"

namespace fugue::nodes {

namespace {

const QString kSplat = QStringLiteral("splat");
const QString kName = QStringLiteral("name");
const QString kCharacter = QStringLiteral("character");
const QString kPicture = QStringLiteral("picture");
const QString kViewsFolder = QStringLiteral("views");
constexpr char kViewsList[] = "views.json";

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

// charactersDir() made and opened, inside the run's write roots.
Result<FolderFd> charactersFolder(const NodeContext &context, const QString &input) {
    const QString folder = canonicalPath(charactersDir());
    if (folder.isEmpty())
        return makeInputError(QStringLiteral("node_failed"), input, QStringLiteral("The folder %1 goes through links that loop.").arg(charactersDir()));
    if (context.roots)
        if (const Result<QString> allowed = context.roots->checkWrite(folder, input); !allowed)
            return allowed.errors();
    return FolderFd::open(folder, true);
}

// `picture` written as a PNG in the node's work folder and read back whole, the scratch file removed.
Result<QByteArray> pngBytes(const NodeContext &context, const MediaHandle &picture, const QString &name) {
    const Result<MediaHandle> png = scratchPng(context, picture, name);
    if (!png)
        return png.errors();
    QFile written(png->path());
    if (!written.open(QIODevice::ReadOnly))
        return makeError(QStringLiteral("internal"), QStringLiteral("Cannot read back %1.").arg(png->path()));
    const QByteArray bytes = written.readAll();
    written.close();
    QFile::remove(png->path());
    return bytes;
}

Error alreadySaved(const QString &name) {
    return makeInputError(QStringLiteral("permission_denied"), kName,
                          QStringLiteral("The character \"%1\" is already saved, so it is not replaced.").arg(name),
                          QStringLiteral("Turn Overwrite on to replace it, or use another name."));
}

// The enabled views of a character, as Load Character gives them: the pictures (with their alpha) in views.json's order, and the list
// of their cameras, windows, weights and fades as text, one object per picture (the form a refinement takes). Neither when there is no
// views.json; a list or a picture that cannot be read is an error that names the file.
struct LoadedViews {
    QList<Value> pictures;
    QJsonArray settings;
};

Result<LoadedViews> loadViews(const FolderFd &dir, FileHashes &hashes) {
    const QString listPath = QDir(dir.path()).filePath(kViewsList);
    const auto broken = [](const QString &message) {
        return makeError(QStringLiteral("character_record"), message, QStringLiteral("Fix or delete that file, or add the views again."));
    };
    const std::optional<QByteArray> text = readFile(dir, kViewsList);
    if (!text)
        return LoadedViews{};
    QJsonParseError bad;
    const QJsonDocument document = QJsonDocument::fromJson(*text, &bad);
    if (bad.error != QJsonParseError::NoError || !document.isArray())
        return broken(QStringLiteral("The list of views of this character, %1, cannot be read.").arg(listPath));

    LoadedViews loaded;
    std::optional<FolderFd> folder; // views/, opened when a view needs it
    for (const QJsonValue &item : document.array()) {
        const QJsonObject entry = item.toObject();
        if (!entry.value(QStringLiteral("enabled")).toBool(true))
            continue;
        const QString file = entry.value(QStringLiteral("file")).toString();
        const QString prefix = kViewsFolder + QLatin1Char('/');
        const QString leaf = file.mid(prefix.size());
        if (!file.startsWith(prefix) || leaf.isEmpty() || leaf.contains(QLatin1Char('/')) || leaf.startsWith(QLatin1Char('.')))
            return broken(QStringLiteral("The list of views of this character, %1, names a picture that is not in views/: \"%2\".").arg(listPath, file));
        const QString shown = QDir(dir.path()).filePath(file);
        if (!folder) {
            Result<FolderFd> opened = dir.below(kViewsFolder, false);
            if (!opened)
                return broken(QStringLiteral("The view picture %1 cannot be read: %2").arg(shown, opened.error().message));
            folder.emplace(std::move(opened.value()));
        }
        const Result<MediaHandle> picture = MediaHandle::probeIn(MediaType::Image, *folder, leaf, hashes);
        if (!picture)
            return broken(QStringLiteral("The view picture %1 cannot be read: %2").arg(shown, picture.error().message));
        loaded.pictures.append(Value(picture.value()));
        loaded.settings.append(QJsonObject{{"camera", entry.value(QStringLiteral("camera"))},
                                           {"window", entry.value(QStringLiteral("window"))},
                                           {"weight", entry.value(QStringLiteral("weight"))},
                                           {"fade_bottom", entry.value(QStringLiteral("fade_bottom"))}});
    }
    return loaded;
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
            const Result<QByteArray> png = pngBytes(context, value.media(), QLatin1String(input));
            if (!png)
                return png.errors();
            *bytes = png.value();
        }

        const Result<FolderFd> parent = charactersFolder(context, kName);
        if (!parent)
            return parent.errors();
        const bool replace = context.input(QStringLiteral("overwrite")).json().toBool();
        const QByteArray leaf = QFile::encodeName(name.value());
        struct stat info {};
        const bool exists = ::fstatat(parent->fd(), leaf.constData(), &info, AT_SYMLINK_NOFOLLOW) == 0;
        if (!exists && ::mkdirat(parent->fd(), leaf.constData(), 0777) != 0)
            return errno == EEXIST ? Result<Values>(alreadySaved(name.value()))
                                   : Result<Values>(makeInputError(writeFailureCode(errno), kName,
                                                                   QStringLiteral("Cannot make the folder for %1: %2.")
                                                                       .arg(name.value(), QString::fromLocal8Bit(std::strerror(errno)))));
        const Result<FolderFd> dir = parent->below(name.value(), false);
        if (!dir)
            return exists && !replace ? Result<Values>(alreadySaved(name.value())) : Result<Values>(dir.errors());
        // A folder Add View made holds views and no splat: it is not a saved character yet, so it is written into without Overwrite.
        if (exists && !replace && ::fstatat(dir->fd(), kCharacterSplat, &info, AT_SYMLINK_NOFOLLOW) == 0)
            return alreadySaved(name.value());
        const Errors written = write(*dir, context, name.value(), ply, photo, matte);
        if (hasErrors(written)) {
            if (!exists) // a character that was not there is not left half made
                QDir(dir->path()).removeRecursively();
            return written;
        }
        return Values{{QStringLiteral("path"), Value(dir->path())}};
    }

private:
    // The files of the character: the splat, the pictures that were given, meta.json last; a picture not given this time is taken away, so
    // a replaced character is never part the old one. views/ and views.json (Add View's) are not touched: they are not part of what a
    // save replaces.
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
        // The views too: what is listed (views.json) and each picture of views/, so a view added or changed runs this again.
        const QString folder = characterFolder(name.value());
        const QFileInfo list(folder + QLatin1Char('/') + QLatin1String(kViewsList));
        parts << QStringLiteral("%1:%2").arg(list.size()).arg(list.lastModified().toMSecsSinceEpoch());
        for (const QFileInfo &view : QDir(folder + QLatin1Char('/') + kViewsFolder).entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name))
            parts << QStringLiteral("%1:%2:%3").arg(view.fileName()).arg(view.size()).arg(view.lastModified().toMSecsSinceEpoch());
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
        const Result<LoadedViews> views = loadViews(*dir, *context.hashes);
        if (!views)
            return views.errors();
        values.insert(QStringLiteral("views"), Value::list(views->pictures));
        values.insert(QStringLiteral("views_json"), Value(QString::fromUtf8(QJsonDocument(views->settings).toJson(QJsonDocument::Compact))));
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

// One picture and its camera added to a character's training views: <character>/views/<id>.png and an entry of views.json (the
// character's folder, beside views/). The id is a hash of the picture and the camera and window, so the same view added again
// replaces its entry (and its weight, fade and enabled with it) instead of piling up.
class AddViewKernel : public NodeKernel {
public:
    Errors check(const NodeContext &asked) const override {
        const Result<NodeContext> laid = withCamera(asked);
        if (!laid)
            return laid.errors();
        return checkNumbers(*laid, cameraPending(asked));
    }

    QStringList unkeyedInputs(const NodeContext &context) const override { return unkeyedByCamera(context); }

    Result<Values> run(const NodeContext &asked) override {
        const Result<NodeContext> laid = withCamera(asked); // a linked camera replaces the camera and window numbers
        if (!laid)
            return laid.errors();
        const NodeContext &context = *laid;
        if (const Errors problems = checkNumbers(context, false); hasErrors(problems))
            return problems;
        const Result<QString> name = characterName(context.input(kCharacter).text(), kCharacter);
        if (!name)
            return name.errors();

        // The picture first: a failure here leaves nothing made.
        const Value picture = context.input(kPicture);
        if (picture.isEmpty())
            return makeInputError(QStringLiteral("missing_input"), kPicture, QStringLiteral("No picture is given."));
        const Result<vips::VImage> image = picture.media().image();
        if (!image)
            return image.errors();
        try {
            initVips();
            if (!hasAlphaBand(image.value()))
                return makeInputError(QStringLiteral("value_not_accepted"), kPicture,
                                      QStringLiteral("The picture has no transparency: a view of a character is a cut-out of it."),
                                      QStringLiteral("Put Remove Background (or a mask that is joined as alpha) before Add View."));
        } catch (const vips::VError &error) {
            return makeInputError(QStringLiteral("media_unreadable"), kPicture, QString::fromUtf8(error.what()));
        }
        const Result<QByteArray> png = pngBytes(context, picture.media(), QStringLiteral("view"));
        if (!png)
            return png.errors();

        const auto numbers = [&](std::initializer_list<const char *> inputs) {
            QJsonObject object;
            for (const char *input : inputs)
                object.insert(QLatin1String(input), context.input(QLatin1String(input)).number());
            return object;
        };
        const QJsonObject camera = numbers({"azimuth", "elevation", "roll", "distance", "target_x", "target_y", "target_z", "lens"});
        const QJsonObject window = numbers({"x", "y", "w", "h"});
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(png.value());
        hash.addData(compactJson({{"camera", camera}, {"window", window}}));
        const QString id = QString::fromLatin1(hash.result().toHex().left(12));
        const QJsonObject entry{{"id", id},
                                {"file", QStringLiteral("%1/%2.png").arg(kViewsFolder, id)},
                                {"camera", camera},
                                {"window", window},
                                {"weight", context.input(QStringLiteral("weight")).number()},
                                {"fade_bottom", context.input(QStringLiteral("fade_bottom")).number()},
                                {"enabled", context.input(QStringLiteral("enabled")).json().toBool(true)}};

        const Result<FolderFd> parent = charactersFolder(context, kCharacter);
        if (!parent)
            return parent.errors();
        const QByteArray leaf = QFile::encodeName(name.value());
        struct stat info {};
        const bool exists = ::fstatat(parent->fd(), leaf.constData(), &info, AT_SYMLINK_NOFOLLOW) == 0;
        if (!exists && ::mkdirat(parent->fd(), leaf.constData(), 0777) != 0 && errno != EEXIST)
            return makeInputError(writeFailureCode(errno), kCharacter,
                                  QStringLiteral("Cannot make the folder for %1: %2.").arg(name.value(), QString::fromLocal8Bit(std::strerror(errno))));
        const Result<FolderFd> dir = parent->below(name.value(), false);
        if (!dir)
            return dir.errors();
        const Errors written = append(*dir, entry, png.value());
        if (hasErrors(written)) {
            if (!exists) // a character that was not there is not left half made
                QDir(dir->path()).removeRecursively();
            return written;
        }
        return Values{{kCharacter, Value(name.value())}};
    }

private:
    // What a run would refuse on (the numbers as the node means them: a linked camera already laid over them); the window's are not
    // judged while `windowPending` (they will be the camera's, not known yet).
    static Errors checkNumbers(const NodeContext &context, bool windowPending) {
        if (known(context, kCharacter))
            if (const Result<QString> valid = characterName(context.input(kCharacter).text(), kCharacter); !valid)
                return valid.errors();
        const auto number = [&](const char *input, double fallback) {
            const QString key = QLatin1String(input);
            return known(context, key) ? context.input(key).number() : fallback;
        };
        // The window of a linked camera is not this node's input to change: the fault is reported on the camera.
        const bool fromCamera = !context.input(QStringLiteral("camera")).isEmpty();
        const auto refuse = [](const char *input, const QString &message) {
            return Errors{makeInputError(QStringLiteral("value_out_of_range"), QLatin1String(input), message)};
        };
        const auto refuseWindow = [&](const char *input, const QString &message) {
            return refuse(fromCamera ? "camera" : input, message);
        };
        if (const double weight = number("weight", 1); !(weight > 0))
            return refuse("weight", QStringLiteral("The weight is %1; it must be above 0.").arg(weight));
        if (const double fade = number("fade_bottom", 0); !(fade >= 0 && fade < 1))
            return refuse("fade_bottom", QStringLiteral("The bottom fade is %1; it must be 0 or more and below 1.").arg(fade));
        if (windowPending)
            return {};
        const double x = number("x", 0), y = number("y", 0), w = number("w", 1), h = number("h", 1);
        constexpr double slack = 1e-6; // fractions that came from pixels may add up to a hair over 1
        if (!(x >= 0 && x <= 1))
            return refuseWindow("x", QStringLiteral("The window's left edge is %1; it must be 0 to 1.").arg(x));
        if (!(y >= 0 && y <= 1))
            return refuseWindow("y", QStringLiteral("The window's top edge is %1; it must be 0 to 1.").arg(y));
        if (!(w > 0 && x + w <= 1 + slack))
            return refuseWindow("w", QStringLiteral("The window is %1 wide from %2; it must have an area and stay inside the view.").arg(w).arg(x));
        if (!(h > 0 && y + h <= 1 + slack))
            return refuseWindow("h", QStringLiteral("The window is %1 high from %2; it must have an area and stay inside the view.").arg(h).arg(y));
        return {};
    }

    static bool known(const NodeContext &context, const QString &input) {
        return context.inputs.contains(input) && !context.input(input).isEmpty();
    }

    // The picture, then the list with the entry in it (in place of the one with its id, else at the end): the list goes last, so
    // it never names a picture that is not there. Two writers of one character take turns on the folder's lock.
    static Errors append(const FolderFd &dir, const QJsonObject &entry, const QByteArray &png) {
        ::flock(dir.fd(), LOCK_EX); // released when `dir` is closed
        const Result<FolderFd> views = dir.below(kViewsFolder, true);
        if (!views)
            return views.errors();
        const QString id = entry.value(QStringLiteral("id")).toString();
        if (const Errors made = putFile(*views, QFile::encodeName(id + QStringLiteral(".png")).constData(), png); hasErrors(made))
            return made;

        QJsonArray list;
        if (const std::optional<QByteArray> text = readFile(dir, kViewsList)) {
            QJsonParseError bad;
            const QJsonDocument document = QJsonDocument::fromJson(*text, &bad);
            if (bad.error != QJsonParseError::NoError || !document.isArray())
                return {makeError(QStringLiteral("character_record"),
                                  QStringLiteral("The list of views of this character, %1, cannot be read.").arg(QDir(dir.path()).filePath(kViewsList)),
                                  QStringLiteral("Fix or delete that file."))};
            list = document.array();
        }
        bool replaced = false;
        for (QJsonValueRef item : list)
            if (item.toObject().value(QStringLiteral("id")).toString() == id) {
                item = entry;
                replaced = true;
            }
        if (!replaced)
            list.append(entry);
        return putFile(dir, kViewsList, writeJson(list));
    }
};

} // namespace

void addCharacterKernels(Kernels &kernels) {
    kernels.add("fugue/save-character", std::make_shared<SaveCharacterKernel>());
    kernels.add("fugue/load-character", std::make_shared<LoadCharacterKernel>());
    kernels.add("fugue/add-view", std::make_shared<AddViewKernel>());
}

} // namespace fugue::nodes
