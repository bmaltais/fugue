// Text Generate and Enhance Prompt (spec 14.2, 8.1): the text nodes, served by a provider's
// text.generate.
//
// Seam: the ProviderKernel each node type registers (requirement, request, outputs), driven
// with a hand-built Selection the way the scheduler drives it. The end-to-end test at the
// bottom runs the shipped `fugue` binary against a fake omarchy text and image server.

#include <QDirIterator>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <functional>

#include <vips/vips8>

#include "../test_paths.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/skills.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"
#include "../engine/fake_http.h"

using namespace fugue;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

const QString kTextGenerate = QStringLiteral("fugue/text-generate");
const QString kEnhance = QStringLiteral("fugue/enhance-prompt");
const QString kDescribe = QStringLiteral("fugue/describe-image");
const QString kSkill = QStringLiteral("fugue/prompt-skill");

QJsonObject handle(const QString &name) { return QJsonObject{{"resource", "fugue/text-model"}, {"name", name}}; }

// What a provider offers for a text model (8.1): what it takes and its longest answer.
Selection selection(const QJsonObject &properties = {}, const QJsonObject &limits = {}) {
    Selection chosen;
    chosen.instance = QStringLiteral("gx10");
    chosen.engine = QStringLiteral("sdcpp");
    chosen.model.handle = handle("qwen3.5-2b");
    chosen.model.status = ModelStatus::Ready;
    chosen.model.properties = properties;
    chosen.model.limits = limits;
    return chosen;
}

QString writePng(const QString &path, int width, int height) {
    initVips();
    const vips::VImage image =
        (vips::VImage::black(width, height, vips::VImage::option()->set("bands", 3)) + 128).cast(VIPS_FORMAT_UCHAR);
    image.write_to_file(path.toUtf8().constData());
    return path;
}

QSize sizeOf(const QString &path) {
    const vips::VImage image = vips::VImage::new_from_file(path.toUtf8().constData());
    return {image.width(), image.height()};
}

QByteArray compact(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        qFatal("cannot write %s", qPrintable(path));
}

// A skill folder `<skills>/<name>` with one reference file.
QString writeSkill(const QString &skills, const QString &name, const QByteArray &reference) {
    const QString folder = skills + '/' + name;
    writeFile(folder + "/SKILL.md", "---\nname: " + name.toUtf8() + "\ndescription: Writes prompts.\n---\nBe brief.\n");
    writeFile(folder + "/references/layout.md", reference);
    return folder;
}

class Bench {
public:
    Bench() : hashes(dir.filePath("hashes.json")) {
        nodes::addBuiltinNodeTypes(registry);
        nodes::addTextGenerationKernels(kernels);
        QDir().mkpath(workDir());
    }

    Value image(const QString &path) {
        const Result<MediaHandle> probed = MediaHandle::probe(MediaType::Image, path, hashes);
        if (!probed)
            qFatal("cannot probe %s", qPrintable(path));
        return Value(probed.value());
    }

    QString workDir() const { return dir.filePath("work"); }
    QString file(const QString &name) const { return dir.filePath(name); }
    const NodeType &type(const QString &id) const { return *registry.nodeType(id); }
    std::shared_ptr<ProviderKernel> kernel(const QString &id) const { return kernels.provider(id); }

    // The scheduler fills defaults in before a kernel sees the inputs (node_kernel.h).
    NodeContext context(const QString &id, Values inputs) {
        for (const InputSpec &spec : type(id).inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext context;
        context.node = QStringLiteral("t");
        context.run = QStringLiteral("20261120-120000-000-test");
        context.type = &type(id);
        context.inputs = inputs;
        context.workDir = workDir();
        context.progress = [](double, const QString &, const QString &) {};
        context.cancelled = [] { return false; };
        context.hashes = &hashes;
        return context;
    }

    Result<JobRequest> request(const QString &id, const Values &inputs, const Selection &chosen = selection()) {
        return kernel(id)->request(context(id, inputs), chosen);
    }

    Result<Values> outputs(const QString &id, const QString &text, const QJsonObject &used = {}) {
        return kernel(id)->outputs(context(id, {{"prompt", "x"}}), selection(),
                                   JobResult{QJsonObject{{"text", text}}, used});
    }

    QTemporaryDir dir;
    FileHashes hashes;
    Registry registry;
    Kernels kernels;
};

// This machine with a text model and an image model, as omarchy-local-ai leaves it, served by
// one fake server: the text model streams one answer, the image model makes a picture. The
// shipped `fugue` finds it through $HOME.
class FakeMachine {
public:
    static constexpr const char *kKey = "local-key-0123456789";

    explicit FakeMachine(QByteArray answer) {
        server.listen();
        const QString endpoint = QString::fromLatin1(server.origin()) + "/v1";
        const auto row = [&endpoint](const QString &recipe, const QString &kind) {
            return QJsonObject{{"recipe", recipe}, {"kind", kind}, {"edit", false}, {"name", recipe},
                               {"runtime", kind == "image" ? "sdcpp" : "tensorfold-x86"}, {"unit", "active"},
                               {"endpoint", endpoint}, {"fits", true}, {"fit_reason", ""}, {"error", ""}};
        };
        writeFile(home("/.local/state/omarchy/agent-local/status.json"),
                  compact(QJsonObject{{"models", QJsonObject{{"qwen3.5-2b", row("qwen3.5-2b", "text")},
                                                             {"z-image", row("z-image", "image")}}},
                                      {"last", QJsonValue::Null}}));
        writeFile(home("/.config/omarchy/agent-local/key"), QByteArray(kKey) + "\n");

        server.on("GET", "/v1/models", [](const HttpRequest &) {
            return HttpResponse{200, "{\"object\":\"list\",\"data\":[{\"id\":\"qwen3.5-2b\"}]}"};
        });
        server.on("POST", "/v1/chat/completions", [answer](const HttpRequest &) {
            const QJsonObject chunk{{"choices", QJsonArray{QJsonObject{{"index", 0},
                                                                       {"delta", QJsonObject{{"content", QString::fromUtf8(answer)}}}}}}};
            return HttpResponse{200, "data: " + compact(chunk) + "\n\ndata: [DONE]\n\n", "text/event-stream"};
        });
        server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            return HttpResponse{200, "{\"supported_modes\":[\"img_gen\"],\"limits\":{}}"};
        });
        server.on("POST", "/sdcpp/v1/img_gen", [this](const HttpRequest &) {
            const QByteArray png = [this] {
                QFile file(writePng(m_dir.filePath("made.png"), 64, 64));
                return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
            }();
            const QJsonObject done{
                {"id", "job_1"}, {"kind", "img_gen"}, {"status", "completed"}, {"error", QJsonValue::Null},
                {"result", QJsonObject{{"output_format", "png"},
                                       {"images", QJsonArray{QJsonObject{{"index", 0},
                                                                         {"b64_json", QString::fromLatin1(png.toBase64())},
                                                                         {"generation_info", QJsonObject{}}}}}}}};
            server.on("GET", "/sdcpp/v1/jobs/job_1", [done](const HttpRequest &) { return HttpResponse{200, compact(done)}; });
            return HttpResponse{202, "{\"id\":\"job_1\",\"kind\":\"img_gen\",\"status\":\"queued\"}"};
        });
    }

    QString home(const QString &path = {}) const { return m_dir.filePath("home") + path; }
    QString file(const QString &name) const { return m_dir.filePath(name); }

    QJsonObject sent(const QByteArray &path) const {
        const auto posts = server.requestsTo("POST", path);
        return posts.isEmpty() ? QJsonObject() : QJsonDocument::fromJson(posts.last().body).object();
    }

    // The shipped binary with this machine as its home, waited for with the event loop running
    // so the fake server in this process can answer.
    // `meanwhile` is called while it runs, with what it has written so far; `out` and `err` are the whole.
    int fugue(const QStringList &args, const std::function<void(const QByteArray &, const QByteArray &)> &meanwhile = {}) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *name : {"QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "FUGUE_NODE_MANIFESTS"})
            env.remove(QString::fromLatin1(name));
        env.insert("HOME", home());
        env.insert("XDG_CACHE_HOME", file("cache"));
        env.insert("XDG_STATE_HOME", file("state"));
        env.insert("XDG_CONFIG_HOME", file("config"));
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(m_dir.path());
        process.start(fugueBinary(), args);
        if (!process.waitForStarted())
            return -1;
        QElapsedTimer clock;
        clock.start();
        out.clear();
        err.clear();
        while (process.state() != QProcess::NotRunning && clock.elapsed() < 60000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            out += process.readAllStandardOutput();
            err += process.readAllStandardError();
            if (meanwhile)
                meanwhile(out, err);
        }
        out += process.readAllStandardOutput();
        err += process.readAllStandardError();
        if (process.state() != QProcess::NotRunning) {
            qWarning("fugue %s: still running after 60 s, killed", qPrintable(args.join(' ')));
            process.kill();
            process.waitForFinished(10000); // a deadline, never forever
            return -1;
        }
        const int code = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        if (code != 0)
            qWarning("fugue %s: %s %s", qPrintable(args.join(' ')), out.constData(), err.constData());
        return code;
    }

    FakeHttpServer server;
    mutable QByteArray out, err;

private:
    QTemporaryDir m_dir;
};

} // namespace

class TestTextGeneration : public QObject {
    Q_OBJECT

private slots:
    // --- requirement (8.3, 8.4) ---

    void bothNodesAskForTextGenerateAndTheModelInput() {
        Bench bench;
        for (const QString &id : {kTextGenerate, kEnhance}) {
            QVERIFY(bench.kernel(id));
            const Requirement wanted = bench.kernel(id)->requirement(bench.type(id), {{"prompt", "a fox"}, {"model", handle("qwen")}});
            QCOMPARE(wanted.capability, QStringLiteral("text.generate"));
            QCOMPARE(wanted.model, handle("qwen"));
            QVERIFY(wanted.properties.isEmpty());
        }
        // Under validate nothing may be known yet.
        QVERIFY(bench.kernel(kTextGenerate)->requirement(bench.type(kTextGenerate), {}).model.isEmpty());
    }

    // --- request (8.1) ---

    void textGenerateSendsItsSystemPromptAndSettings() {
        Bench bench;
        const Result<JobRequest> job = bench.request(kTextGenerate, {{"system", "Answer in French."}, {"prompt", "a fox"},
                                                                    {"seed", qint64(3)}, {"max_tokens", 300},
                                                                    {"temperature", 0.8}});
        QVERIFY(job.ok());
        QCOMPARE(job->capability, QStringLiteral("text.generate"));
        QCOMPARE(job->model, handle("qwen3.5-2b"));
        QCOMPARE(job->params, (QJsonObject{{"system", "Answer in French."}, {"prompt", "a fox"}, {"seed", 3},
                                           {"max_tokens", 300}, {"temperature", 0.8}, {"thinking", false}}));
        QVERIFY(job->inputs.isEmpty());
    }

    void unsetSettingsAreTheServersOwn() {
        Bench bench;
        const Result<JobRequest> job = bench.request(kTextGenerate, {{"prompt", "a fox"}});
        QVERIFY(job.ok());
        // The seed's default (0) and thinking's (off) are sent; an empty system prompt,
        // max_tokens and temperature are not.
        QCOMPARE(job->params, (QJsonObject{{"prompt", "a fox"}, {"seed", 0}, {"thinking", false}}));
    }

    void textGenerateCanThink() {
        Bench bench;
        QCOMPARE(bench.request(kTextGenerate, {{"prompt", "a fox"}, {"thinking", true}})->params.value("thinking"), QJsonValue(true));
    }

    // A thinking model spent all 4096 tokens of the DGX's default answer reasoning about a fox
    // and wrote nothing (Qwen3.5 2B on tensorfold, 2026-11-20); without it, 41 tokens.
    void enhancePromptNeverThinks() {
        Bench bench;
        QCOMPARE(bench.request(kEnhance, {{"prompt", "a fox"}})->params.value("thinking"), QJsonValue(false));
    }

    void enhancePromptAsksForTheDetailedStyleByDefault() {
        Bench bench;
        const Result<JobRequest> detailed = bench.request(kEnhance, {{"prompt", "a fox in snow"}});
        QVERIFY(detailed.ok());
        QCOMPARE(detailed->params.value("prompt").toString(), QStringLiteral("a fox in snow"));
        const QString paragraph = detailed->params.value("system").toString();
        QVERIFY2(paragraph.contains("one paragraph"), qPrintable(paragraph));
        QVERIFY(paragraph.contains("the prompt alone"));
    }

    // The three styles Enhance Prompt had before its prompts became data (#140), word for word.
    void theOriginalStylesAreUnchanged() {
        Bench bench;
        const QString rules =
            "You turn a short idea for a picture into a prompt for a text-to-image model. Keep every subject, detail "
            "and constraint the idea gives, and do not change what it asks for; add only what makes the picture "
            "concrete. Do not put words, letters or logos in the picture unless the idea asks for them. ";
        const QString answer = "Answer with the prompt alone: no title, no quotes, no notes.";
        const auto system = [&](const QString &style) {
            return bench.request(kEnhance, {{"prompt", "a fox"}, {"style", style}})->params.value("system").toString();
        };
        QCOMPARE(system("detailed"),
                 rules + "Write one paragraph of plain sentences, 60 to 120 words: the main subject first, then the "
                         "setting, the composition and point of view, the lighting, the colours, and the medium or "
                         "style. " + answer);
        QCOMPARE(system("photograph"),
                 rules + "Write one paragraph of plain sentences, 60 to 120 words, describing it as a photograph: "
                         "the subject first, then the setting, the framing and camera angle, the lens and depth "
                         "of field, the light and time of day, and the colour and film look. " + answer);
        QCOMPARE(system("tags"),
                 rules + "Write a comma-separated list of 20 to 40 short tags, the most important first: subject, "
                         "details, setting, composition, lighting, style. No sentences. " + answer);
    }

    void theStyleInputsDescriptionNamesEachPromptTemplate() {
        Bench bench;
        const InputSpec *style = nullptr;
        for (const InputSpec &input : bench.type(kEnhance).inputs)
            if (input.name == "style")
                style = &input;
        QVERIFY(style);
        QVERIFY(style->description.contains("minimax-video: MiniMax H3 video"));
    }

    void aVideoStyleAsksForTheNodesLengthAndLanguage() {
        Bench bench;
        const QString plain =
            bench.request(kEnhance, {{"prompt", "a fox"}, {"style", "minimax-video"}})->params.value("system").toString();
        QVERIFY(!plain.contains("seconds"));
        const QString full = bench.request(kEnhance, {{"prompt", "a fox"}, {"style", "minimax-video"}, {"duration", 8},
                                                      {"language", "French"}, {"instructions", "Night."}})
                                 ->params.value("system").toString();
        QVERIFY(full.contains("The clip lasts 8 seconds"));
        QVERIFY(full.contains("Write the prompt in French"));
        QVERIFY(full.endsWith("Also: Night."));
        // An image style does not use a length.
        QVERIFY(!bench.request(kEnhance, {{"prompt", "a fox"}, {"duration", 8}})->params.value("system").toString().contains("8 seconds"));
        // Music is a style too: the audio family is Enhance Prompt's.
        QVERIFY(bench.request(kEnhance, {{"prompt", "jazz"}, {"style", "music"}}).ok());
    }

    // A file a person drops in the data folder's prompts folder is a style (#140).
    void aTemplateInTheDataFolderIsAStyle() {
        writeFile(fugue::dataDir() + "/prompts/mine.json",
                  R"({"prompt_templates": 1, "templates": [{"id": "my-style", "label": "Mine", "family": "image",
                      "system": "Write it my way. Answer with the prompt alone."}]})");
        const auto cleanup = qScopeGuard([] { QFile::remove(fugue::dataDir() + "/prompts/mine.json"); });
        Bench bench;
        const InputSpec *style = nullptr;
        for (const InputSpec &input : bench.type(kEnhance).inputs)
            if (input.name == "style")
                style = &input;
        QVERIFY(style && style->choices && style->choices->contains("my-style"));
        QCOMPARE(bench.request(kEnhance, {{"prompt", "a fox"}, {"style", "my-style"}})->params.value("system").toString(),
                 QStringLiteral("Write it my way. Answer with the prompt alone."));
    }

    // The template is read from files, so it is part of the result's cache key (10.1).
    void theTemplateIsPartOfTheCacheKey() {
        Bench bench;
        const auto key = [&](const QString &style) {
            return bench.kernel(kEnhance)->keyExtra({{"style", Value(style)}});
        };
        QVERIFY(!key("video").isEmpty());
        QVERIFY(key("video") != key("minimax-video"));
        QCOMPARE(key("video"), key("video"));
        QVERIFY(key("nonesuch").isEmpty());
        QVERIFY(bench.kernel(kTextGenerate)->keyExtra({{"style", Value(QStringLiteral("video"))}}).isEmpty());
    }

    void aStyleThatIsNotATemplateIsRefused() {
        Bench bench;
        const Result<JobRequest> job = bench.request(kEnhance, {{"prompt", "a fox"}, {"style", "nonesuch"}});
        QVERIFY(!job.ok());
        QCOMPARE(job.errors().first().code, QStringLiteral("value_not_in_choices"));
    }

    // --- Describe Image (#194): a picture and a fixed question over a describe template ---

    void describeImageSendsThePictureWithItsStylesInstructions() {
        Bench bench;
        const Value picture = bench.image(writePng(bench.file("d.png"), 64, 48));
        const Result<JobRequest> job = bench.request(kDescribe, {{"image", picture}});
        QVERIFY2(job.ok(), job.ok() ? "" : qPrintable(job.errors().first().message));
        QCOMPARE(job->capability, QStringLiteral("text.generate"));
        QVERIFY(job->inputs.contains("image"));
        QVERIFY(!job->params.value("prompt").toString().isEmpty());
        QVERIFY(job->params.value("system").toString().contains("text-to-image"));
        QCOMPARE(job->params.value("thinking"), QJsonValue(false));
        const QString caption = bench.request(kDescribe, {{"image", picture}, {"style", "caption"}, {"instructions", "Name the colours."}})
                                    ->params.value("system").toString();
        QVERIFY(caption.contains("caption"));
        QVERIFY(caption.endsWith("Also: Name the colours."));
        QVERIFY(bench.request(kDescribe, {{"image", picture}, {"language", "French"}})->params.value("system").toString().contains("French"));
    }

    void describeImageRefusesAModelThatDoesNotTakeImages() {
        Bench bench;
        const Result<JobRequest> job = bench.request(kDescribe, {{"image", bench.image(writePng(bench.file("e.png"), 8, 8))}},
                                                    selection({{"input", QJsonArray{"text"}}}));
        QVERIFY(!job.ok());
        QCOMPARE(job.errors().first().code, QStringLiteral("capability_unavailable"));
    }

    void describeAndEnhanceStylesDoNotMix() {
        Bench bench;
        const auto choices = [&](const QString &id) {
            for (const InputSpec &input : bench.type(id).inputs)
                if (input.name == "style" && input.choices)
                    return *input.choices;
            return QStringList{};
        };
        QVERIFY(choices(kDescribe).contains("image-prompt"));
        QVERIFY(choices(kDescribe).contains("caption"));
        QVERIFY(!choices(kDescribe).contains("detailed"));
        QVERIFY(choices(kEnhance).contains("detailed"));
        QVERIFY(!choices(kEnhance).contains("caption"));
        const Value picture = bench.image(writePng(bench.file("f.png"), 8, 8));
        const Result<JobRequest> wrong = bench.request(kDescribe, {{"image", picture}, {"style", "detailed"}});
        QVERIFY(!wrong.ok());
        QCOMPARE(wrong.errors().first().code, QStringLiteral("value_not_in_choices"));
        QVERIFY(!bench.request(kEnhance, {{"prompt", "a fox"}, {"style", "caption"}}).ok());
        QVERIFY(bench.kernel(kDescribe)->keyExtra({{"style", Value(QStringLiteral("video"))}}).isEmpty());
        QVERIFY(!bench.kernel(kDescribe)->keyExtra({{"style", Value(QStringLiteral("caption"))}}).isEmpty());
    }

    void describeImageAnswerIsBareLikeAnEnhancedPrompt() {
        Bench bench;
        QCOMPARE(bench.outputs(kDescribe, "Prompt: \"A red fox in snow.\"")->value("text").text(), QStringLiteral("A red fox in snow."));
    }

    void anImageGoesAlongFittedWithinThe1024Square() {
        Bench bench;
        const Result<JobRequest> large =
            bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", bench.image(writePng(bench.file("big.png"), 2048, 1536))}});
        QVERIFY2(large.ok(), qPrintable(large.ok() ? QString() : large.error().message));
        const QString sent = large->inputs.value("image").toObject().value("path").toString();
        QVERIFY(sent.startsWith(bench.workDir()));
        QCOMPARE(sizeOf(sent), QSize(1024, 768));
        QCOMPARE(large->inputs.value("image").toObject().value("format").toString(), QStringLiteral("png"));

        const QString small = writePng(bench.file("small.png"), 512, 384);
        const Result<JobRequest> asItIs = bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", bench.image(small)}});
        QCOMPARE(asItIs->inputs.value("image").toObject().value("path").toString(), small);

        // A JPEG within the square goes as it is, said to be a JPEG whatever its name.
        initVips();
        const QString jfif = bench.file("photo.jfif");
        vips::VImage::new_from_file(small.toUtf8().constData()).jpegsave(jfif.toUtf8().constData());
        const Result<JobRequest> jpeg = bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", bench.image(jfif)}});
        QCOMPARE(jpeg->inputs.value("image").toObject(), (QJsonObject{{"path", jfif}, {"format", "jpeg"}}));
    }

    void anImageToAModelThatSaysItTakesNoneIsRefused() {
        Bench bench;
        const Value image = bench.image(writePng(bench.file("small.png"), 64, 64));
        const Result<JobRequest> refused =
            bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", image}}, selection({{"input", QJsonArray{"text"}}}));
        QVERIFY(!refused.ok());
        QCOMPARE(refused.error().input, QStringLiteral("image"));
        QVERIFY(refused.error().message.contains("qwen3.5-2b"));
        // A model that does not say (this machine's) is asked; one that takes images is too.
        QVERIFY(bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", image}}).ok());
        QVERIFY(bench.request(kTextGenerate, {{"prompt", "Describe it."}, {"image", image}},
                              selection({{"input", QJsonArray{"text", "image"}}}))
                    .ok());
    }

    void aLongerAnswerThanTheModelAllowsIsRefused() {
        Bench bench;
        const Result<JobRequest> refused =
            bench.request(kTextGenerate, {{"prompt", "x"}, {"max_tokens", 10000}}, selection({}, {{"max_tokens", 8192}}));
        QVERIFY(!refused.ok());
        QCOMPARE(refused.error().code, QStringLiteral("value_out_of_range"));
        QCOMPARE(refused.error().input, QStringLiteral("max_tokens"));
    }

    // --- outputs (3.3) ---

    void outputsAreTheAnswerWithoutReasoningAndTheValuesUsed() {
        Bench bench;
        const Result<Values> out = bench.outputs(kTextGenerate, "<think>\nThe user wants a fox.\n</think>\n\n  A red fox.  ",
                                                 {{"seed", 11}, {"model", handle("qwen-used")}});
        QVERIFY(out.ok());
        QCOMPARE(out->value("text").text(), QStringLiteral("A red fox."));
        QCOMPARE(out->value("seed").number(), 11.0);
        QCOMPARE(out->value("model").json().toObject(), handle("qwen-used"));
    }

    void textGenerateKeepsQuotesButEnhancePromptDropsTheWrapping() {
        Bench bench;
        QCOMPARE(bench.outputs(kTextGenerate, "\"A red fox.\"")->value("text").text(), QStringLiteral("\"A red fox.\""));
        QCOMPARE(bench.outputs(kEnhance, "Enhanced prompt: \"A red fox in deep snow.\"")->value("text").text(),
                 QStringLiteral("A red fox in deep snow."));
        QCOMPARE(bench.outputs(kEnhance, "**Prompt:**\n“A red fox.”")->value("text").text(), QStringLiteral("A red fox."));
        QCOMPARE(bench.outputs(kEnhance, "Here\u2019s the enhanced prompt: A red fox.")->value("text").text(),
                 QStringLiteral("A red fox."));
        // Words of the prompt that only look like a label stay.
        QCOMPARE(bench.outputs(kEnhance, "A fox: red, small, in snow")->value("text").text(),
                 QStringLiteral("A fox: red, small, in snow"));
        QCOMPARE(bench.outputs(kEnhance, "Here is a lighthouse at dusk: waves break below.")->value("text").text(),
                 QStringLiteral("Here is a lighthouse at dusk: waves break below."));
    }

    // A closing tag whose opening the chat template wrote (Qwen3) ends the reasoning; one in the
    // middle of an answer that had no reasoning before it is part of the answer.
    void onlyALeadingReasoningIsLeftOut() {
        Bench bench;
        QCOMPARE(bench.outputs(kTextGenerate, "The user wants a fox.\n</think>\n\nA red fox.")->value("text").text(),
                 QStringLiteral("A red fox."));
        QCOMPARE(bench.outputs(kTextGenerate, "Use <think> and </think> tags.")->value("text").text(),
                 QStringLiteral("Use <think> and </think> tags."));
    }

    void anEmptyAnswerIsAFailure() {
        Bench bench;
        const Result<Values> out = bench.outputs(kEnhance, "<think>hmm</think>  ");
        QVERIFY(!out.ok());
        QCOMPARE(out.error().code, QStringLiteral("node_failed"));
    }

    // --- shown while it is written (#837) ---

    // What shows after each character of an answer, as a stream that comes one character at a time would show it. `seen`: what the model's
    // earlier answers were like (1: unmarked thinking in it, 0: none).
    static QStringList shown(Bench &bench, const QString &id, const QString &raw, const QList<double> &seen = {}, bool reasoned = false,
                             const QString &model = QStringLiteral("qwen3.5-2b")) {
        JobRequest request;
        request.model = handle(model);
        QStringList each;
        for (qsizetype n = 1; n <= raw.size(); ++n) {
            JobStatus status;
            status.text = raw.left(n);
            status.reasoned = reasoned;
            const auto writing = bench.kernel(id)->writing(request, status, seen);
            each << (writing ? writing->text : QStringLiteral("(none)"));
        }
        return each;
    }

    void noWordOfTheThinkingShowsWhereverItsTagsAreCut() {
        Bench bench;
        for (const QList<double> &seen : {QList<double>{}, QList<double>{0}, QList<double>{1}})
            for (const QString &raw : {QStringLiteral("<think>secret plan</think>\n\nA red fox."), QStringLiteral("  <think>secret</think><thinking caps")}) {
                const QStringList each = shown(bench, kTextGenerate, raw, seen);
                for (const QString &text : each) {
                    QVERIFY2(!text.contains("<") || text.startsWith("<thinki"), qPrintable(text));
                    QVERIFY2(!text.contains("secret"), qPrintable(text));
                }
                QCOMPARE(each.last(), bench.outputs(kTextGenerate, raw)->value("text").text()); // explicit tags need no holding
            }
        // The chat template wrote the opening tag: nothing shows before the closing one, of a model that did so before and of one not known.
        const QString implicit = QStringLiteral("The user wants a fox.\n</think>\n\nA red fox.");
        for (const QStringList &each : {shown(bench, kTextGenerate, implicit), shown(bench, kTextGenerate, implicit, {0, 1}),
                                        shown(bench, kTextGenerate, implicit, {0}, false, "DeepSeek-R1:8b"), shown(bench, kEnhance, implicit)}) {
            for (const QString &text : each)
                QVERIFY2(QStringLiteral("A red fox.").startsWith(text), qPrintable(text));
            QCOMPARE(each.last(), QStringLiteral("A red fox."));
        }
        // A server that gives the thinking apart (reasoning_content) has none of it in the words.
        QCOMPARE(shown(bench, kTextGenerate, "A red fox.", {}, true).first(), QStringLiteral("A"));
    }

    // An answer is held while it is not known whether the model's answers here hold thinking, and the face says that it is written.
    void anAnswerIsHeldUntilTheModelIsKnown() {
        Bench bench;
        JobStatus status;
        status.text = QStringLiteral("A red fox");
        const auto writing = [&](const QString &model, const QList<double> &seen) {
            JobRequest request;
            request.model = handle(model);
            return *bench.kernel(kTextGenerate)->writing(request, status, seen);
        };
        QCOMPARE(writing("plain", {}).stage, QStringLiteral("writing"));
        QCOMPARE(writing("plain", {}).text, QString());
        QCOMPARE(writing("plain", {0}).text, QStringLiteral("A red fox"));
        QCOMPARE(writing("plain", {0}).stage, QString());
        QCOMPARE(writing("plain", {0, 1}).stage, QStringLiteral("thinking"));
        QCOMPARE(writing("plain", {0, 1, 0}).text, QStringLiteral("A red fox")); // one answer that quoted the tag stops nothing for good
        QCOMPARE(writing("DeepSeek-R1:8b", {}).stage, QStringLiteral("thinking")); // its name is a hint to hold: two such answers, not one
        QCOMPARE(writing("DeepSeek-R1:8b", {0}).text, QString());
        QCOMPARE(writing("DeepSeek-R1:8b", {1, 0, 0}).text, QStringLiteral("A red fox"));
    }

    void whatAFinishedAnswerTellsOfTheModel() {
        Bench bench;
        const auto told = [&](const QString &raw, const QJsonObject &stats = {}) {
            return bench.kernel(kTextGenerate)->thoughtUnmarked(JobResult{QJsonObject{{"text", raw}}, {}, stats});
        };
        QCOMPARE(told("Hm, a fox.</think>A red fox."), std::optional<bool>(true));
        QCOMPARE(told("A red fox."), std::optional<bool>(false));
        QCOMPARE(told("Use <think> and </think> tags."), std::optional<bool>(false));
        QCOMPARE(told("<think>x</think>A red fox."), std::optional<bool>()); // in tags: needs no holding, tells nothing of one without
        QCOMPARE(told("A red fox.", {{"reasoned", true}}), std::optional<bool>());
        QCOMPARE(told("The user wants a", {{"cut", true}}), std::optional<bool>()); // cut off: it may be thinking that never ended
        QCOMPARE(told("Hm.</think>A red", {{"cut", true}}), std::optional<bool>(true));
        QCOMPARE(told("  "), std::optional<bool>());
    }

    // What shows only grows, and ends as the answer; a tag or a label that turns out to be none shows then.
    void whatShowsGrowsIntoTheAnswer() {
        Bench bench;
        struct Case { QString id, raw; };
        for (const Case &c : {Case{kTextGenerate, "Use <b> and </b>, or < 3 and </thin air."}, Case{kTextGenerate, "Use <think> and </think> tags."},
                              Case{kEnhance, "Enhanced prompt: A red fox in deep snow."}, Case{kEnhance, "Here is a lighthouse at dusk: waves break below."},
                              Case{kEnhance, "<think>x</think>**Prompt:**\nA red fox."}}) {
            QString before;
            for (const QString &text : shown(bench, c.id, c.raw, {0})) {
                QVERIFY2(text.startsWith(before), qPrintable(before + " -> " + text));
                before = text;
            }
            QCOMPARE(before, bench.outputs(c.id, c.raw)->value("text").text());
        }
    }

    // Looking at what may be shown costs little whatever the model writes: a flood of blanks after a label made the pattern backtrack. The
    // cost is compared with that of plain words of the same size, so the machine's speed is not in it.
    void aFloodOfBlanksCostsNoMoreThanWords() {
        Bench bench;
        const auto cost = [&](const QString &text) {
            JobStatus status;
            status.text = text;
            QElapsedTimer clock;
            clock.start();
            for (int i = 0; i < 5; ++i)
                bench.kernel(kEnhance)->writing({}, status, {0});
            return double(clock.nsecsElapsed());
        };
        const double words = cost(QStringLiteral("a fox ").repeated(40000));
        QVERIFY2(cost(QStringLiteral("prompt") + QString(240000, u' ') + u'x') < 20 * words + 5e6, "blanks after a label's word");
        QVERIFY2(cost(QStringLiteral("x") + QString(240000, u'\n') + u'x') < 20 * words + 5e6, "blanks in an answer");
    }

    // --- end to end ---

    static QByteArray piece(const QString &text) {
        return "data: " + compact({{"choices", QJsonArray{QJsonObject{{"delta", QJsonObject{{"content", text}}}}}}}) + "\n\n";
    }

    static void writeFlow(const FakeMachine &machine, int seed) {
        const QJsonObject nodes{{"write", QJsonObject{{"type", kTextGenerate}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"prompt", "fox"}, {"seed", seed}}}}},
                                {"show", QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "write.text"}}}}}}}};
        writeFile(machine.file("flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}));
    }

    // Whether the command line has said so far that the answer is being written (held) or shown its first words. With --json it is a
    // node.text line: a node.progress line names the stage "writing" too, before any node.text, and the answer's end fed then left none.
    static bool shows(const QByteArray &seen, bool asJson, bool held) {
        if (!held)
            return seen.contains("A red");
        if (!asJson)
            return seen.contains("(writing");
        for (const QByteArray &line : seen.split('\n'))
            if (line.contains("\"event\":\"node.text\"") && line.contains("\"stage\":\"writing\""))
                return true;
        return false;
    }

    // `fugue run` shows the answer as it comes: node.text lines on stdout with --json (applied in order they end as the answer), words on
    // stderr without, with nothing in them that drives a terminal, and stdout the run's events as before. The run keeps no part of it. A
    // model's first answer is held (each run is a process of its own: what the answer was like is kept in the state folder).
    void theCommandLineShowsTheAnswerAsItIsWritten() {
        const QString words = QStringLiteral("A red fox\nin \x1b[31msnow\u009b2J.");
        FakeMachine machine({});
        int seed = 0;
        const auto run = [&](bool asJson, bool held) {
            machine.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
                HttpResponse open{200, {}, "text/event-stream"};
                open.stream = true;
                return open;
            });
            writeFlow(machine, ++seed);
            int step = 0;
            const auto feed = [&](const QByteArray &out, const QByteArray &err) {
                const QByteArray &seen = asJson ? out : err;
                if (step == 0 && machine.server.openStreams() == 1) {
                    machine.server.push(piece(words.left(5)));
                    ++step;
                } else if (step == 1 && shows(seen, asJson, held)) { // while the model still writes
                    if (held)
                        QVERIFY(!seen.contains("A red"));
                    machine.server.push(piece(words.mid(5)) + "data: [DONE]\n\n");
                    machine.server.endStreams();
                    ++step;
                }
            };
            QStringList args{"run", machine.file("flow.fugue"), "--wait"};
            if (asJson)
                args << "--json";
            QCOMPARE(machine.fugue(args, feed), 0);
            QCOMPARE(step, 2);
            QVERIFY(!machine.out.contains('\x1b') && !machine.out.contains("\xc2\x9b"));
            QVERIFY(!machine.err.contains('\x1b') && !machine.err.contains("\xc2\x9b"));
            QString text, id;
            int updates = 0;
            for (const QByteArray &line : machine.out.trimmed().split('\n')) {
                const QJsonObject event = QJsonDocument::fromJson(line).object();
                QVERIFY2(!event.isEmpty(), line.constData()); // every stdout line is an event, as before
                id = event.value("run").toString();
                if (event.value("event") == QLatin1String("node.text")) {
                    ++updates;
                    QCOMPARE(event.value("node").toString(), QStringLiteral("write"));
                    text = (event.value("reset").toBool() ? QString() : text) + event.value("text").toString();
                } else if (event.value("event") == QLatin1String("node.done") && event.value("node") == QLatin1String("write")) {
                    QCOMPARE(event.value("outputs").toObject().value("text").toString(), words);
                }
            }
            if (asJson) {
                QVERIFY(updates >= 2);
                QCOMPARE(text, words);
                QVERIFY2(!machine.err.contains("red fox"), machine.err.constData());
            } else {
                QCOMPARE(updates, 0);
                QVERIFY2(machine.err.contains(QByteArray("[write]\n") + (held ? "(writing\xe2\x80\xa6)\n" : "") + "A red fox\nin  [31msnow 2J."), machine.err.constData());
            }
            QVERIFY(QFileInfo::exists(machine.file("cache/fugue/runs/" + id + "/events.jsonl")));
            QVERIFY(!QFileInfo::exists(machine.file("cache/fugue/runs/" + id + "/live.jsonl")));
            // The events again later: as safe to look at.
            QCOMPARE(machine.fugue({"runs", "events", id}), 0);
            QVERIFY(machine.out.contains("node.done") && !machine.out.contains("\xc2\x9b"));
            QCOMPARE(machine.fugue({"runs", "events", id, "--json"}), 0);
            QVERIFY(machine.out.contains("node.done") && !machine.out.contains("\xc2\x9b"));
            QCOMPARE(machine.fugue({"runs", "result", id}), 0);
            QVERIFY(machine.out.contains("red fox") && !machine.out.contains("\xc2\x9b"));
        };
        run(false, true);
        run(true, false);
        run(false, false);
        QVERIFY(QFile::remove(machine.file("state/fugue/run_times.json"))); // not known, as a file that cannot be read: held
        writeFile(machine.file("state/fugue/run_times.json"), "{ not json");
        run(true, true);
    }

    // A model whose thinking opens in its template, on a server that takes no thinking switch: not a word of it in any run, the first included.
    void theThinkingOfAModelThatMarksNothingShowsInNoRun() {
        FakeMachine machine({});
        machine.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            HttpResponse open{200, {}, "text/event-stream"};
            open.stream = true;
            return open;
        });
        for (int seed = 1; seed <= 3; ++seed) {
            writeFlow(machine, seed);
            int step = 0;
            QElapsedTimer thinking;
            QCOMPARE(machine.fugue({"run", machine.file("flow.fugue"), "--wait", "--json"}, [&](const QByteArray &, const QByteArray &) {
                if (step == 0 && machine.server.openStreams() == 1) {
                    machine.server.push(piece("the secret plan"));
                    thinking.start();
                    ++step;
                } else if (step == 1 && thinking.elapsed() > 250) { // long enough for a follower to have read it
                    machine.server.push(piece("</think>A red fox.") + "data: [DONE]\n\n");
                    machine.server.endStreams();
                    ++step;
                }
            }), 0);
            QCOMPARE(step, 2);
            QVERIFY2(!machine.out.contains("secret") && !machine.err.contains("secret"), machine.out.constData());
            QVERIFY(machine.out.contains("A red fox."));
        }
    }

    // Enhance Prompt feeds Generate Image: the image server gets the cleaned answer.
    // --- Prompt Skill (14.2) ---

    void promptSkillSendsTheWholeSkillAndThePicturesInOrder() {
        Bench bench;
        const QString skill = writeSkill(bench.file("skills"), "poster", "Fill the canvas.");
        writeFile(skill + "/scripts/run.sh", "echo never");
        const Value one = bench.image(writePng(bench.file("one.png"), 64, 64));
        const Value two = bench.image(writePng(bench.file("two.png"), 2048, 1024));
        const Result<JobRequest> made = bench.request(
            kSkill, {{"skill", skill}, {"description", "A fox."}, {"pictures", Value::list({one, two})}});
        QVERIFY2(made.ok(), qPrintable(made.ok() ? QString() : made.error().message));
        QCOMPARE(made->params.value("prompt").toString(), QStringLiteral("A fox."));
        QCOMPARE(made->params.value("thinking").toBool(), false);
        const QString system = made->params.value("system").toString();
        QVERIFY(system.indexOf("===== SKILL.md =====") > 0);
        QVERIFY(system.indexOf("Be brief.") > system.indexOf("===== SKILL.md ====="));
        QVERIFY(system.indexOf("Fill the canvas.") > system.indexOf("===== references/layout.md ====="));
        QVERIFY(!system.contains("echo never"));
        const QJsonArray images = made->inputs.value("images").toArray();
        QCOMPARE(images.size(), 2);
        QCOMPARE(sizeOf(images.at(1).toObject().value("path").toString()), QSize(1024, 512));
        QVERIFY(!made->inputs.contains("image"));

        const Result<JobRequest> refused = bench.request(
            kSkill, {{"skill", skill}, {"description", "A fox."}, {"pictures", Value::list({one})}},
            selection({{"input", QJsonArray{"text"}}}));
        QVERIFY(!refused.ok());
        QCOMPARE(refused.error().input, QStringLiteral("pictures"));
        QVERIFY(refused.error().message.contains("does not take images"));
        QVERIFY(bench.request(kSkill, {{"skill", skill}, {"description", "A fox."}}, selection({{"input", QJsonArray{"text"}}})).ok());
    }

    void aSkillThatCannotBeReadSafelyIsRefused() {
        Bench bench;
        writeFile(bench.file("secret.txt"), "not part of any skill");
        const auto refusal = [&bench](const QString &folder) {
            const Result<JobRequest> made = bench.request(kSkill, {{"skill", folder}, {"description", "x"}});
            return made.ok() ? QString() : made.error().code + ": " + made.error().message;
        };
        const QString out = writeSkill(bench.file("skills"), "linked", "ok");
        QVERIFY(QFile::link(bench.file("secret.txt"), out + "/references/secret.txt"));
        QVERIFY(refusal(out).startsWith("skill_invalid: "));
        QVERIFY(refusal(out).contains("leads out"));
        const QString binary = writeSkill(bench.file("skills"), "binary", QByteArray("a\0b", 3));
        QVERIFY(refusal(binary).contains("not a UTF-8 text file"));
        const QString big = writeSkill(bench.file("skills"), "big", QByteArray(200 * 1024, 'a'));
        QVERIFY(refusal(big).contains("over"));
        writeFile(bench.file("skills/plain/SKILL.md"), "No frontmatter.");
        QVERIFY(refusal(bench.file("skills/plain")).contains("frontmatter"));
        QVERIFY(refusal(bench.file("skills/none")).startsWith("skill_invalid: "));
    }

    void aRunSendsTheSkillAndPicturesAndKeepsTheResultUntilTheSkillChanges() {
        FakeMachine machine("A red fox in deep snow.");
        writeSkill(machine.file("skills"), "poster", "Fill the canvas.");
        QDir().mkpath(machine.file("inputs"));
        writePng(machine.file("inputs/a.png"), 32, 32);
        writePng(machine.file("inputs/b.png"), 48, 48);
        const auto node = [](const QString &type, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
        };
        const QJsonObject nodes{
            {"a", node("fugue/load-image", {{"file", "inputs/a.png"}})},
            {"b", node("fugue/load-image", {{"file", "inputs/b.png"}})},
            {"write", node(kSkill, {{"skill", "poster"}, {"description", "fox"},
                                    {"pictures", QJsonArray{QJsonObject{{"from", "a.image"}}, QJsonObject{{"from", "b.image"}}}}})},
            {"preview", node("fugue/preview", {{"value", QJsonObject{{"from", "write.text"}}}})}};
        writeFile(machine.file("flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}));
        const QStringList run{"run", machine.file("flow.fugue"), "--wait", "--json"};
        const auto asked = [&machine] { return machine.server.requestsTo("POST", "/v1/chat/completions").size(); };

        QCOMPARE(machine.fugue(run), 0);
        const QJsonArray messages = machine.sent("/v1/chat/completions").value("messages").toArray();
        QVERIFY(messages.first().toObject().value("content").toString().contains("Fill the canvas."));
        const QJsonArray content = messages.last().toObject().value("content").toArray();
        QStringList parts;
        for (const QJsonValue &part : content)
            parts << (part.toObject().value("type") == "text" ? part.toObject().value("text").toString() : QStringLiteral("(image)"));
        QCOMPARE(parts, (QStringList{"Picture 1:", "(image)", "Picture 2:", "(image)", "fox"}));
        QCOMPARE(asked(), 1);

        QCOMPARE(machine.fugue(run), 0);
        QCOMPARE(asked(), 1); // from the cache
        writeFile(machine.file("skills/poster/references/layout.md"), "Leave a margin.");
        QCOMPARE(machine.fugue(run), 0);
        QCOMPARE(asked(), 2);
    }

    // The result is keyed by what the skill holds, not by where it is: a copy of a built-in one runs from the cache.
    void aCopyOfABuiltInSkillKeepsTheResultUntilItChanges() {
        FakeMachine machine("A red fox.");
        const auto node = [](const QString &type, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
        };
        const QJsonObject nodes{{"write", node(kSkill, {{"skill", "h3-image-new-picture"}, {"description", "fox"}})},
                                {"preview", node("fugue/preview", {{"value", QJsonObject{{"from", "write.text"}}}})}};
        writeFile(machine.file("flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}));
        const QStringList run{"run", machine.file("flow.fugue"), "--wait", "--json"};
        const auto asked = [&machine] { return machine.server.requestsTo("POST", "/v1/chat/completions").size(); };

        QCOMPARE(machine.fugue(run), 0);
        // The run records where the skill came from and what it held, on the node's event and in run.json, and remembers it.
        QByteArray done;
        for (const QByteArray &line : machine.out.split('\n'))
            if (line.contains("\"node.done\"") && line.contains("\"write\""))
                done = line;
        const QJsonObject used = QJsonDocument::fromJson(done).object().value("skills").toObject().value("skill").toObject();
        QCOMPARE(used.value("name").toString(), QString("h3-image-new-picture"));
        QCOMPARE(used.value("source").toString(), QString("built-in"));
        QCOMPARE(used.value("version").toString(), skillHash(*readSkill(*findSkill({}, "h3-image-new-picture"))));
        QVERIFY(used.contains("fugue"));
        QDirIterator states(machine.file("cache"), {"run.json"}, QDir::Files, QDirIterator::Subdirectories);
        QVERIFY(states.hasNext());
        QFile record(states.next());
        QVERIFY(record.open(QIODevice::ReadOnly));
        QVERIFY(record.readAll().contains(used.value("version").toString().toLatin1()));
        QVERIFY(QFileInfo(machine.file("state/fugue/skill-memory/texts/" + used.value("version").toString() + "/SKILL.md")).isFile());
        const Result<QString> copy = copySkillHere(machine.file(""), "h3-image-new-picture");
        QVERIFY(copy.ok());
        QCOMPARE(*copy, QString("h3-image-new-picture-2"));
        // The node points at the copy, as Copy to this workflow does.
        const QJsonObject mine{{"write", node(kSkill, {{"skill", *copy}, {"description", "fox"}})},
                               {"preview", nodes.value("preview")}};
        writeFile(machine.file("flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", mine}}}}));
        QCOMPARE(machine.fugue(run), 0);
        QCOMPARE(asked(), 1);
        writeFile(machine.file("skills/h3-image-new-picture-2/SKILL.md"), "---\nname: n\ndescription: d\n---\nShorter.");
        QCOMPARE(machine.fugue(run), 0);
        QCOMPARE(asked(), 2);
    }

    // A workflow and its folder may be a stranger's: `skill` is the name of a skill (its own, the person's or a built-in
    // one) and never a path, so no other folder of the person's is sent, whether a path or a link points at it.
    void aRunReadsNoSkillOutsideTheWorkflowsFolder() {
        FakeMachine machine("never");
        const QString secret = writeSkill(machine.home("/private/skills"), "secret", "TOPSECRET");
        QDir().mkpath(machine.file("flows/skills"));
        QVERIFY(QFile::link(secret, machine.file("flows/skills/linked")));
        const QStringList named{secret, "~/private/skills/secret", "../home/private/skills/secret", "skills/linked", "linked"};
        const auto run = [&machine](const QString &skill) {
            const auto node = [](const QString &type, const QJsonObject &inputs) {
                return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
            };
            // By a link too: what a node upstream writes is a stranger's as much as what the file says.
            const QJsonObject nodes{{"name", node("fugue/text", {{"text", skill}})},
                                    {"write", node(kSkill, {{"skill", QJsonObject{{"from", "name.text"}}}, {"description", "x"}})},
                                    {"preview", node("fugue/preview", {{"value", QJsonObject{{"from", "write.text"}}}})}};
            writeFile(machine.file("flows/flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}));
            return machine.fugue({"run", machine.file("flows/flow.fugue"), "--wait", "--json"});
        };
        for (const QString &skill : named) {
            QVERIFY2(run(skill) != 0, qPrintable(skill));
            QVERIFY2(machine.out.contains("skill_invalid"), qPrintable(skill + ": " + machine.out));
        }
        QCOMPARE(machine.server.requestsTo("POST", "/v1/chat/completions").size(), 0);
        writeSkill(machine.file("flows/skills"), "own", "ok");
        QCOMPARE(run("own"), 0);
    }

    void aSkillMayHoldThirtyTwoFilesAndSaysItsRealLimit() {
        Bench bench;
        const QString skill = writeSkill(bench.file("skills"), "many", "ok");
        for (int i = 0; i < 30; ++i)
            writeFile(skill + QStringLiteral("/references/r%1.md").arg(i), "r");
        const Result<Skill> full = readSkill(skill);
        QVERIFY2(full.ok(), qPrintable(full.ok() ? QString() : full.error().message));
        QCOMPARE(full->files.size(), kMaxSkillFiles);
        writeFile(skill + "/references/one-more.md", "r");
        QVERIFY(!readSkill(skill).ok());

        const QString big = writeSkill(bench.file("skills"), "big", QByteArray(100 * 1024, 'a'));
        writeFile(big + "/references/more.md", QByteArray(100 * 1024, 'a'));
        const Result<Skill> over = readSkill(big);
        QVERIFY(!over.ok());
        QVERIFY2(over.error().message.contains("over 128 KB"), qPrintable(over.error().message));
    }

    void anEnhancedPromptReachesTheImageModel() {
        FakeMachine machine("<think>ok</think>Prompt: \"A red fox curled up in deep snow at dusk, soft blue light.\"");
        const auto node = [](const QString &type, const QJsonObject &inputs) {
            return QJsonObject{{"type", type}, {"version", "1.0.0"}, {"inputs", inputs}};
        };
        const QJsonObject nodes{
            {"enhance", node(kEnhance, {{"prompt", "fox in snow"}, {"seed", 5}})},
            {"generate", node("fugue/generate-image", {{"prompt", QJsonObject{{"from", "enhance.text"}}}, {"seed", 1}})},
            {"preview", node("fugue/preview", {{"value", QJsonObject{{"from", "generate.image"}}}})}};
        writeFile(machine.file("flow.fugue"), compact(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}));

        QCOMPARE(machine.fugue({"run", machine.file("flow.fugue"), "--wait", "--json"}), 0);
        const QJsonObject chat = machine.sent("/v1/chat/completions");
        QCOMPARE(chat.value("model").toString(), QStringLiteral("qwen3.5-2b"));
        QCOMPARE(chat.value("seed").toInt(), 5);
        QCOMPARE(chat.value("messages").toArray().last().toObject().value("content").toString(), QStringLiteral("fox in snow"));
        QCOMPARE(machine.sent("/sdcpp/v1/img_gen").value("prompt").toString(),
                 QStringLiteral("A red fox curled up in deep snow at dusk, soft blue light."));
    }
};

QTEST_GUILESS_MAIN(TestTextGeneration)
#include "test_text_generation.moc"
