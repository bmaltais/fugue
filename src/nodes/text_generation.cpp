// Text Generate, Enhance Prompt, Describe Image, Prompt Skill and Style Blend (spec 14.2): the text nodes, served by a provider's
// text.generate (8.1). The kernels only translate (node_kernel.h): inputs to a JobRequest,
// and the JobResult's answer, cleaned, to outputs with the values actually used (3.3).

#include "nodes/kernels.h"

#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>

#include <vips/vips8>

#include "engine/media.h"
#include "engine/prompt_styles.h"
#include "engine/prompt_templates.h"
#include "engine/skills.h"
#include "engine/vips.h"

namespace fugue::nodes {

namespace {

const QString kTextGenerate = QStringLiteral("text.generate");

// A picture goes to the model at most this many pixels on a side: vision models read far
// fewer (Qwen-VL resizes to about a megapixel), and the whole file travels as base64.
constexpr int kLongestSide = 1024;

// The answer without the model's reasoning ahead of it: a leading <think> block, or everything
// up to a first closing tag with no opening before it (the chat template wrote the opening,
// Qwen3). Tags later in an answer are part of it.
QString withoutReasoning(QString text) {
    static const QRegularExpression block(QStringLiteral(R"(^\s*<think>.*?</think>)"),
                                          QRegularExpression::DotMatchesEverythingOption);
    text.remove(block);
    const qsizetype close = text.indexOf(QLatin1String("</think>"));
    if (close >= 0 && !text.left(close).contains(QLatin1String("<think>")))
        text = text.mid(close + 8);
    if (text.trimmed().startsWith(QLatin1String("<think>")))
        return {}; // cut off while still thinking
    return text.trimmed();
}

const QLatin1String kOpen("<think>"), kClose("</think>");

// A closing tag with no opening before it: the chat template wrote the opening, so what is ahead of it is thinking (or the answer quotes
// the tag, which nothing tells apart).
bool closesUnopened(const QString &text) {
    const qsizetype close = text.indexOf(kClose);
    return close >= 0 && !QStringView(text).first(close).contains(kOpen);
}

// A name that says the model thinks: a hint to hold its answers back, until two in a row (not one) had no thinking in them.
bool namedForThinking(const QString &model) {
    static const QRegularExpression named(QStringLiteral("(?:^|[^a-z])(?:r1|qwq|think|thinking|reasoner|reasoning)(?:[^a-z]|$)"),
                                          QRegularExpression::CaseInsensitiveOption);
    return named.match(model).hasMatch();
}

// What may be shown of an answer still being written: never a word of the model's thinking, also when a tag of it is cut in two.
// `hold`: the thinking may be in the text with no opening tag, so nothing shows before its end; `stage` then says so.
ProviderKernel::Writing shownSoFar(const QString &raw, bool hold, const QString &stage) {
    const QStringView start = QStringView(raw).trimmed();
    if (start.isEmpty())
        return {};
    if (hold && !start.startsWith(kOpen) && !raw.contains(kClose))
        return {{}, stage};
    QString shown = withoutReasoning(raw);
    if (shown.isEmpty())
        return {{}, start.startsWith(kOpen) ? QStringLiteral("thinking") : QString()};
    if (shown.size() < kOpen.size() && kOpen.startsWith(shown))
        return {}; // it may become the opening tag
    for (qsizetype n = std::min<qsizetype>(kClose.size() - 1, shown.size()); n > 0; --n)
        if (QStringView(shown).endsWith(kClose.first(n))) { // it may become the closing one
            shown.chop(n);
            shown = shown.trimmed();
            break;
        }
    return {shown, {}};
}

// A leading label of a prompt: "Enhanced prompt:", "Here is the prompt:".
const QRegularExpression &promptLabel() {
    static const QRegularExpression label(
        QStringLiteral(R"(^[*_#\s]*(?:(?:enhanced|improved|final|expanded|rewritten|new)\s+)?prompt\s*[*_]*\s*[:：]\s*[*_]*\s*|^here(?:'s|\x{2019}s| is)\s+(?:the|your|an?)\s+(?:\w+\s+)?prompt\b[^:\n]{0,30}:\s*)"),
        QRegularExpression::CaseInsensitiveOption);
    return label;
}

// The answer so far with no leading label, and nothing while its start may still turn into one. Only the start is looked at: a label is
// short, and the pattern backtracks for long over a flood of blanks.
QString withoutLabelSoFar(const QString &text) {
    constexpr qsizetype kStart = 200;
    const QString start = text.left(kStart);
    if (text.size() < kStart && promptLabel().match(start, 0, QRegularExpression::PartialPreferFirstMatch).hasPartialMatch())
        return {};
    return text.mid(promptLabel().match(start).capturedLength());
}

// Enhance Prompt's answer as a bare prompt: no leading label, no code fence, no quotes around the whole.
QString barePrompt(QString text) {
    static const QRegularExpression fence(QStringLiteral(R"(^```[a-z]*\s*([\s\S]*?)\s*```$)"));
    text = text.trimmed();
    text.remove(promptLabel());
    text = text.trimmed();
    if (const QRegularExpressionMatch fenced = fence.match(text); fenced.hasMatch())
        text = fenced.captured(1).trimmed();
    static const QList<std::pair<QChar, QChar>> quotes{{u'"', u'"'}, {u'\'', u'\''}, {u'“', u'”'},
                                                       {u'«', u'»'}, {u'`', u'`'}};
    for (const auto &[open, close] : quotes)
        if (text.size() >= 2 && text.front() == open && text.back() == close &&
            !text.mid(1, text.size() - 2).contains(close)) {
            text = text.mid(1, text.size() - 2).trimmed();
            break;
        }
    return text;
}

// Which node a TextKernel serves. Enhance Prompt and Describe Image share everything but the
// templates they read (a family each) and where the words come from: the person's idea, or the
// picture with a fixed question. Prompt Skill's instructions are a skill folder, and it takes several pictures.
enum class TextMode { Generate, Enhance, Describe, Skill, Blend };

// Style Blend's instructions: what the model does with the idea and the style's text (blendRequest).
const QString kBlendNew = QStringLiteral(
    "You write one prompt for an image model from an idea and a style. Describe the idea in that style, working the "
    "style into the description of the scene rather than adding it at the end. Keep every subject, how many there are "
    "of each, what they are doing, and any quoted text word for word. Add no subject, action or text of your own. "
    "Answer with the prompt alone: no preamble, no explanation, no quotes around it, no code fence.");
const QString kBlendEdit = QStringLiteral(
    "You write one instruction for an image editing model from a style instruction, what the edit must keep, and any "
    "further wishes. Say how to change the photo into the style, work the further wishes into it, and end with what "
    "stays unchanged. Keep every subject, how many there are of each, what they are doing, and any quoted text word "
    "for word. Add no change of your own. Answer with the instruction alone: no preamble, no explanation, no quotes "
    "around it, no code fence.");

QString blendSystem(const Values &inputs) {
    return styleUseOf(inputs.value(QStringLiteral("use")).text()) == StyleUse::Edit ? kBlendEdit : kBlendNew;
}

// The node's boxes, from the library when only the style is named.
StyleTexts blendTexts(const Values &inputs) {
    const auto text = [&inputs](const char *name) { return inputs.value(QLatin1String(name)).text(); };
    return resolvedStyle(text("style"), styleUseOf(text("use")), {text("description"), text("keep"), text("negative")});
}

// The idea and the style under their own names, an empty one left out.
QString blendRequest(const Values &inputs) {
    const auto text = [&inputs](const char *name) { return inputs.value(QLatin1String(name)).text().trimmed(); };
    const bool edit = styleUseOf(text("use")) == StyleUse::Edit;
    const QString prompt = text("prompt");
    const StyleTexts boxes = blendTexts(inputs);
    QString description = boxes.description.trimmed();
    const bool placed = description.contains(QLatin1String("{prompt}"));
    if (placed) // the idea sits in the style's own sentence
        description = composeStyled({prompt, description, {}, StyleUse::NewPicture});
    QStringList parts;
    const auto add = [&parts](const char *label, const QString &said) {
        if (!said.isEmpty())
            parts << QLatin1String(label) + QStringLiteral(": ") + said;
    };
    if (edit) {
        add("Style instruction", description);
        add("Keep", boxes.keep.trimmed());
        add("Further wishes", placed ? QString() : prompt);
    } else {
        add("Idea", placed && !description.isEmpty() ? QString() : prompt);
        add("Style", description);
    }
    return parts.join(QStringLiteral("\n\n"));
}

// What goes ahead of a skill's files in the system prompt.
const QString kSkillPreamble = QStringLiteral(
    "You write one finished prompt by following the skill below: its SKILL.md, then its reference files, each under its "
    "own name. All of them are here; you cannot open other files or run anything. Pictures sent with the request are "
    "labelled Picture 1, Picture 2 and so on, in order. Answer with the finished prompt alone: no preamble, no "
    "explanation, no code fence.");

QString skillSystem(const Skill &skill) {
    QString system = kSkillPreamble;
    for (const SkillFile &file : skill.files)
        system += QStringLiteral("\n\n===== %1 =====\n\n").arg(file.path) + QString::fromUtf8(file.bytes).trimmed();
    return system;
}

// What Describe Image asks about the picture; the template (its system prompt) says how to answer.
const QString kDescribeQuestion = QStringLiteral("Describe this picture.");

QStringList familiesOf(TextMode mode) {
    return mode == TextMode::Describe ? QStringList{QStringLiteral("describe")} : promptFamilies();
}

class TextKernel : public ProviderKernel {
public:
    explicit TextKernel(TextMode mode)
        : m_mode(mode), m_templated(mode == TextMode::Enhance || mode == TextMode::Describe), m_bare(mode != TextMode::Generate) {}

    // No properties: whether the model takes an image is checked in request(), because a model
    // of this machine does not say (omarchy provider) and must still be asked.
    Requirement requirement(const NodeType &, const Values &inputs) const override {
        Requirement requirement;
        requirement.capability = kTextGenerate;
        requirement.model = inputs.value(QStringLiteral("model")).json().toObject();
        return requirement;
    }

    // The template's instructions decide Enhance Prompt's answer and are read from files, so they are
    // part of the key: editing a template (or the person's file replacing one) is a new result.
    QString keyExtra(const Values &inputs) const override {
        if (m_mode == TextMode::Blend)
            return hashOf(blendSystem(inputs) + libraryKey(inputs));
        if (!m_templated)
            return {};
        const QString style = inputs.value(QStringLiteral("style")).text();
        const PromptTemplates templates = PromptTemplates::load();
        const PromptTemplate *chosen = templates.find(style);
        if (!chosen || !familiesOf(m_mode).contains(chosen->family))
            return {};
        return hashOf(systemPrompt(*chosen, {}));
    }

    // A skill that cannot be read shows on the node before a run.
    Errors check(const NodeContext &context) const override {
        if (m_mode != TextMode::Skill || !context.inputs.contains(QStringLiteral("skill")))
            return {};
        const Result<Skill> skill = skillOf(context);
        return skill ? Errors() : skill.errors();
    }

    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        if (const std::optional<Error> unknown = m_mode == TextMode::Blend ? unknownStyle(context.inputs) : std::nullopt)
            return *unknown;
        if (m_mode == TextMode::Blend && context.input(QStringLiteral("prompt")).text().trimmed().isEmpty()
            && blendTexts(context.inputs).description.trimmed().isEmpty())
            return makeError(QStringLiteral("node_failed"),
                             QStringLiteral("Style Blend has nothing to work on: Prompt and Description are both empty."),
                             QStringLiteral("Type a prompt, or pick a style."));
        JobRequest request;
        request.capability = kTextGenerate;
        request.model = selection.model.handle;
        QJsonObject &params = request.params;
        const QString words = m_mode == TextMode::Skill ? QStringLiteral("description") : QStringLiteral("prompt");
        params.insert(QStringLiteral("prompt"), m_mode == TextMode::Describe ? kDescribeQuestion
                                                : m_mode == TextMode::Blend  ? blendRequest(context.inputs)
                                                                             : context.input(words).text());
        QString system;
        if (m_mode == TextMode::Blend) {
            system = blendSystem(context.inputs);
        } else if (m_mode == TextMode::Skill) {
            const Result<Skill> skill = skillOf(context);
            if (!skill)
                return skill.errors();
            system = skillSystem(skill.value());
        } else if (m_templated) {
            const Result<QString> made = enhanceSystem(context);
            if (!made)
                return made.errors();
            system = made.value();
        } else {
            system = context.input(QStringLiteral("system")).text();
        }
        if (!system.isEmpty())
            params.insert(QStringLiteral("system"), system);
        for (const QString &key : {QStringLiteral("seed"), QStringLiteral("max_tokens"), QStringLiteral("temperature")}) {
            const Value given = context.input(key);
            if (!given.isEmpty())
                params.insert(key, given.json());
        }
        // Enhance Prompt and Style Blend never think: Qwen3.5 2B on the DGX spent its whole default answer
        // (4096 tokens) reasoning about a fox and wrote nothing; without it, 41 tokens.
        params.insert(QStringLiteral("thinking"),
                      !m_templated && m_mode != TextMode::Blend && context.input(QStringLiteral("thinking")).json().toBool());

        const int longest = selection.model.limits.value(QStringLiteral("max_tokens")).toInt(0);
        if (longest > 0 && params.value(QStringLiteral("max_tokens")).toInt(0) > longest)
            return makeInputError(QStringLiteral("value_out_of_range"), QStringLiteral("max_tokens"),
                                  QStringLiteral("%1 answers with at most %2 tokens, not %3.")
                                      .arg(modelName(selection))
                                      .arg(longest)
                                      .arg(params.value(QStringLiteral("max_tokens")).toInt()),
                                  QStringLiteral("Ask for a shorter answer, or leave it unset."));

        const bool one = (m_mode == TextMode::Generate || m_mode == TextMode::Describe) && context.inputs.contains(QStringLiteral("image"));
        const QList<Value> several = m_mode == TextMode::Skill ? itemsOf(context.input(QStringLiteral("pictures"))) : QList<Value>();
        if (!one && several.isEmpty())
            return request;
        const QString input = one ? QStringLiteral("image") : QStringLiteral("pictures");
        const QJsonValue accepted = selection.model.properties.value(QStringLiteral("input"));
        if (accepted.isArray() && !accepted.toArray().contains(QStringLiteral("image")))
            return makeInputError(QStringLiteral("capability_unavailable"), input,
                                  QStringLiteral("%1 does not take images.").arg(modelName(selection)),
                                  one ? QStringLiteral("Pick a model that reads images, or remove the image.")
                                      : QStringLiteral("Pick a model that reads images, or remove the pictures."));
        if (!initVips())
            return vipsUnavailable();
        QJsonArray images;
        for (const Value &picture : one ? QList<Value>{context.input(input)} : several) {
            const QString name = one ? QStringLiteral("image.png") : QStringLiteral("picture-%1.png").arg(images.size() + 1);
            Result<QJsonObject> image = QJsonObject();
            try {
                image = fitted(picture.media(), QDir(context.workDir).filePath(name));
            } catch (const vips::VError &error) {
                Error unreadable = vipsError(error, QStringLiteral("media_unreadable"));
                unreadable.message = QStringLiteral("Cannot prepare the image: %1").arg(unreadable.message);
                return unreadable;
            }
            if (!image)
                return image.errors();
            images.append(image.value());
        }
        // `image` is one picture, sent as it always was; `images` are several, which the provider labels in order (8.1).
        if (one)
            request.inputs.insert(QStringLiteral("image"), images.first());
        else
            request.inputs.insert(QStringLiteral("images"), images);
        return request;
    }

    Result<Values> outputs(const NodeContext &context, const Selection &selection, const JobResult &result) override {
        QString text = withoutReasoning(result.outputs.value(QStringLiteral("text")).toString());
        if (m_bare)
            text = barePrompt(text);
        if (text.isEmpty())
            return makeError(QStringLiteral("node_failed"), QStringLiteral("%1 gave an empty answer.").arg(modelName(selection)),
                             QStringLiteral("Run it again, or allow a longer answer: a thinking model can use it all up."));
        const QJsonValue seed = result.used.value(QStringLiteral("seed"));
        const QJsonObject model = result.used.value(QStringLiteral("model")).toObject();
        Values values{{QStringLiteral("text"), Value(text)},
                      {QStringLiteral("seed"), seed.isDouble() ? Value(seed) : context.input(QStringLiteral("seed"))},
                      {QStringLiteral("model"), Value(model.isEmpty() ? selection.model.handle : model)}};
        if (m_mode == TextMode::Blend)
            values.insert(QStringLiteral("negative"), Value(blendTexts(context.inputs).negative));
        return values;
    }

    std::optional<Writing> writing(const JobRequest &request, const JobStatus &status, const QList<double> &seen) const override {
        if (status.text.isEmpty())
            return Writing{{}, status.stage == QLatin1String("thinking") ? status.stage : QString()};
        // Shown as it comes once the model's last answer here had no unmarked thinking (the last two, when its name says it thinks).
        const bool named = namedForThinking(request.model.value(QStringLiteral("name")).toString());
        const qsizetype needed = named ? 2 : 1;
        const bool plain = seen.size() >= needed && std::all_of(seen.cend() - needed, seen.cend(), [](double thought) { return thought == 0; });
        const bool thinks = !seen.isEmpty() && seen.last() != 0;
        Writing shown = shownSoFar(status.text, !status.reasoned && !plain, thinks || named ? QStringLiteral("thinking") : QStringLiteral("writing"));
        if (m_bare)
            shown.text = withoutLabelSoFar(shown.text);
        return shown;
    }

    // Thinking that came apart, or in tags of its own, tells nothing: that needs no holding. Nor does an answer cut off at its longest with no
    // tag in it: that may be thinking that never ended.
    std::optional<bool> thoughtUnmarked(const JobResult &result) const override {
        const QString raw = result.outputs.value(QStringLiteral("text")).toString();
        if (result.stats.value(QStringLiteral("reasoned")).toBool() || QStringView(raw).trimmed().isEmpty() || QStringView(raw).trimmed().startsWith(kOpen))
            return std::nullopt;
        if (closesUnopened(raw))
            return true;
        if (result.stats.value(QStringLiteral("cut")).toBool())
            return std::nullopt;
        return false;
    }

private:
    static QString hashOf(const QString &text) {
        return QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
    }

    static QList<Value> itemsOf(const Value &value) {
        if (value.isList())
            return value.items();
        return value.isEmpty() ? QList<Value>() : QList<Value>{value};
    }

    static Result<Skill> skillOf(const NodeContext &context) {
        Result<Skill> skill = readSkill(context.input(QStringLiteral("skill")).text());
        if (!skill) {
            Error error = skill.error();
            error.input = QStringLiteral("skill");
            return error;
        }
        return skill;
    }

    // The instructions of the chosen template (data: engine/prompt_templates.h, src/prompts) and
    // the options. ComfyUI's enhancer nodes report a chatty answer ("Here is your prompt: ..."), so
    // every template asks for the prompt alone, and outputs() strips what slips through.
    Result<QString> enhanceSystem(const NodeContext &context) const {
        const QString style = context.input(QStringLiteral("style")).text();
        const PromptTemplates templates = PromptTemplates::load();
        const PromptTemplate *chosen = templates.find(style);
        if (!chosen || !familiesOf(m_mode).contains(chosen->family))
            return makeInputError(QStringLiteral("value_not_in_choices"), QStringLiteral("style"),
                                  QStringLiteral("There is no prompt style \"%1\".").arg(style),
                                  QStringLiteral("Choose among: %1.").arg(templates.ids(familiesOf(m_mode)).join(QStringLiteral(", "))));
        PromptOptions options;
        options.language = context.input(QStringLiteral("language")).text();
        options.durationSeconds = context.input(QStringLiteral("duration")).json().toInt();
        options.instructions = context.input(QStringLiteral("instructions")).text();
        return systemPrompt(*chosen, options);
    }

    // The picture to send, {path, format}: as it is when it is a PNG or JPEG standing upright
    // within the square, else shrunk to fit it (never enlarged) and written as an 8-bit RGB PNG
    // to `path`. The format is the one read from the bytes (MediaHandle), not the file's name.
    static Result<QJsonObject> fitted(const MediaHandle &image, const QString &path) {
        const bool small = image.width() <= kLongestSide && image.height() <= kLongestSide;
        if (small && image.hasFile() &&
            (image.format() == QLatin1String("png") || image.format() == QLatin1String("jpeg"))) {
            vips::VImage header = vips::VImage::new_from_file(QFile::encodeName(image.path()).constData());
            if (header.get_typeof("orientation") == 0 || header.get_int("orientation") == 1)
                return QJsonObject{{"path", image.path()}, {"format", image.format()}};
        }
        const auto options = [] {
            return vips::VImage::option()->set("height", kLongestSide)->set("size", VIPS_SIZE_DOWN);
        };
        vips::VImage shrunk;
        if (image.hasFile()) {
            shrunk = vips::VImage::thumbnail(QFile::encodeName(image.path()).constData(), kLongestSide, options());
        } else {
            const Result<vips::VImage> decoded = image.image();
            if (!decoded)
                return decoded.errors();
            shrunk = eightBitIfWorking(decoded.value()).thumbnail_image(kLongestSide, options());
        }
        shrunk = shrunk.colourspace(VIPS_INTERPRETATION_sRGB);
        if (shrunk.bands() > 3)
            shrunk = shrunk.extract_band(0, vips::VImage::option()->set("n", 3));
        shrunk.cast(VIPS_FORMAT_UCHAR).write_to_file(QFile::encodeName(path).constData());
        return QJsonObject{{"path", path}, {"format", "png"}};
    }

    static QString modelName(const Selection &selection) { return selection.model.handle.value("name").toString(); }

    const TextMode m_mode;
    const bool m_templated; // reads a prompt template (Enhance Prompt, Describe Image)
    const bool m_bare;      // the answer is a bare prompt: no label, fence or quotes around it
};

} // namespace

void addTextGenerationKernels(Kernels &kernels) {
    kernels.add(QStringLiteral("fugue/text-generate"), std::make_shared<TextKernel>(TextMode::Generate));
    kernels.add(QStringLiteral("fugue/enhance-prompt"), std::make_shared<TextKernel>(TextMode::Enhance));
    kernels.add(QStringLiteral("fugue/describe-image"), std::make_shared<TextKernel>(TextMode::Describe));
    kernels.add(QStringLiteral("fugue/prompt-skill"), std::make_shared<TextKernel>(TextMode::Skill));
    kernels.add(QStringLiteral("fugue/style-blend"), std::make_shared<TextKernel>(TextMode::Blend));
}

} // namespace fugue::nodes
