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
#include "nodes/builtin.h"
#include "commands/command_registry.h"
#include "workflow/model_browser.h"
#include "workflow/workflows.h"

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
