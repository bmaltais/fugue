// The model library panel's model (workflow/model_browser.h, #444): the files by family with search, the Recommended mark, the
// templates that use each, the loader a file makes and the row it is let go on, as one undo step; nothing on the disk changes.

#include <QCryptographicHash>
#include <QDirIterator>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "engine/file_hashes.h"
#include "engine/host_models.h"
#include "nodes/builtin.h"
#include "commands/command_registry.h"
#include "workflow/model_browser.h"
#include "workflow/workflows.h"
#include "../engine/fake_http.h"

using namespace fugue;

namespace {

const QString kDiffusion = QStringLiteral("fugue/diffusion-model");
const QString kEncoder = QStringLiteral("fugue/text-encoder");
const QString kLora = QStringLiteral("fugue/lora");

QString write(const QString &path, const QByteArray &bytes = "weights") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() ? path : QString();
}

// A `gio` of the test's own first on the PATH (the real one is never run): it writes each call to calls.log, then answers as the files
// `<verb>.err` (what it prints to stderr), `<verb>.code` (its exit code) and `<verb>.sleep` (it does not end) say. `bin()` alone
// on the PATH is a computer without gio.
class StandInGio {
public:
    StandInGio() : m_old(qgetenv("PATH")) {
        const QString script = m_dir.filePath("bin/gio");
        QVERIFY2(!write(script, R"sh(#!/bin/sh
d=$(dirname "$0")/..
printf '%s LC_ALL=%s\n' "$*" "$LC_ALL" >> "$d/calls.log"
[ -f "$d/$1.sleep" ] && exec sleep "$(cat "$d/$1.sleep")"
[ -f "$d/$1.err" ] && cat "$d/$1.err" >&2
code=0
[ -f "$d/$1.code" ] && code=$(cat "$d/$1.code")
exit "$code"
)sh").isEmpty(), "the stand-in gio");
        QFile::setPermissions(script, QFile::permissions(script) | QFile::ExeOwner | QFile::ExeGroup | QFile::ExeOther);
        qputenv("PATH", (m_dir.filePath("bin") + ":/usr/bin:/bin").toUtf8());
    }
    ~StandInGio() { qputenv("PATH", m_old); }
    // `verb` ends with this code and, when `err` is not empty, this on stderr.
    void answer(const QString &verb, int code, const QString &err = {}) {
        write(m_dir.filePath(verb + ".code"), QByteArray::number(code));
        if (!err.isEmpty())
            write(m_dir.filePath(verb + ".err"), err.toUtf8() + '\n');
    }
    void hang(const QString &verb) { write(m_dir.filePath(verb + ".sleep"), "30"); }
    void forgetCalls() { QFile::remove(m_dir.filePath("calls.log")); }
    void withoutGio() { qputenv("PATH", m_dir.filePath("nowhere").toUtf8()); }
    QStringList calls() const {
        QFile log(m_dir.filePath("calls.log"));
        return log.open(QIODevice::ReadOnly) ? QString::fromUtf8(log.readAll()).split('\n', Qt::SkipEmptyParts) : QStringList{};
    }

private:
    QTemporaryDir m_dir;
    QByteArray m_old;
};

// The notices openFolderOverSftp gave until `done` says it is over (it says nothing when the folder opened).
QStringList noticesOf(const QUrl &folder, int limitMs, const std::function<bool()> &done) {
    QStringList notices;
    openFolderOverSftp(folder, limitMs, [&notices](const QString &failed) { notices << failed; });
    static_cast<void>(QTest::qWaitFor([&] { return done() || !notices.isEmpty(); }, 5000));
    QTest::qWait(30); // a second notice would be a bug
    return notices;
}

QString sha256(const QByteArray &bytes) {
    return QStringLiteral("sha256:") + QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

// A safetensors file whose header says Z-Image's shape, so its quantizations are one model.
QByteArray zImage() {
    const QByteArray header = R"({"cap_embedder.1.weight": {"dtype": "F16", "shape": [3840, 2560], "data_offsets": [0, 0]},
                                  "x_embedder.weight": {"dtype": "F16", "shape": [3840, 64], "data_offsets": [0, 0]}})";
    QByteArray file;
    for (int i = 0; i < 8; ++i)
        file.append(char((quint64(header.size()) >> (8 * i)) & 0xff));
    return file + header;
}

// Every file of a folder with its size and time: what a read-only panel leaves as it was.
QStringList snapshot(const QString &folder) {
    QStringList out;
    for (QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();) {
        it.next();
        out << it.filePath() + QString::number(it.fileInfo().size()) + it.fileInfo().lastModified().toString(Qt::ISODateWithMs);
    }
    out.sort();
    return out;
}

QStringList labels(const std::vector<BrowserRow> &rows) {
    QStringList out;
    for (const BrowserRow &row : rows)
        out << (row.group ? QStringLiteral("# ") : QString()) + row.label;
    return out;
}

struct Fixture {
    QTemporaryDir models, state;
    Registry registry;
    CanvasModel canvas{&registry};
    CommandRegistry commands;
    std::unique_ptr<Workflows> workflows;
    std::unique_ptr<ModelBrowser> browser;
    // The hosts (#848): their kept lists in a folder of their own, and a fake that answers for every one of them. Nothing reaches a
    // network, an ssh or a pod: whatever the instance's type, a host is asked through a plain helper at the fake.
    QTemporaryDir hostState;
    HostModelCache cache{hostState.filePath("lists")};
    QList<ProviderInstance> hosts;
    fugue::test::FakeHttpServer fake;
    QJsonArray fakeAnswers; // what the fake lists
    int asked = 0;          // times a host was asked
    bool gated = false;     // the fake keeps its answer until answer()

    Fixture() {
        nodes::addBuiltinNodeTypes(registry);
        const Result<Document> empty = Document::fromJson(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject()}}}});
        canvas.setDocument(empty.value());
        registerDefaultCommands(commands);
        WorkflowLocations locations;
        locations.recoveryDir = state.filePath("recovery");
        locations.trustPath = state.filePath("trust.json");
        locations.tabColorsPath = state.filePath("tab-colors.json");
        workflows = std::make_unique<Workflows>(&canvas, &registry, &commands, locations);
        browser = std::make_unique<ModelBrowser>(&registry, &canvas);
        browser->setLibrary(ModelLibrary({models.path()}, &registry));
        browser->setHashStore(state.filePath("hashes.json"));
        browser->setHosts([this] { return hosts; });
        browser->setHostCache(&cache);
        browser->setHostMake([this](const ProviderInstance &paired) { return reach(paired); });
        fake.listen();
        fake.on("POST", "/fugue/v1/models", [this](const fugue::test::HttpRequest &) {
            fugue::test::HttpResponse response{200, gated ? QByteArray() : reply()};
            response.stream = gated;
            return response;
        });
    }
    QByteArray reply() const { return QJsonDocument(QJsonObject{{"models", fakeAnswers}, {"hashing", 0}}).toJson(QJsonDocument::Compact); }
    void answer() {
        fake.push(reply());
        fake.endStreams();
    }
    // A host asked as the panel opened answers on the event loop: the cache and the fake outlive that answer.
    ~Fixture() {
        static_cast<void>(QTest::qWaitFor([this] {
            return std::all_of(hosts.begin(), hosts.end(), [this](const ProviderInstance &host) { return cache.cached(host).known(); });
        }, 3000));
        QTest::qWait(20);
    }
    Result<std::shared_ptr<Provider>> reach(const ProviderInstance &paired) {
        ++asked;
        ProviderInstance atTheFake = paired;
        atTheFake.type = QStringLiteral("fugue-helper");
        atTheFake.address = QString::fromLatin1(fake.origin());
        return createProvider(atTheFake);
    }
    // A host with this name, and files kept for it as its last answer.
    ProviderInstance addHost(const QString &name, const QJsonArray &files = {}, const QString &type = QStringLiteral("fugue-helper")) {
        ProviderInstance instance;
        instance.name = name;
        instance.type = type;
        instance.address = type == QLatin1String("ssh")      ? QStringLiteral("ssh://%1.example").arg(name)
                           : type == QLatin1String("runpod") ? QStringLiteral("ssh://root@%1.example:22").arg(name) // a ready pod is an ssh host
                                                             : QStringLiteral("http://%1.example:8787").arg(name);
        hosts.append(instance);
        if (!files.isEmpty())
            cache.record(instance, QJsonObject{{"models", files}, {"hashing", 0}});
        return instance;
    }
    static QJsonObject hostFile(const QString &name, qint64 size, const QString &sha = {}, const QString &root = {}) {
        QJsonObject file{{"name", name}, {"size", double(size)}, {"sha256", sha.isEmpty() ? QJsonValue() : QJsonValue(sha)}, {"folder", name.section('/', 0, 0)}};
        if (!root.isEmpty())
            file.insert("root", root); // the helper's model folder that holds it (a helper built before #848's follow-up says none)
        return file;
    }
    QStringList chipIds() const {
        QStringList out;
        for (const PlaceChip &chip : browser->places()->chips())
            out << chip.id;
        return out;
    }
    PlaceChip chip(const QString &id) const {
        for (const PlaceChip &chip : browser->places()->chips())
            if (chip.id == id)
                return chip;
        return {};
    }
    // The key of a file only a host has.
    QString remoteKey(const QString &type, const QString &name) const {
        for (const BrowserFile &each : browser->hostOnly())
            if (each.type == type && each.model.name == name)
                return each.key();
        return {};
    }
    QString at(const QString &name) const { return models.filePath(name); }
    QString key(const QString &type, const QString &name) const { return type + QLatin1Char('\n') + at(name); }
    bool read() {
        browser->setActive(true);
        return QTest::qWaitFor([this] { return browser->known() && !browser->scanning(); });
    }
    int steps() const { return canvas.undoStack()->count(); }
    QJsonObject value(const QString &node, const QString &input) const {
        return canvas.document().graph.nodes.value(node).inputs.value(input).toJson().toObject();
    }
    QString only() const {
        const QStringList ids = canvas.document().graph.nodes.keys();
        return ids.size() == 1 ? ids.first() : QString();
    }
    const BrowserFile *file(const QString &key) const {
        for (const BrowserFile &each : browser->files())
            if (each.key() == key)
                return &each;
        return nullptr;
    }
};

} // namespace

class TestModelBrowser : public QObject {
    Q_OBJECT

private slots:
    // --- the rows ---

    void theFilesAreByFamilyThenByKindWithTheirNamesWithoutTheExtension() {
        Fixture f;
        write(f.at("diffusion_models/flux-2-klein-9b-Q8_0.gguf"));
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"));
        write(f.at("vae/ae.safetensors"));
        write(f.at("vae/ae.gguf"));
        write(f.at("loras/style/detail.safetensors"));
        write(f.at("loras/notes.txt"));
        QVERIFY(f.read());
        QCOMPARE(labels(f.browser->rows()->rows()),
                 (QStringList{"# FLUX.2 Klein 9B", "flux-2-klein-9b-Q8_0", "# Z-Image", "z_image_turbo_bf16", "# VAE", "ae.gguf", "ae.safetensors",
                              "# LoRA", "style/detail"}));
        const std::vector<BrowserRow> &rows = f.browser->rows()->rows();
        QCOMPARE(rows[0].detail, QString("1 · 1 MB"));
        QCOMPARE(rows[1].detail, QString("Diffusion model · GGUF"));
        QCOMPARE(rows[1].size, QString("1 MB"));
        QCOMPARE(rows[8].detail, QString("safetensors")); // a kind's own group says the kind once
        QCOMPARE(f.browser->rows()->data(f.browser->rows()->index(1), BrowserRows::FullName).toString(), QString("flux-2-klein-9b-Q8_0.gguf"));
        QCOMPARE(f.browser->summary(), QString("5 files · 1 MB"));
    }

    void aSearchMatchesEveryWordAndOpensTheGroupsWithAMatch() {
        BrowserFile a, b;
        a.type = b.type = kDiffusion;
        a.kind = b.kind = "Diffusion model";
        a.fullName = "flux-2-klein-9b-Q8_0.gguf";
        a.title = "flux-2-klein-9b-Q8_0";
        a.family = "FLUX.2 Klein 9B";
        a.model.path = "/m/a";
        b.title = b.fullName = "other";
        b.family = "Wan 2.2";
        b.templates = {"Restore a photo"};
        b.model.path = "/m/b";
        const QList<BrowserFile> files{a, b};
        const QSet<QString> closed{"family:Wan 2.2", "family:FLUX.2 Klein 9B"};
        QCOMPARE(labels(browserRows(files, {}, closed)), (QStringList{"# FLUX.2 Klein 9B", "# Wan 2.2"}));
        QCOMPARE(labels(browserRows(files, "KLEIN .gguf", closed)), (QStringList{"# FLUX.2 Klein 9B", "flux-2-klein-9b-Q8_0"}));
        QCOMPARE(labels(browserRows(files, "restore", closed)), (QStringList{"# Wan 2.2", "other"})); // by the template that uses it
        QVERIFY(browserRows(files, "klein wan", closed).empty());
    }

    // A narrowed or opened list keeps the rows around the change, so the view keeps its place.
    void aChangeOfTheRowsTouchesOnlyWhatChanged() {
        Fixture f;
        for (const char *name : {"diffusion_models/flux-2-klein-9b.gguf", "diffusion_models/z_image.gguf", "vae/a.gguf"})
            write(f.at(name));
        QVERIFY(f.read());
        QSignalSpy reset(f.browser->rows(), &QAbstractItemModel::modelReset), removed(f.browser->rows(), &QAbstractItemModel::rowsRemoved),
            inserted(f.browser->rows(), &QAbstractItemModel::rowsInserted);
        f.browser->toggle("family:Z-Image");
        QCOMPARE(removed.size(), 1);
        QCOMPARE(removed.first().at(1).toInt(), 3); // the one file under it
        QCOMPARE(removed.first().at(2).toInt(), 3);
        QCOMPARE(inserted.size(), 0);
        f.browser->toggle("family:Z-Image");
        QCOMPARE(inserted.size(), 1);
        QCOMPARE(reset.size(), 0);
        QCOMPARE(labels(f.browser->rows()->rows()).size(), 6);
    }

    void theRecommendedFileIsMarkedWithWhy() {
        Fixture f;
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(f.at("diffusion_models/z_image_turbo_fp8.safetensors"), zImage());
        QVERIFY(f.read());
        QTRY_VERIFY(f.file(f.key(kDiffusion, "diffusion_models/z_image_turbo_bf16.safetensors"))->recommended);
        QVERIFY(!f.file(f.key(kDiffusion, "diffusion_models/z_image_turbo_fp8.safetensors"))->recommended);
        QVERIFY(!f.browser->details(f.key(kDiffusion, "diffusion_models/z_image_turbo_bf16.safetensors")).value("why").toString().isEmpty());
    }

    // The readiness rule: by hash when it is remembered, else by name; a file of the same weights stands in for a missing one.
    void eachFileSaysWhichTemplatesUseIt() {
        Fixture f;
        const QByteArray bytes = "renamed weights";
        const QString renamed = write(f.at("vae/renamed.safetensors"), bytes);
        write(f.at("vae/ae.safetensors"), "other bytes");
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        const QString store = f.state.filePath("hashes.json");
        {
            FileHashes hashes(store);
            QCOMPARE(hashes.hash(renamed), sha256(bytes));
            QVERIFY(hashes.save());
        }
        const auto handle = [](const QString &type, const QString &name, const QString &hash) {
            return QJsonObject{{"resource", type}, {"name", name}, {"hash", hash}};
        };
        f.browser->setHashStore(store);
        f.browser->setTemplates([=] {
            const QString unknown = "sha256:" + QString(64, QLatin1Char('9'));
            return QList<TemplateModels>{
                {"By hash", {handle("fugue/vae", "ae.safetensors", sha256(bytes))}},
                {"By name", {handle("fugue/vae", "ae.safetensors", unknown)}},
                {"Same weights", {handle(kDiffusion, "z_image_turbo_int8_convrot.safetensors", unknown)}},
                {"By hash too", {handle("fugue/vae", "ae.safetensors", sha256(bytes))}},
                {"Missing", {handle(kDiffusion, "nothing.safetensors", unknown)}}};
        });
        QVERIFY(f.read());
        QCOMPARE(f.file(f.key("fugue/vae", "vae/renamed.safetensors"))->templates, (QStringList{"By hash", "By hash too"}));
        QCOMPARE(f.file(f.key("fugue/vae", "vae/ae.safetensors"))->templates, QStringList{"By name"});
        const QString standIn = f.key(kDiffusion, "diffusion_models/z_image_turbo_bf16.safetensors");
        QTRY_COMPARE(f.file(standIn)->standsIn, QStringList{"Same weights"});
        QVERIFY(f.file(standIn)->templates.isEmpty());
    }

    void aFileNameIsShownWithItsControlAndDirectionCharactersTakenOut() {
        Fixture f;
        write(f.at(QStringLiteral("loras/<b>a\n%1b.safetensors").arg(QChar(0x202E))));
        QVERIFY(f.read());
        QCOMPARE(f.browser->files().size(), 1);
        QCOMPARE(f.browser->files().first().title, QString("<b>a  b"));
        QVERIFY(QFileInfo::exists(f.browser->files().first().model.path)); // the path itself is the file's
        QCOMPARE(f.browser->add(f.browser->files().first().key(), 0, 0), QString());
    }

    // --- the loader ---

    void aFileNamesTheNodeThatLoadsIt_data() {
        QTest::addColumn<QString>("type");
        QTest::addColumn<QString>("file");
        QTest::addColumn<QString>("node");
        QTest::addColumn<QString>("input");
        QTest::newRow("diffusion model") << kDiffusion << "flux.gguf" << "fugue/load-models" << "diffusion_model";
        QTest::newRow("high noise") << kDiffusion << "wan2.2_t2v_high_noise_14B.gguf" << "fugue/load-models" << "high_noise_diffusion_model";
        QTest::newRow("text encoder") << kEncoder << "t5xxl.gguf" << "fugue/load-models" << "text_encoder";
        QTest::newRow("clip-l") << kEncoder << "sd3/clip_l.safetensors" << "fugue/load-models" << "clip_l";
        QTest::newRow("clip vision") << "fugue/clip-vision" << "clip_vision_h.safetensors" << "fugue/load-models" << "clip_vision";
        QTest::newRow("vae") << "fugue/vae" << "ae.safetensors" << "fugue/load-models" << "vae";
        QTest::newRow("lora") << kLora << "detail.safetensors" << "fugue/apply-lora" << "lora";
        // A checkpoint alone does not complete Load Models (it needs a diffusion model): Apply LoRAs hands it on as it is.
        QTest::newRow("checkpoint") << "fugue/model" << "sdxl.safetensors" << "fugue/apply-loras" << "model";
        QTest::newRow("upscaler") << "fugue/upscale-model" << "4x.pth" << "fugue/load-upscale-model" << "model";
        QTest::newRow("companion") << "fugue/tokenizer" << "tokenizer.json" << "" << "";
    }
    void aFileNamesTheNodeThatLoadsIt() {
        QFETCH(QString, type);
        QFETCH(QString, file);
        QFETCH(QString, node);
        QFETCH(QString, input);
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        const std::optional<FileLoader> loader = loaderFor(registry, *PortType::parse(type), file);
        QCOMPARE(loader ? loader->nodeType : QString(), node);
        QCOMPARE(loader ? loader->input : QString(), input);
    }

    void aFileLetGoOnTheGraphIsALoaderSetToItInOneUndoStep() {
        Fixture f;
        const QByteArray bytes(3 * 1024 * 1024, 'w');
        const QString path = write(f.at("diffusion_models/flux-2-klein-9b-Q8_0.gguf"), bytes);
        QVERIFY(f.read());
        const QString key = f.key(kDiffusion, "diffusion_models/flux-2-klein-9b-Q8_0.gguf");
        QCOMPARE(f.browser->dropAt(key, 10, 20).value("does").toString(), QString("add"));
        QCOMPARE(f.browser->dropAt(key, 10, 20).value("text").toString(), QString("Add Load Models"));
        // Not hashed yet: the node is there at once, its row shows the reading, and the value joins the step that made it.
        QCOMPARE(f.browser->drop(key, 10, 20), QString());
        const QString node = f.only();
        QVERIFY(!node.isEmpty());
        QCOMPARE(f.steps(), 1);
        QVERIFY(f.canvas.widgets()->hashState(node, "diffusion_model").contains("progress"));
        const QJsonObject wanted{{"resource", kDiffusion}, {"name", "flux-2-klein-9b-Q8_0.gguf"}, {"hash", sha256(bytes)}};
        QSignalSpy edited(&f.canvas, &CanvasModel::edited);
        QTRY_COMPARE(f.value(node, "diffusion_model"), wanted);
        QVERIFY(edited.size() > 0); // the unsaved mark and the check follow
        QCOMPARE(f.steps(), 1);
        QCOMPARE(f.canvas.selectedIds(), QStringList{node});
        f.canvas.undo();
        QVERIFY(f.canvas.document().graph.nodes.isEmpty());
        f.canvas.redo();
        QCOMPARE(f.value(node, "diffusion_model"), wanted);

        // Hashed now: set with the node, one step.
        QCOMPARE(f.browser->drop(key, 900, 900), QString());
        QCOMPARE(f.steps(), 2);
        QCOMPARE(f.canvas.document().graph.nodes.size(), 2);
        QCOMPARE(f.value(f.canvas.selectedIds().value(0), "diffusion_model"), wanted);
        QVERIFY(QFileInfo(path).isFile());
    }

    // Edits made while the file is read, and an undo past the node, keep the value with the node's own step.
    void editsWhileTheFileIsReadDoNotLoseItsValue() {
        Fixture f;
        const QByteArray bytes(6 * 1024 * 1024, 'e');
        write(f.at("diffusion_models/big.gguf"), bytes);
        QVERIFY(f.read());
        QCOMPARE(f.browser->add(f.key(kDiffusion, "diffusion_models/big.gguf"), 0, 0), QString());
        const QString node = f.only();
        const QString note = f.canvas.addNode("fugue/text", 600, 0);
        f.canvas.undo(); // the text node
        f.canvas.undo(); // the loader
        QVERIFY(f.canvas.document().graph.nodes.isEmpty());
        f.canvas.redo();
        f.canvas.redo();
        QVERIFY(f.canvas.document().graph.nodes.contains(note));
        QTRY_COMPARE(f.value(node, "diffusion_model").value("hash").toString(), sha256(bytes));
        QCOMPARE(f.steps(), 2);
        f.canvas.undo();
        QCOMPARE(f.value(node, "diffusion_model").value("hash").toString(), sha256(bytes));
    }

    void aValueGivenWhileTheFileIsReadWins() {
        Fixture f;
        write(f.at("vae/a.safetensors"), QByteArray(6 * 1024 * 1024, 'a'));
        write(f.at("vae/b.safetensors"), "b");
        QVERIFY(f.read());
        QCOMPARE(f.browser->add(f.key("fugue/vae", "vae/a.safetensors"), 0, 0), QString());
        const QString node = f.only();
        QCOMPARE(f.browser->set(f.key("fugue/vae", "vae/b.safetensors"), node, "vae"), QString());
        QTRY_COMPARE(f.value(node, "vae").value("name").toString(), QString("b.safetensors"));
        QTRY_VERIFY(!FileHashes(FileHashes::defaultPath()).known(f.at("vae/a.safetensors")).isEmpty());
        QTest::qWait(50);
        QCOMPARE(f.value(node, "vae").value("name").toString(), QString("b.safetensors"));
    }

    // A file still being read when its tab is left is set when the tab is shown again, on that tab's node alone (two tabs of one
    // template have the same node ids), for a new node (in its own step) and for a row's pick.
    void aTabLeftWhileTheFileIsReadGetsItOnTheReturn() {
        Fixture f;
        const QByteArray big(6 * 1024 * 1024, 't'), other(6 * 1024 * 1024, 'u');
        write(f.at("diffusion_models/big.gguf"), big);
        write(f.at("vae/other.safetensors"), other);
        QVERIFY(f.read());
        const char *text = R"({"fugue": 1, "graph": {"nodes": {"load": {"type": "fugue/load-models", "version": "1.0.0"}}}})";
        QVERIFY(f.workflows->openText(QString::fromUtf8(text)));
        const int first = f.workflows->current();
        const int before = f.steps();
        QCOMPARE(f.browser->add(f.key(kDiffusion, "diffusion_models/big.gguf"), 900, 0), QString());
        const QString node = f.canvas.selectedIds().value(0);
        QCOMPARE(f.browser->set(f.key("fugue/vae", "vae/other.safetensors"), "load", "vae"), QString());
        QVERIFY(f.workflows->openText(QString::fromUtf8(text)));
        QVERIFY(f.workflows->current() != first);
        QTRY_VERIFY(!FileHashes(FileHashes::defaultPath()).known(f.at("diffusion_models/big.gguf")).isEmpty());
        QTRY_VERIFY(!FileHashes(FileHashes::defaultPath()).known(f.at("vae/other.safetensors")).isEmpty());
        QTest::qWait(50);
        QVERIFY(f.value("load", "vae").isEmpty()); // the other tab's own node
        f.workflows->setCurrent(first);
        QTRY_COMPARE(f.value(node, "diffusion_model").value("hash").toString(), sha256(big));
        QTRY_COMPARE(f.value("load", "vae").value("hash").toString(), sha256(other));
        QCOMPARE(f.steps(), before + 2); // the node with its file, and the row
        f.canvas.undo();
        f.canvas.undo();
        QVERIFY(!f.canvas.document().graph.nodes.contains(node));
        f.canvas.redo();
        QCOMPARE(f.value(node, "diffusion_model").value("hash").toString(), sha256(big));
    }

    // The loader grouped, or left for a level inside, while its file is read.
    void aLoaderGroupedWhileItsFileIsReadIsSetInTheGroup() {
        Fixture f;
        const QByteArray bytes(6 * 1024 * 1024, 'h');
        write(f.at("diffusion_models/h.gguf"), bytes);
        QVERIFY(f.read());
        const QString text = f.canvas.addNode("fugue/text", 900, 0);
        QCOMPARE(f.browser->add(f.key(kDiffusion, "diffusion_models/h.gguf"), 0, 0), QString());
        const QString node = f.canvas.selectedIds().value(0);
        f.canvas.select({text, node});
        const QString group = f.canvas.groups()->makeGroup();
        QVERIFY2(!group.isEmpty(), qPrintable(f.canvas.groups()->problem()));
        const int steps = f.steps();
        const auto inGroup = [&] {
            for (const GroupDefinition &definition : f.canvas.document().groups)
                if (definition.nodes.contains(node))
                    return definition.nodes.value(node).inputs.value("diffusion_model").toJson().toObject().value("hash").toString();
            return QString();
        };
        QTRY_COMPARE(inGroup(), sha256(bytes));
        QCOMPARE(f.steps(), steps);
        f.canvas.undo(); // the grouping
        QCOMPARE(f.value(node, "diffusion_model").value("hash").toString(), sha256(bytes));
        f.canvas.redo();
        QCOMPARE(inGroup(), sha256(bytes));
    }

    void aLoaderDeletedWhileItsFileIsReadIsSaid() {
        Fixture f;
        write(f.at("diffusion_models/d.gguf"), QByteArray(6 * 1024 * 1024, 'd'));
        QVERIFY(f.read());
        QCOMPARE(f.browser->add(f.key(kDiffusion, "diffusion_models/d.gguf"), 0, 0), QString());
        QSignalSpy said(f.canvas.widgets(), &WidgetEdit::notice);
        f.canvas.deleteSelection();
        QVERIFY(f.canvas.document().graph.nodes.isEmpty());
        QTRY_COMPARE(said.size(), 1);
        QCOMPARE(f.workflows->notice(), said.first().first().toString());
        f.canvas.undo();
        QVERIFY(!f.value(f.only(), "diffusion_model").isEmpty()); // brought back, it has its file
    }

    // Inside a group the node and its value are the definition's.
    void aFileAddedInsideAGroupIsSetThere() {
        Fixture f;
        const QByteArray bytes(2 * 1024 * 1024, 'g');
        write(f.at("diffusion_models/g.gguf"), bytes);
        QVERIFY(f.read());
        const QString a = f.canvas.addNode("fugue/text", 0, 0), b = f.canvas.addNode("fugue/text", 400, 0);
        f.canvas.select({a, b});
        const QString group = f.canvas.groups()->makeGroup();
        QVERIFY(f.canvas.groups()->enterGroup(group));
        const int before = f.steps();
        QCOMPARE(f.browser->add(f.key(kDiffusion, "diffusion_models/g.gguf"), 0, 400), QString());
        const QString node = f.canvas.selectedIds().value(0);
        const auto held = [&] {
            return f.canvas.scopeDocument().graph.nodes.value(node).inputs.value("diffusion_model").toJson().toObject().value("hash").toString();
        };
        QTRY_COMPARE(held(), sha256(bytes));
        QCOMPARE(f.steps(), before + 1);
        f.canvas.undo();
        QVERIFY(!f.canvas.scopeDocument().graph.nodes.contains(node));
        f.canvas.redo();
        QCOMPARE(held(), sha256(bytes));
    }

    // --- a node's row ---

    void aFileLetGoOnAModelRowSetsItOrSaysWhyNot() {
        Fixture f;
        write(f.at("text_encoders/clip_l.safetensors"));
        write(f.at("text_encoders/t5xxl.safetensors"));
        write(f.at("loras/detail.safetensors"));
        QVERIFY(f.read());
        const QString node = f.canvas.addNode("fugue/load-models", 0, 0);
        const QString other = f.canvas.addNode("fugue/text", 2000, 0);
        const int before = f.steps();
        const QString t5 = f.key(kEncoder, "text_encoders/t5xxl.safetensors"), clip = f.key(kEncoder, "text_encoders/clip_l.safetensors"),
                      lora = f.key(kLora, "loras/detail.safetensors");
        const QPointF row = f.canvas.inputRowRect(node, "text_encoder").center();
        QCOMPARE(f.browser->dropAt(t5, row.x(), row.y()).value("text").toString(), QString("Set Text encoder on Load Models"));
        QCOMPARE(f.browser->drop(t5, row.x(), row.y()), QString());
        QTRY_COMPARE(f.value(node, "text_encoder").value("name").toString(), QString("t5xxl.safetensors"));
        QCOMPARE(f.steps(), before + 1);
        QCOMPARE(f.canvas.document().graph.nodes.size(), 2);

        // Another kind: refused, with the reason, and nothing changes.
        QCOMPARE(f.browser->dropAt(lora, row.x(), row.y()).value("does").toString(), QString("refuse"));
        QCOMPARE(f.browser->drop(lora, row.x(), row.y()),
                 QString("Text encoder takes Text encoder files, and detail is not one (LoRA)."));
        // The node's title bar: the row the file is for.
        QCOMPARE(f.browser->dropAt(clip, 5, 5).value("text").toString(), QString("Set CLIP-L on Load Models"));
        QCOMPARE(f.browser->drop(lora, 5, 5), QString("Load Models has no row for LoRA files."));
        const QPointF text = QPointF(2005, 5);
        QCOMPARE(f.browser->dropAt(clip, text.x(), text.y()).value("does").toString(), QString("refuse"));
        QCOMPARE(f.steps(), before + 1);

        // The keys' way: the rows of the selected node.
        f.canvas.select({node});
        const QVariantList targets = f.browser->targets(clip);
        QCOMPARE(targets.size(), 3);
        QCOMPARE(targets.at(0).toMap().value("text").toString(), QString("Set Text encoder on Load Models"));
        QVERIFY(f.browser->targets(lora).isEmpty());
        f.canvas.select({other});
        QVERIFY(f.browser->targets(clip).isEmpty());
    }

    void aLinkedRowIsRefused() {
        Fixture f;
        write(f.at("checkpoints/sdxl.safetensors"));
        QVERIFY(f.read());
        const QString from = f.canvas.addNode("fugue/load-models", 0, 0), to = f.canvas.addNode("fugue/apply-loras", 800, 0);
        f.canvas.connectPorts(from, "model", to, "model");
        const QString key = f.key("fugue/model", "checkpoints/sdxl.safetensors");
        QCOMPARE(f.browser->set(key, to, "model"), QString("Model is linked; take the link out to pick a model."));
    }

    // What the picker allows, the panel does too.
    void aFileTheEngineCannotLoadIsTakenWithAWarningWhereverItIsPut() {
        Fixture f;
        // A Nunchaku (SVDQuant) file: stable-diffusion.cpp cannot load it.
        const QByteArray header = R"({"blocks.0.attn.qweight": {"dtype": "F16", "shape": [16, 16], "data_offsets": [0, 0]},
                                      "blocks.0.attn.proj_down": {"dtype": "F16", "shape": [16, 16], "data_offsets": [0, 0]}})";
        QByteArray bytes;
        for (int i = 0; i < 8; ++i)
            bytes.append(char((quint64(header.size()) >> (8 * i)) & 0xff));
        const QString path = write(f.at("diffusion_models/flux1-svdq.safetensors"), bytes + header);
        const std::optional<ModelShape> shape = ModelShapes::shared().of(path); // as a picker read it before
        QVERIFY(shape && !shape->unloadable.isEmpty());
        QVERIFY(f.read());
        const QString key = f.key(kDiffusion, "diffusion_models/flux1-svdq.safetensors");
        QTRY_VERIFY(f.browser->details(key).value("note").toString().contains(shape->unloadable));
        const QString node = f.canvas.addNode("fugue/load-models", 0, 0);
        const QPointF row = f.canvas.inputRowRect(node, "diffusion_model").center();
        QCOMPARE(f.browser->dropAt(key, row.x(), row.y()).value("does").toString(), QString("set"));
        QVERIFY(f.browser->dropAt(key, row.x(), row.y()).value("text").toString().contains(shape->unloadable));
        QVERIFY(f.browser->drop(key, row.x(), row.y()).contains(shape->unloadable)); // set, and said
        QTRY_COMPARE(f.value(node, "diffusion_model").value("name").toString(), QString("flux1-svdq.safetensors"));
        QVERIFY(f.browser->add(key, 900, 0).contains(shape->unloadable));
        QCOMPARE(f.canvas.document().graph.nodes.size(), 2);
        f.canvas.select({node});
        QVERIFY(!f.browser->targets(key).isEmpty());
    }

    void aHeadingIsNotClosedBehindASearch() {
        Fixture f;
        write(f.at("vae/a.safetensors"));
        QVERIFY(f.read());
        f.browser->setQuery("a");
        f.browser->toggle("kind:fugue/vae");
        f.browser->setQuery("");
        QCOMPARE(labels(f.browser->rows()->rows()), (QStringList{"# VAE", "a"}));
    }

    void aLoaderThatCannotBeMadeIsSaid() {
        Fixture f;
        write(f.at("vae/a.safetensors"));
        QVERIFY(f.read());
        Registry none; // the canvas's types went (a pack removed) since the row was made
        CanvasModel canvas(&none);
        ModelBrowser browser(&f.registry, &canvas);
        browser.setLibrary(ModelLibrary({f.models.path()}, &f.registry));
        browser.setActive(true);
        QTRY_VERIFY(browser.known());
        QVERIFY(!browser.add(f.key("fugue/vae", "vae/a.safetensors"), 0, 0).isEmpty());
        QVERIFY(canvas.document().graph.nodes.isEmpty());
        QCOMPARE(canvas.undoStack()->count(), 0);
    }

    void aFileGoneSinceTheReadIsSaidAndNothingIsMade() {
        Fixture f;
        const QString path = write(f.at("vae/a.safetensors"));
        QVERIFY(f.read());
        QVERIFY(QFile::remove(path));
        QCOMPARE(f.browser->add(f.key("fugue/vae", "vae/a.safetensors"), 0, 0), QString("a is not there any more."));
        QCOMPARE(f.steps(), 0);
        f.browser->refresh();
        QTRY_COMPARE(f.browser->emptyText(), QString("No model files found in the model folders."));
        QCOMPARE(f.browser->add(f.key("fugue/vae", "vae/a.safetensors"), 0, 0), QString("This file is not in the model library any more."));
    }

    // The panel reads: it never writes, moves or deletes a model file, whatever is done with one.
    // --- where a model is (#848) ---

    // The models only a host has are rows, and a local row says where else it is and how that was told.
    void theModelsOfHostsAreRowsAndTheLocalOnesSayWhereTheyAre() {
        Fixture f;
        const QString hash = QString(64, 'a');
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(f.at("diffusion_models/flux-2-klein-9b-Q8_0.gguf"));
        write(f.at("vae/ae.safetensors"));
        const qint64 zSize = zImage().size();
        f.addHost("gx10", QJsonArray{Fixture::hostFile("diffusion_models/z_image_turbo_bf16.safetensors", zSize),      // by name
                                      Fixture::hostFile("diffusion_models/flux-2-klein-9b-Q8_0.gguf", 999),            // another size: another file
                                      Fixture::hostFile("diffusion_models/only-there.gguf", 50, hash),                  // only there
                                      Fixture::hostFile("vae/ae.safetensors", 7)});                                      // by name, same size
        QVERIFY(f.read());
        QCOMPARE(f.chipIds(), (QStringList{"", "computer", "host:gx10"}));
        const QString z = f.key(kDiffusion, "diffusion_models/z_image_turbo_bf16.safetensors");
        QCOMPARE(f.browser->details(z).value("on").toString(), QString("On: this computer, gx10 (by name)"));
        QVERIFY(f.browser->details(z).value("matched").toString().contains("Nothing was hashed"));
        QCOMPARE(f.browser->details(f.key("fugue/vae", "vae/ae.safetensors")).value("on").toString(), QString("On: this computer, gx10 (by name)"));
        // The klein file there is another file of the name: this one is only here, and the host's is a row of its own.
        QCOMPARE(f.browser->details(f.key(kDiffusion, "diffusion_models/flux-2-klein-9b-Q8_0.gguf")).value("on").toString(), QString("On: this computer"));
        QCOMPARE(f.browser->hostOnly().size(), 2);
        const QString only = f.remoteKey(kDiffusion, "only-there.gguf");
        QVERIFY(!only.isEmpty());
        const QVariantMap theirs = f.browser->details(only);
        QCOMPARE(theirs.value("local").toBool(), false);
        QCOMPARE(theirs.value("on").toString(), QString("On: gx10"));
        QCOMPARE(theirs.value("notHere").toString(), QString("Not on this computer, so no loader can take it."));
        QCOMPARE(theirs.value("path").toString(), QString());
        QVERIFY(theirs.value("folder").toString().startsWith("Fugue does not know how to reach gx10 by ssh")); // why Open folder is off
        QCOMPARE(theirs.value("loader").toString(), QString());
        QVERIFY(!theirs.value("size").toString().isEmpty());
        // The rows: the host's model is in its family's group (or its kind's) after the local ones, with the place on its row.
        QVERIFY(f.browser->indexOf(only) > 0);
        const std::vector<BrowserRow> &rows = f.browser->rows()->rows();
        const BrowserRow &row = rows[size_t(f.browser->indexOf(only))];
        QVERIFY(!row.local);
        const QString where = f.browser->rows()->data(f.browser->rows()->index(f.browser->indexOf(only)), BrowserRows::Where).toString();
        QCOMPARE(where, QString("Not on this computer, so no loader can take it.\nOn: gx10"));
        QVERIFY(!f.browser->rows()->data(f.browser->rows()->index(f.browser->indexOf(only)), BrowserRows::Local).toBool());
        QVERIFY(f.browser->rows()->data(f.browser->rows()->index(f.browser->indexOf(z)), BrowserRows::Local).toBool());
        QVERIFY(f.browser->summary().contains("2 only on hosts"));
    }

    // A model no file here is cannot be put in a loader: nothing is added, set or dropped, and it says why.
    void aModelOnlyOnAHostTakesNoLoader() {
        Fixture f;
        write(f.at("vae/ae.safetensors"));
        f.addHost("gx10", QJsonArray{Fixture::hostFile("diffusion_models/only-there.gguf", 50)});
        QVERIFY(f.read());
        const QString only = f.remoteKey(kDiffusion, "only-there.gguf");
        QVERIFY(!only.isEmpty());
        const QString why = f.browser->add(only, 10, 10);
        QCOMPARE(why, QString("Not on this computer, so no loader can take it. On: gx10"));
        QVERIFY(f.canvas.document().graph.nodes.isEmpty());
        QCOMPARE(f.steps(), 0);
        QCOMPARE(f.browser->dropAt(only, 10, 10).value("does").toString(), QString("refuse"));
        QCOMPARE(f.browser->drop(only, 10, 10), f.browser->dropAt(only, 10, 10).value("text").toString());
        QVERIFY(f.canvas.document().graph.nodes.isEmpty());
        const QString node = f.canvas.addNode("fugue/load-models", 0, 0);
        f.canvas.select({node});
        QVERIFY(f.browser->targets(only).isEmpty());
        QVERIFY(f.browser->set(only, node, "diffusion_model").contains("Not on this computer"));
        QVERIFY(f.value(node, "diffusion_model").isEmpty());
        // The local file beside it still takes one.
        QVERIFY(f.browser->targets(f.key("fugue/vae", "vae/ae.safetensors")).size() >= 1);
    }

    // Open folder on a host's file: where Fugue knows how to reach the host by ssh (an SSH host, a `fugue pair` entry, a hand-made entry's
    // "ssh") and the helper says which of its folders holds the file, the folder opens over sftp; else it says what is missing and
    // opens nothing.
    void aHostsFileOpensItsFolderOverSftpOrSaysWhatIsMissing() {
        Fixture f;
        QList<QUrl> opened;
        f.browser->setOpenHostFolder([&opened](const QUrl &url) { opened << url; });
        f.browser->follow(f.workflows.get());
        const auto host = [&f](const QString &name, const QString &file, const QString &root, const QString &type, const QJsonObject &settings) {
            f.addHost(name, QJsonArray{Fixture::hostFile(file, 50, {}, root)}, type);
            f.hosts.last().settings = settings;
        };
        host("gx10", "diffusion_models/sub/by-hand.gguf", "/home/b/fugue-cache", "fugue-helper", {{"ssh", "gx10-f5f4"}});
        host("paired", "vae/paired.safetensors", "/srv/models", "fugue-helper", {{"managed", QJsonObject{{"by", "fugue pair"}, {"host", "me@paired.lan"}}}});
        host("box", "loras/box.safetensors", "/m", "ssh", {});
        host("hopped", "loras/hopped.safetensors", "/m", "ssh", {{"jump", "hop"}});
        host("plain", "loras/plain.safetensors", "/m", "fugue-helper", {});
        host("hostile", "loras/hostile.safetensors", "/m", "fugue-helper", {{"ssh", "-oProxyCommand=touch x"}});
        host("old", "loras/old.safetensors", {}, "fugue-helper", {{"ssh", "old"}});
        host("stepping", "loras/stepping.safetensors", "/m/../etc", "fugue-helper", {{"ssh", "stepping"}});
        host("pod", "loras/pod.safetensors", "/workspace/models", "runpod", {});
        QVERIFY(f.read());
        const auto folder = [&f](const QString &type, const QString &name) {
            const QVariantMap details = f.browser->details(f.remoteKey(type, name));
            return std::pair{details.value("hostFolder").toString(), details.value("noFolder").toString()};
        };
        QCOMPARE(folder(kDiffusion, "sub/by-hand.gguf"), std::pair(QString("sftp://gx10-f5f4/home/b/fugue-cache/diffusion_models/sub"), QString()));
        QCOMPARE(folder("fugue/vae", "paired.safetensors"), std::pair(QString("sftp://me@paired.lan/srv/models/vae"), QString()));
        QCOMPARE(folder(kLora, "box.safetensors"), std::pair(QString("sftp://box.example/m/loras"), QString()));
        const QString noSsh = QStringLiteral("Fugue does not know how to reach %1 by ssh: add an \"ssh\" field, the host as ssh names it, to its entry in providers.json.");
        const QString noRoot = QStringLiteral("The helper on %1 does not say which of its folders holds this file: update it.");
        const QString refused = QStringLiteral("The helper on %1 gave a folder that Fugue refused (not an absolute path, or one that steps out of itself).");
        QCOMPARE(folder(kLora, "hopped.safetensors"), std::pair(QString(), QString("Fugue reaches hopped through a jump host, which the file manager cannot use.")));
        QCOMPARE(folder(kLora, "plain.safetensors"), std::pair(QString(), noSsh.arg("plain")));
        QCOMPARE(folder(kLora, "hostile.safetensors"), std::pair(QString(), noSsh.arg("hostile")));
        QCOMPARE(folder(kLora, "old.safetensors"), std::pair(QString(), noRoot.arg("old")));
        QCOMPARE(folder(kLora, "stepping.safetensors"), std::pair(QString(), refused.arg("stepping")));
        QCOMPARE(folder(kLora, "pod.safetensors"), std::pair(QString(), QString("pod is a RunPod pod: its folders cannot be opened from here.")));
        // The details' folder line is the address, or why there is none.
        QCOMPARE(f.browser->details(f.remoteKey(kLora, "box.safetensors")).value("folder").toString(), QString("sftp://box.example/m/loras"));
        QCOMPARE(f.browser->details(f.remoteKey(kLora, "plain.safetensors")).value("folder").toString(), noSsh.arg("plain"));
        // Opening: the address goes to the file manager; where there is none, nothing opens and the notice says why.
        f.browser->openHostFolder(f.remoteKey(kDiffusion, "sub/by-hand.gguf"));
        QCOMPARE(opened, QList<QUrl>{QUrl("sftp://gx10-f5f4/home/b/fugue-cache/diffusion_models/sub")});
        f.browser->openHostFolder(f.remoteKey(kLora, "plain.safetensors"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(f.workflows->notice(), noSsh.arg("plain"));
    }

    // The folder of a file that several hosts hold opens on one that can open it, not on whichever copy names the row.
    void aFileSeveralHostsHoldOpensOnAHostThatCanOpenIt() {
        Fixture f;
        QList<QUrl> opened;
        f.browser->setOpenHostFolder([&opened](const QUrl &url) { opened << url; });
        f.browser->follow(f.workflows.get());
        const auto host = [&f](const QString &name, const QString &root, const QJsonObject &settings) {
            f.addHost(name, QJsonArray{Fixture::hostFile("loras/shared.safetensors", 50, {}, root)});
            f.hosts.last().settings = settings;
        };
        host("a-unreached", "/m", {});                                      // first by name, so it names the row, and Fugue cannot reach it
        host("b-no-root", {}, {{"ssh", "b"}});                              // reachable, but its helper does not say its folder
        host("c-reached", "/srv/models", {{"ssh", "c-ssh"}});
        host("d-also", "/other", {{"ssh", "d-ssh"}});
        QVERIFY(f.read());
        const QString key = f.remoteKey(kLora, "shared.safetensors");
        QVERIFY(!key.isEmpty());
        QCOMPARE(f.browser->details(key).value("hostFolder").toString(), QString("sftp://c-ssh/srv/models/loras"));
        f.browser->openHostFolder(key);
        QCOMPARE(opened, QList<QUrl>{QUrl("sftp://c-ssh/srv/models/loras")});
    }

    // With none able to open it, the notice is the why of the first (the host that names the row).
    void aFileNoHostCanOpenSaysWhyOfTheFirst() {
        Fixture f;
        f.browser->setOpenHostFolder([](const QUrl &) { QFAIL("nothing opens"); });
        f.browser->follow(f.workflows.get());
        f.addHost("a-plain", QJsonArray{Fixture::hostFile("loras/shared.safetensors", 50, {}, "/m")});
        f.addHost("b-hopped", QJsonArray{Fixture::hostFile("loras/shared.safetensors", 50, {}, "/m")}, "ssh");
        f.hosts.last().settings = {{"jump", "hop"}};
        QVERIFY(f.read());
        const QString key = f.remoteKey(kLora, "shared.safetensors");
        const QString why = QStringLiteral("Fugue does not know how to reach a-plain by ssh: add an \"ssh\" field, the host as ssh names it, to its entry in providers.json.");
        QCOMPARE(f.browser->details(key).value("noFolder").toString(), why);
        f.browser->openHostFolder(key);
        QCOMPARE(f.workflows->notice(), why);
    }

    // Without gio, an sftp:// address would go to the web browser: the row is off and says gio is missing.
    void withoutGioOpenFolderIsOffAndSaysSo() {
        StandInGio gio;
        gio.withoutGio();
        Fixture f;
        f.browser->follow(f.workflows.get());
        f.addHost("gx10", QJsonArray{Fixture::hostFile("loras/there.safetensors", 50, {}, "/m")});
        f.hosts.last().settings = {{"ssh", "gx10-f5f4"}};
        QVERIFY(f.read());
        const QString key = f.remoteKey(kLora, "there.safetensors");
        const QVariantMap details = f.browser->details(key);
        QCOMPARE(details.value("hostFolder").toString(), QString());
        QCOMPARE(details.value("noFolder").toString(),
                 QString("Opening a folder on gx10 needs gio (the glib2 package), which this computer does not have."));
        f.browser->openHostFolder(key);
        QCOMPARE(f.workflows->notice(), details.value("noFolder").toString());
    }

    // The real argv: `gio mount` of the host, then `gio open` of the folder, the address encoded, whatever the mount said (a host that is
    // mounted fails the mount in the desktop's own language).
    void theFolderOpensThroughGioMountThenOpenWhateverTheMountSaid() {
        StandInGio gio;
        const QUrl folder = QUrl::fromEncoded("sftp://me@gx10-f5f4/home/b/models/a%20b/%C3%A9t%C3%A9");
        QCOMPARE(folder.path(), QString("/home/b/models/a b/été"));
        // Mounted well.
        QCOMPARE(noticesOf(folder, 5000, [&] { return gio.calls().size() == 2; }), QStringList{});
        QCOMPARE(gio.calls(), (QStringList{"mount sftp://me@gx10-f5f4/ LC_ALL=C",
                                           "open sftp://me@gx10-f5f4/home/b/models/a%20b/%C3%A9t%C3%A9 LC_ALL=C"}));
        // Already mounted, said in French: the open runs all the same, and nothing is said.
        gio.forgetCalls();
        gio.answer("mount", 2, "gio: sftp://me@gx10-f5f4/: L'emplacement est déjà monté");
        QCOMPARE(noticesOf(folder, 5000, [&] { return gio.calls().size() == 2; }), QStringList{});
        QCOMPARE(gio.calls().value(1).left(4), QString("open"));
    }

    // What is said when it does not open: gio's own words if the open fails, a question to answer in a terminal when ssh could not log in,
    // and no wait past the limit.
    void whenTheFolderDoesNotOpenTheNoticeSaysWhy() {
        StandInGio gio;
        const QUrl folder("sftp://me@gx10-f5f4/m/loras");
        // The open fails after a mount that worked: gio's words.
        gio.answer("open", 1, "gio: sftp://me@gx10-f5f4/m/loras: No application is registered as handling this file");
        QCOMPARE(noticesOf(folder, 5000, [] { return false; }),
                 QStringList{"sftp://me@gx10-f5f4/m/loras could not be opened: gio: sftp://me@gx10-f5f4/m/loras: No application is registered as handling this file"});
        // ssh refused the host key, or wants a password: run ssh once in a terminal (the open fails too, nothing is mounted).
        const QString ask = QStringLiteral("ssh needs an answer that Fugue cannot give (a host key to accept, or a password). Run ssh me@gx10-f5f4 once in a terminal, then open the folder again.");
        gio.answer("mount", 1, "gio: sftp://me@gx10-f5f4/: Failed to mount Unix Filesystem: Host key verification failed.");
        QCOMPARE(noticesOf(folder, 5000, [] { return false; }), QStringList{ask});
        gio.answer("mount", 1, "gio: sftp://me@gx10-f5f4/: Failed to mount Unix Filesystem: Permission denied (publickey,password).");
        QCOMPARE(noticesOf(folder, 5000, [] { return false; }), QStringList{ask});
        // Some other mount failure, and the open fails: both say what happened.
        gio.answer("mount", 1, "gio: sftp://me@gx10-f5f4/: Failed to mount Unix Filesystem: Could not resolve hostname gx10-f5f4");
        QCOMPARE(noticesOf(folder, 5000, [] { return false; }),
                 QStringList{"sftp://me@gx10-f5f4/m/loras could not be opened: gio: sftp://me@gx10-f5f4/m/loras: No application is registered as handling this file "
                                  "(mounting it said: gio: sftp://me@gx10-f5f4/: Failed to mount Unix Filesystem: Could not resolve hostname gx10-f5f4)"});
    }

    void aMountThatDoesNotAnswerIsStoppedAndSaid() {
        StandInGio gio;
        gio.hang("mount");
        QElapsedTimer waited;
        waited.start();
        const QStringList notices = noticesOf(QUrl("sftp://gx10-f5f4/m/loras"), 400, [] { return false; });
        QCOMPARE(notices, QStringList{"sftp://gx10-f5f4/m/loras did not answer in time, so its folder was not opened."});
        QVERIFY2(waited.elapsed() < 4000, "stopped at its limit, not at the end of the sleep");
        QCOMPARE(gio.calls().size(), 1); // no open after it
    }

    // The chips: All, This computer and each host with files, counted; one at a time; they combine with the search and the families.
    void theChipsFilterByPlaceAndCombineWithTheSearchAndTheFamilies() {
        Fixture f;
        write(f.at("diffusion_models/flux-2-klein-9b-Q8_0.gguf"));
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(f.at("vae/ae.safetensors"));
        f.addHost("gx10", QJsonArray{Fixture::hostFile("diffusion_models/z_image_turbo_bf16.safetensors", zImage().size()),
                                      Fixture::hostFile("diffusion_models/wan-2.2-only.gguf", 9), Fixture::hostFile("vae/other.safetensors", 3)});
        f.addHost("pod", QJsonArray{Fixture::hostFile("vae/other.safetensors", 3)}, "runpod");
        f.addHost("empty", QJsonArray{}); // no files: no chip
        QVERIFY(f.read());
        QCOMPARE(f.chipIds(), (QStringList{"", "computer", "host:gx10", "host:pod"}));
        QCOMPARE(f.chip("").count, 5);
        QCOMPARE(f.chip("computer").count, 3);
        QCOMPARE(f.chip("host:gx10").count, 3);
        QCOMPARE(f.chip("host:pod").count, 1);
        QCOMPARE(f.chip("host:gx10").label, QString("gx10"));

        const auto fileLabels = [&] {
            QStringList out;
            for (const BrowserRow &row : f.browser->rows()->rows())
                if (!row.group)
                    out << row.label;
            return out;
        };
        QCOMPARE(fileLabels().size(), 5);
        f.browser->setPlace("computer");
        QCOMPARE(fileLabels(), (QStringList{"flux-2-klein-9b-Q8_0", "z_image_turbo_bf16", "ae"}));
        QVERIFY(!f.browser->summary().contains("only on hosts")); // the summary is about this place
        f.browser->setPlace("host:gx10");
        QCOMPARE(fileLabels().size(), 3);
        QVERIFY(fileLabels().contains("wan-2.2-only"));
        QVERIFY(fileLabels().contains("z_image_turbo_bf16"));
        QVERIFY(fileLabels().contains("other"));
        QVERIFY(f.browser->summary().startsWith("3 files"));
        f.browser->setPlace("host:pod");
        QCOMPARE(fileLabels(), (QStringList{"other"})); // the one file, on two hosts, is one row
        // With the search: both narrow.
        f.browser->setPlace("host:gx10");
        f.browser->setQuery("z_image");
        QCOMPARE(fileLabels(), (QStringList{"z_image_turbo_bf16"}));
        f.browser->setQuery("klein");
        QVERIFY(fileLabels().isEmpty());
        QCOMPARE(f.browser->emptyText(), QString("No model matches “klein”."));
        f.browser->setQuery({});
        // With the families: a closed family stays closed under a chip, and the group counts are the chip's.
        f.browser->toggle("family:Z-Image");
        const std::vector<BrowserRow> &rows = f.browser->rows()->rows();
        const auto z = std::find_if(rows.begin(), rows.end(), [](const BrowserRow &row) { return row.key == "family:Z-Image"; });
        QVERIFY(z != rows.end());
        QVERIFY(!z->open);
        QCOMPARE(z->detail.left(1), QString("1"));
        f.browser->setPlace({});
        QCOMPARE(f.browser->place(), QString());
    }

    // With no host that has files the panel is as it was: no chips, no host row, no place line.
    void withNoHostFilesThereAreNoChipsAndTheListIsAsItWas() {
        Fixture f;
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(f.at("vae/ae.safetensors"));
        QVERIFY(f.read());
        const QStringList before = labels(f.browser->rows()->rows());
        QVERIFY(f.browser->places()->chips().isEmpty());
        QCOMPARE(f.browser->summary(), QString("2 files · 1 MB"));
        QVERIFY(f.browser->details(f.key("fugue/vae", "vae/ae.safetensors")).value("on").toString().isEmpty());
        // A host with nothing, or a helper too old to list, adds nothing either; a choice made earlier does not hide the files.
        f.browser->setPlace("host:gx10"); // there is no such chip
        QCOMPARE(f.browser->place(), QString());
        f.addHost("gx10", QJsonArray{});
        f.browser->refresh();
        QTRY_VERIFY(!f.browser->scanning());
        QCOMPARE(labels(f.browser->rows()->rows()), before);
        QVERIFY(f.browser->places()->chips().isEmpty());
        QVERIFY(f.browser->hostOnly().isEmpty());
        QCOMPARE(f.browser->summary(), QString("2 files · 1 MB"));
    }

    // Two panels show the browser (the full window's and the PhotoCraft panel's Model library window, #847): one closing leaves the other's list
    // read again when the folders change; the last one closing stops that.
    void aPanelClosingLeavesTheBrowserOpenForTheOther() {
        Fixture f;
        write(f.at("vae/ae.safetensors"));
        QObject full, photoCraft;
        f.browser->setActive(true, &full);
        f.browser->setActive(true, &photoCraft);
        QTRY_VERIFY(f.browser->known() && !f.browser->scanning());
        f.browser->setActive(false, &full);
        write(f.at("vae/other.safetensors"));
        f.browser->changed();
        QTRY_COMPARE(f.browser->files().size(), 2);
        f.browser->setActive(false, &photoCraft);
        write(f.at("vae/third.safetensors"));
        f.browser->changed();
        QTest::qWait(400); // past the 300 ms a burst of changes waits
        QVERIFY(!f.browser->scanning());
        QCOMPARE(f.browser->files().size(), 2);
    }

    // The choice is kept for the session: the panel closed and opened again has it; a host gone from the providers takes it with it.
    void theChoiceOfPlaceIsKeptForTheSession() {
        Fixture f;
        write(f.at("vae/ae.safetensors"));
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/other.safetensors", 3)});
        QVERIFY(f.read());
        f.browser->setPlace("host:gx10");
        f.browser->setActive(false);
        QTest::qWait(50);
        QVERIFY(f.read());
        QCOMPARE(f.browser->place(), QString("host:gx10"));
        QCOMPARE(f.browser->rows()->rowCount(), 2); // the kind's heading and the host's file
        f.hosts.clear();
        f.browser->refresh();
        QTRY_VERIFY(f.browser->places()->chips().isEmpty());
        QTRY_COMPARE(f.browser->rows()->rowCount(), 2); // every file again, no chips row to say a filter is on
        QCOMPARE(f.browser->place(), QString()); // the last host took the choice with it
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/other.safetensors", 3)});
        f.browser->refresh();
        QTRY_COMPARE(f.browser->places()->chips().size(), 3);
        QCOMPARE(f.browser->place(), QString());
        QCOMPARE(f.browser->rows()->rowCount(), 3);
    }

    // A host that cannot be reached keeps its last list, dimmed and dated; the panel never waits for it.
    void aHostThatFailsKeepsItsLastListDimmedAndDated() {
        Fixture f;
        write(f.at("vae/ae.safetensors"));
        const ProviderInstance gx10 = f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/ae.safetensors", 7), Fixture::hostFile("vae/other.safetensors", 3)});
        // Ask it with the fake down: the failure is kept with the last list.
        f.fake.close();
        bool answered = false;
        f.cache.refresh(gx10, false, {}, [&answered](const HostModelList &list) { answered = !list.error.isEmpty(); },
                        [&f](const ProviderInstance &paired) { return f.reach(paired); });
        QTRY_VERIFY_WITH_TIMEOUT(answered, 5000);
        QVERIFY(f.read());
        const PlaceChip chip = f.chip("host:gx10");
        QVERIFY(chip.off);
        QCOMPARE(chip.count, 2);
        QVERIFY(chip.why.contains("offline"));
        f.browser->setPlace("host:gx10");
        QVERIFY2(f.browser->summary().endsWith("offline"), qPrintable(f.browser->summary()));
        f.browser->setPlace({});
        const QString other = f.remoteKey("fugue/vae", "other.safetensors");
        QVERIFY(!other.isEmpty());
        const std::vector<BrowserRow> &rows = f.browser->rows()->rows();
        QVERIFY(rows[size_t(f.browser->indexOf(other))].dim); // only on a host that is off
        QVERIFY(!rows[size_t(f.browser->indexOf(f.key("fugue/vae", "vae/ae.safetensors")))].dim);
        const QString on = f.browser->details(f.key("fugue/vae", "vae/ae.safetensors")).value("on").toString();
        QVERIFY2(on.contains("gx10 (by name, offline, its list of"), qPrintable(on));
    }

    // A host's answer is one more merge of lists in memory: the folders are not read again, no file is hashed, and the host is asked
    // once, in the background, by the cache's own rule.
    void aHostsAnswerReadsNoFolderHashesNothingAndIsAskedOnce() {
        Fixture f;
        for (int i = 0; i < 30; ++i)
            write(f.at(QStringLiteral("diffusion_models/model-%1.gguf").arg(i)));
        f.addHost("gx10"); // never fetched: the panel asks it as it opens
        f.fakeAnswers = QJsonArray{Fixture::hostFile("diffusion_models/model-3.gguf", 7), Fixture::hostFile("diffusion_models/model-x.gguf", 8)};
        f.gated = true;
        QVERIFY(f.read()); // the list is there with the host's answer still out: nothing waits for it
        QTRY_COMPARE(f.fake.openStreams(), 1);
        QVERIFY(f.browser->places()->chips().isEmpty());
        QCOMPARE(f.browser->files().size(), 30);
        QSignalSpy scans(f.browser.get(), &ModelBrowser::scanningChanged);
        f.answer();
        QTRY_VERIFY_WITH_TIMEOUT(!f.browser->places()->chips().isEmpty(), 5000);
        QCOMPARE(f.asked, 1);
        QCOMPARE(scans.size(), 0); // no scan, so no folder walked
        QVERIFY(!QFileInfo::exists(f.state.filePath("hashes.json"))); // nothing was hashed or remembered
        QCOMPARE(f.chip("host:gx10").count, 2);
        // Closed and opened again, or Refresh pressed: the list is fresh, so the host is not asked.
        f.browser->setActive(false);
        QVERIFY(f.read());
        f.browser->refresh();
        QTRY_VERIFY(!f.browser->scanning());
        QTest::qWait(100);
        QCOMPARE(f.asked, 1);
        QVERIFY(!QFileInfo::exists(f.state.filePath("hashes.json")));
    }

    // A host's answer changes the chips in place: no chip is made again, so the one with the focus keeps it. A host that comes or goes is
    // one insert or one remove.
    void aHostsAnswerChangesTheChipsInPlace() {
        Fixture f;
        write(f.at("vae/ae.safetensors"));
        const ProviderInstance gx10 = f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/a.safetensors", 3)});
        f.addHost("zeta", QJsonArray{Fixture::hostFile("vae/a.safetensors", 3)});
        QVERIFY(f.read());
        PlaceChips *chips = f.browser->places();
        QSignalSpy reset(chips, &QAbstractItemModel::modelReset), in(chips, &QAbstractItemModel::rowsInserted), out(chips, &QAbstractItemModel::rowsRemoved),
            moved(chips, &QAbstractItemModel::rowsMoved), changed(chips, &QAbstractItemModel::dataChanged);
        f.cache.record(gx10, QJsonObject{{"models", QJsonArray{Fixture::hostFile("vae/a.safetensors", 3), Fixture::hostFile("vae/b.safetensors", 4)}}});
        f.browser->refresh();
        QTRY_COMPARE(f.chip("host:gx10").count, 2);
        QVERIFY(changed.size() > 0);
        QCOMPARE(reset.size() + in.size() + out.size() + moved.size(), 0);
        f.hosts.move(1, 0); // another order of the providers
        f.browser->refresh();
        QTRY_COMPARE(f.chipIds(), (QStringList{"", "computer", "host:zeta", "host:gx10"}));
        QCOMPARE(moved.size(), 1);
        f.hosts.removeFirst();
        f.browser->refresh();
        QTRY_COMPARE(f.chipIds(), (QStringList{"", "computer", "host:gx10"}));
        QCOMPARE(out.size(), 1);
        QCOMPARE(reset.size() + in.size(), 0);
    }

    // A row of a host's file is the same row when the host has hashed it, so it stays the current one; two files of one name are two rows.
    void aHostsRowKeepsItsKeyWhenTheHostHashesTheFile() {
        Fixture f;
        const ProviderInstance gx10 = f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/a.safetensors", 3), Fixture::hostFile("vae/a.safetensors", 3)});
        QVERIFY(f.read());
        QCOMPARE(f.browser->hostOnly().size(), 2);
        const auto keys = [&] {
            QSet<QString> out;
            for (const BrowserFile &file : f.browser->hostOnly())
                out << file.key();
            return out;
        };
        const QSet<QString> before = keys();
        QCOMPARE(before.size(), 2);
        f.cache.record(gx10, QJsonObject{{"models", QJsonArray{Fixture::hostFile("vae/a.safetensors", 3, QString(64, 'a')),
                                                              Fixture::hostFile("vae/a.safetensors", 3, QString(64, 'b'))}}});
        f.browser->refresh();
        QTRY_VERIFY(std::all_of(f.browser->hostOnly().begin(), f.browser->hostOnly().end(),
                                [](const BrowserFile &file) { return file.model.handle.contains("hash"); }));
        QCOMPARE(keys(), before);
    }

    // Two files of one kind whose names differ only by the extension show it, one here and one on a host too; and Enter in the search goes
    // to the file here.
    void aHostsFileAndALocalOneOfOneNameShowTheirExtensions() {
        Fixture f;
        write(f.at("vae/same.safetensors"));
        write(f.at("vae/zz-here.safetensors"));
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/same.gguf", 3), Fixture::hostFile("vae/aa-there.gguf", 3),
                                     Fixture::hostFile("diffusion_models/z_image_zz-here.gguf", 3)});
        QVERIFY(f.read());
        QStringList titles;
        for (const BrowserRow &row : f.browser->rows()->rows())
            if (!row.group)
                titles << row.label;
        titles.sort();
        QCOMPARE(titles, (QStringList{"aa-there", "same.gguf", "same.safetensors", "z_image_zz-here", "zz-here"}));
        f.browser->setQuery("zz-here"); // the Z-Image family is first
        QCOMPARE(f.browser->rowAt(1).value("local").toBool(), false);
        QCOMPARE(f.browser->rowAt(f.browser->firstFile()).value("key").toString(), f.key("fugue/vae", "vae/zz-here.safetensors"));
        f.browser->setQuery("aa-there"); // none here: the host's
        QCOMPARE(f.browser->firstFile(), 1);
        f.hosts.clear(); // the host gone, the name is alone again
        f.browser->setQuery({});
        f.browser->refresh();
        QTRY_VERIFY(f.browser->hostOnly().isEmpty());
        QCOMPARE(f.browser->details(f.key("fugue/vae", "vae/same.safetensors")).value("title").toString(), QString("same"));
    }

    // What a host says of a size or a name is data from another machine: a size that is not known is not shown as one, sums do not
    // overflow, and a name's control and direction characters and tags stay text.
    void hostileSizesAndNamesAreShownAsTheyCanBe() {
        Fixture f;
        QJsonArray files{Fixture::hostFile("vae/none.safetensors", 0), Fixture::hostFile("vae/negative.safetensors", -7)};
        for (int i = 0; i < 2000; ++i) // 2^53 each: their sum is past 2^63
            files.append(QJsonObject{{"name", QStringLiteral("loras/huge-%1.safetensors").arg(i)}, {"size", 1e300}, {"sha256", QJsonValue()}});
        files.append(Fixture::hostFile(QStringLiteral("text_encoders/<b>\u202Egpj.x\u202C</b>.gguf"), 5));
        f.addHost("<img src=x>\u202Ehost", files);
        QVERIFY(f.read());
        for (const char *name : {"none.safetensors", "negative.safetensors"}) {
            const QString key = f.remoteKey("fugue/vae", QString::fromLatin1(name));
            QVERIFY2(!key.isEmpty(), name);
            QCOMPARE(f.browser->details(key).value("size").toString(), QString());
            QCOMPARE(f.browser->rows()->data(f.browser->rows()->index(f.browser->indexOf(key)), BrowserRows::Size).toString(), QString());
        }
        for (const BrowserRow &row : f.browser->rows()->rows()) {
            QVERIFY2(!row.detail.contains('-') && !row.size.contains('-'), qPrintable(row.detail + row.size));
            if (row.key == "kind:fugue/vae")
                QCOMPARE(row.detail, QString("2"));
        }
        f.browser->setPlace("host:<img src=x>\u202Ehost");
        QVERIFY(!f.browser->place().isEmpty());
        QVERIFY2(f.browser->summary().startsWith("2003 files · ") && !f.browser->summary().contains('-'), qPrintable(f.browser->summary()));
        const PlaceChip chip = f.browser->places()->chips().last();
        QVERIFY(!chip.label.contains(QChar(0x202E)) && !chip.why.contains(QChar(0x202E)));
        for (const BrowserFile &file : f.browser->hostOnly()) {
            QVERIFY(!file.title.contains(QChar(0x202E)) && !file.fullName.contains(QChar(0x202E)));
            QVERIFY(!f.browser->details(file.key()).value("on").toString().contains(QChar(0x202E)));
            if (file.type != QLatin1String("fugue/vae"))
                break;
        }
    }

    // A chip and the summary under it count alike: a file of two kinds is one file, and so is a host's.
    void theChipsAndTheSummaryCountAlike() {
        Fixture f;
        write(f.at("diffusion_models/z.gguf"));
        write(f.at("vae/ae.safetensors"));
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/ae.safetensors", 7, QString(64, 'a')), Fixture::hostFile("vae/copy.safetensors", 7, QString(64, 'a')),
                                     Fixture::hostFile("vae/b.safetensors", 9)});
        f.addHost("pod", QJsonArray{Fixture::hostFile("vae/b.safetensors", 9)}, "runpod");
        QVERIFY(f.read());
        for (const PlaceChip &chip : f.browser->places()->chips()) {
            f.browser->setPlace(chip.id);
            int files = 0;
            for (const BrowserRow &row : f.browser->rows()->rows())
                files += row.group ? 0 : 1;
            QCOMPARE(chip.count, files);
            if (chip.id.isEmpty())
                QCOMPARE(f.browser->summary(), QString("2 files · 1 MB · 1 only on hosts"));
            else
                QVERIFY2(f.browser->summary().startsWith(QString::number(files) + " file"), qPrintable(chip.id + ": " + f.browser->summary()));
        }
        // A pack's type that reads the VAE folder too: two rows for a file, one file.
        DeclaredPortType shared;
        shared.type = *PortType::parse("local/shared-vae");
        shared.kind = PortKind::Resource;
        shared.name = "Shared VAE";
        shared.folders = QStringList{"vae"};
        QVERIFY(f.registry.add(shared).isEmpty());
        f.browser->refresh();
        QTRY_VERIFY(f.browser->files().size() == 3 && !f.browser->scanning());
        QCOMPARE(f.chip("computer").count, 2);
        QCOMPARE(f.chip("host:gx10").count, 2);
        f.browser->setPlace({});
        QCOMPARE(f.browser->summary(), QString("2 files · 1 MB · 1 only on hosts"));
        QCOMPARE(f.chip("").count, 3);
        f.browser->setPlace("host:pod");
        QCOMPARE(f.browser->rows()->rowCount(), 4); // two kinds, a row each
        QCOMPARE(f.browser->summary(), QString("1 files · 1 MB"));
    }

    // A host's file is of the types that take its extension, as a file here is: no row for a readme, one row for a file of a folder two
    // types read.
    void aHostsFilesAreOfTheTypesThatTakeTheirExtension() {
        Fixture f;
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vggt/a.onnx", 5), Fixture::hostFile("vggt/a.onnx_data", 6), Fixture::hostFile("vae/readme.txt", 1),
                                     Fixture::hostFile("vae/a.safetensors", 1)});
        QVERIFY(f.read());
        QStringList rows;
        for (const BrowserFile &file : f.browser->hostOnly())
            rows << file.type + " " + file.model.name;
        rows.sort();
        QCOMPARE(rows, (QStringList{"fugue/vae a.safetensors", "fugue/vggt-model a.onnx", "fugue/vggt-weights a.onnx_data"}));
        QStringList picker;
        const ModelLibrary library({f.models.path()}, &f.registry);
        for (const char *type : {"fugue/vae", "fugue/vggt-model", "fugue/vggt-weights"})
            for (const ListedModel &model : listHostModels(f.hosts, f.cache, library, *PortType::parse(QString::fromLatin1(type)), {}))
                picker << QString::fromLatin1(type) + " " + model.name;
        QCOMPARE(picker, rows);
    }

    // The panel and the model pickers agree on what is here: the pickers leave out exactly the hosts' files a hash says are here, under
    // whatever name, and the panel puts those on the local rows; a file that only a name could match is not said to be missing.
    void thePickersAndThePanelAgreeOnWhatIsHere() {
        Fixture f;
        const QByteArray weights = "some weights";
        write(f.at("vae/mine.safetensors"), weights);
        write(f.at("vae/a/twice.safetensors"));
        write(f.at("vae/b/twice.safetensors"));
        FileHashes remembered(f.state.filePath("hashes.json"));
        QVERIFY(!remembered.hash(f.at("vae/mine.safetensors")).isEmpty());
        static_cast<void>(remembered.save());
        const QString hash = sha256(weights).mid(7);
        f.addHost("gx10", QJsonArray{Fixture::hostFile("vae/theirs.safetensors", weights.size(), hash), Fixture::hostFile("vae/other.safetensors", 3, QString(64, 'b')),
                                     Fixture::hostFile("vae/twice.safetensors", 7)});
        QVERIFY(f.read());
        QCOMPARE(f.browser->details(f.key("fugue/vae", "vae/mine.safetensors")).value("on").toString(), QString("On: this computer, gx10 (same hash)"));
        QStringList panel, picker;
        for (const BrowserFile &file : f.browser->hostOnly())
            panel << file.model.name;
        QList<ListedModel> here;
        for (const BrowserFile &file : f.browser->files())
            if (file.type == QLatin1String("fugue/vae"))
                here << file.model;
        const ModelLibrary library({f.models.path()}, &f.registry);
        for (const ListedModel &model : listHostModels(f.hosts, f.cache, library, *PortType::parse("fugue/vae"), here))
            picker << model.name;
        panel.sort();
        picker.sort();
        QCOMPARE(panel, (QStringList{"other.safetensors", "twice.safetensors"}));
        QCOMPARE(picker, panel);
        const QVariantMap twice = f.browser->details(f.remoteKey("fugue/vae", "twice.safetensors"));
        QVERIFY(twice.value("maybeHere").toBool());
        QVERIFY2(twice.value("notHere").toString().startsWith("Not known to be on this computer"), qPrintable(twice.value("notHere").toString()));
    }

    // The owner's scale: about 1,080 files here and hundreds on each host. The merge compares each host file with the files of its name
    // only (counted in tests/workflow/test_model_whereabouts.cpp); here the panel keeps every row and answers a host in one pass.
    void aThousandFilesAndThreeHostsAreOneListWithNothingReadTwice() {
        Fixture f;
        const QStringList dirs{"diffusion_models", "vae", "loras", "text_encoders"};
        for (int i = 0; i < 1080; ++i)
            write(f.at(QStringLiteral("%1/model-%2.safetensors").arg(dirs.at(i % dirs.size())).arg(i)), QByteArray(1 + i % 5, 'x'));
        for (int h = 0; h < 3; ++h) {
            QJsonArray files;
            for (int i = 0; i < 400; ++i) {
                const int n = i < 300 ? i * 3 + h : 5000 + i;
                files.append(Fixture::hostFile(QStringLiteral("%1/model-%2.safetensors").arg(dirs.at(n % dirs.size())).arg(n), 1 + n % 5));
            }
            f.addHost(QStringLiteral("host%1").arg(h), files);
        }
        QVERIFY(f.read());
        QCOMPARE(f.browser->files().size(), 1080);
        QCOMPARE(f.chip("computer").count, 1080);
        QCOMPARE(f.chip("host:host0").count, 400);
        QCOMPARE(f.browser->hostOnly().size(), 100); // the same 100 files on each host are one row each
        QCOMPARE(f.chip("").count, 1080 + 100);
        // One narrowed list of a chip, and the place of every local row.
        f.browser->setPlace("host:host1");
        int shown = 0;
        for (const BrowserRow &row : f.browser->rows()->rows())
            shown += row.group ? 0 : 1;
        QCOMPARE(shown, 400);
        QVERIFY(!QFileInfo::exists(f.state.filePath("hashes.json")));
    }

    void theModelFoldersAreLeftAsTheyWere() {
        Fixture f;
        write(f.at("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(f.at("vae/a.safetensors"));
        const QStringList before = snapshot(f.models.path());
        QVERIFY(f.read());
        const QString key = f.key("fugue/vae", "vae/a.safetensors");
        f.browser->setQuery("a");
        f.browser->toggle("kind:fugue/vae");
        f.browser->details(key);
        QCOMPARE(f.browser->add(key, 0, 0), QString());
        QTRY_VERIFY(!f.value(f.only(), "vae").isEmpty());
        f.browser->refresh();
        QTRY_VERIFY(!f.browser->scanning());
        QCOMPARE(snapshot(f.models.path()), before);
    }
};

QTEST_MAIN(TestModelBrowser)
#include "test_model_browser.moc"
