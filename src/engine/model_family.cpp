#include "engine/model_family.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QRegularExpression>

#include <utility>

namespace fugue {

namespace {

struct Rule {
    QStringList kinds; // the resource types it applies to (the part after the "/")
    QString name;
    QRegularExpression pattern; // against the file name, case-insensitive
};

QRegularExpression re(const QString &pattern) {
    return QRegularExpression(pattern, QRegularExpression::CaseInsensitiveOption);
}

// First match wins, so a more specific rule goes above a general one.
const QList<Rule> &rules() {
    static const QStringList image{QStringLiteral("diffusion-model"), QStringLiteral("checkpoint")};
    static const QList<Rule> table{
        {image, QStringLiteral("FLUX.2 Klein 9B"), re(QStringLiteral("flux[-_.]?2.*klein.*9b"))},
        {image, QStringLiteral("FLUX.2 Klein 4B"), re(QStringLiteral("flux[-_.]?2.*klein.*4b"))},
        // Krea 2 (#684), Turbo and Raw: one architecture, so one family; the files are told apart by their stem.
        {image, QStringLiteral("Krea 2"), re(QStringLiteral("krea[-_ ]?2"))},
        {image, QStringLiteral("Z-Image"), re(QStringLiteral("z[-_]?image"))},
        {image, QStringLiteral("Ming-Image"), re(QStringLiteral("ming[-_]?image"))},
        // Ideogram 4.6 Dev: the GGUF (leejet) and the INT8 ConvRot file are one family; "[-_.]" because the catalog passes its stem (ideogram-4-6).
        {image, QStringLiteral("Ideogram 4.6"), re(QStringLiteral("ideogram[-_ ]?4[-_.]?6"))},
        {image, QStringLiteral("Qwen-Image"), re(QStringLiteral("qwen[-_]?image"))},
        // MiniMax H3: the image model (text to image and reference edits) above the video one, whose pattern also matches it.
        {image, QStringLiteral("MiniMax H3 Image"), re(QStringLiteral("minimax[-_]?h3[-_]?image|p[-_]?h3[-_]?image"))},
        {image, QStringLiteral("MiniMax H3"), re(QStringLiteral("minimax[-_]?h3"))},
        {image, QStringLiteral("Wan 2.2"), re(QStringLiteral("wan[-_]?2[._]?2"))},
        {image, QStringLiteral("Wan 2.1"), re(QStringLiteral("wan[-_]?2[._]?1"))},
        {image, QStringLiteral("FLUX.1"), re(QStringLiteral("flux[-_.]?1"))},
        // Text encoders (#370): the LLM a diffusion model reads. #369's templates name none of these.
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3.5 9B"), re(QStringLiteral("qwen[-_]?3[._]?5.*9b"))},
        // Qwen3-VL 32B (MiniMax H3's encoder) and 8B (Qwen Image 2.1's): above Qwen3 8B, whose pattern also matches qwen3vl_8b_*.
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3-VL 32B"), re(QStringLiteral("qwen[-_]?3[-_]?vl.*32b"))},
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3-VL 8B"), re(QStringLiteral("qwen[-_]?3[-_]?vl.*8b"))},
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3 8B"), re(QStringLiteral("qwen[-_]?3.*8b"))},
        // Krea 2 reads Qwen3-VL 4B (#684): above Qwen3 4B, whose pattern also matches qwen3vl_4b_*.
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3-VL 4B"), re(QStringLiteral("qwen[-_]?3[-_]?vl.*4b"))},
        {{QStringLiteral("text-encoder")}, QStringLiteral("Qwen3 4B"), re(QStringLiteral("qwen[-_]?3.*4b"))},
        {{QStringLiteral("seedvr2-model")}, QStringLiteral("SeedVR2"), re(QStringLiteral(""))},
        {{QStringLiteral("upscale-model")}, QStringLiteral("Real-ESRGAN"), re(QStringLiteral("esrgan"))},
        {{QStringLiteral("birefnet-model")}, QStringLiteral("BiRefNet"), re(QStringLiteral(""))},
        {{QStringLiteral("sam2-model")}, QStringLiteral("SAM 2.1"), re(QStringLiteral(""))},
        {{QStringLiteral("grounding-dino-model")}, QStringLiteral("GroundingDINO"), re(QStringLiteral(""))},
        {{QStringLiteral("lama-model")}, QStringLiteral("LaMa"), re(QStringLiteral(""))},
        {{QStringLiteral("depth-anything-model")}, QStringLiteral("Depth Anything"), re(QStringLiteral(""))},
    };
    return table;
}

} // namespace

QString modelFamily(const QString &resource, const QString &name) {
    const QString kind = resource.section(QLatin1Char('/'), -1);
    for (const Rule &rule : rules())
        if (rule.kinds.contains(kind) && rule.pattern.match(name).hasMatch())
            return rule.name;
    return {};
}

QString engineFamilyName(const QString &engineName) {
    // The engine's names are in src/model/integrations/*.cpp of stable-diffusion.cpp (`definition.name`). Matched whole, case-insensitively.
    // Where the engine cannot tell what the table can (FLUX.2 Klein 4B from 9B, Wan 2.1 from 2.2), the name stays at the family's width.
    static const QHash<QString, QString> names = [] {
        QHash<QString, QString> map;
        const auto add = [&map](const QString &family, const QStringList &engine) {
            for (const QString &name : engine)
                map.insert(name.toLower(), family);
        };
        add(QStringLiteral("SD 1.5"), {QStringLiteral("SD 1.x"), QStringLiteral("SD 1.x Inpaint"), QStringLiteral("SD 1.x Tiny UNet"),
                                       QStringLiteral("Instruct-Pix2Pix")});
        add(QStringLiteral("SD 2.x"), {QStringLiteral("SD 2.x"), QStringLiteral("SD 2.x Inpaint"), QStringLiteral("SD 2.x Tiny UNet")});
        add(QStringLiteral("SDXS"), {QStringLiteral("SDXS (512-DS)"), QStringLiteral("SDXS (09)")});
        add(QStringLiteral("SDXL"), {QStringLiteral("SDXL"), QStringLiteral("SDXL Inpaint"), QStringLiteral("SDXL Instruct-Pix2Pix"),
                                     QStringLiteral("SDXL (Vega)"), QStringLiteral("SDXL (SSD1B)")});
        add(QStringLiteral("Stable Video Diffusion"), {QStringLiteral("SVD")});
        add(QStringLiteral("SD3"), {QStringLiteral("SD3.x")});
        add(QStringLiteral("FLUX.1"), {QStringLiteral("Flux"), QStringLiteral("Flux Fill"), QStringLiteral("Flux Control")});
        add(QStringLiteral("FLUX.2"), {QStringLiteral("Flux.2")});
        add(QStringLiteral("FLUX.2 Klein"), {QStringLiteral("Flux.2 klein")}); // the engine does not tell 4B from 9B
        add(QStringLiteral("FLUX.3 Klein"), {QStringLiteral("Flux.3 Image Klein")});
        add(QStringLiteral("Flex.2"), {QStringLiteral("Flex.2")});
        add(QStringLiteral("Chroma"), {QStringLiteral("Chroma"), QStringLiteral("Chroma Radiance")});
        add(QStringLiteral("Wan 2.x"), {QStringLiteral("Wan 2.x")}); // 2.1 or 2.2: not in the header
        add(QStringLiteral("Wan 2.2"), {QStringLiteral("Wan 2.2 I2V"), QStringLiteral("Wan 2.2 TI2V"), QStringLiteral("Wan 2.2 S2V")});
        add(QStringLiteral("Qwen-Image"), {QStringLiteral("Qwen Image"), QStringLiteral("Qwen Image Layered"), QStringLiteral("Qwen Image 2.1")});
        add(QStringLiteral("Z-Image"), {QStringLiteral("Z-Image"), QStringLiteral("Z-Image L2P")});
        add(QStringLiteral("Ming-Image"), {QStringLiteral("Ming-Image")});
        add(QStringLiteral("Krea 2"), {QStringLiteral("Krea2")});
        add(QStringLiteral("Ideogram 4.6"), {QStringLiteral("Ideogram 4.6")});
        add(QStringLiteral("MiniMax H3 Image"), {QStringLiteral("MiniMax-H3-Image"), QStringLiteral("P-H3-Image")});
        add(QStringLiteral("MiniMax H3"), {QStringLiteral("MiniMax-H3")});
        add(QStringLiteral("HiDream"), {QStringLiteral("HiDream O1")});
        add(QStringLiteral("MOSS Image"), {QStringLiteral("MOSS-Image")});
        add(QStringLiteral("LongCat Image"), {QStringLiteral("Longcat-Image")});
        add(QStringLiteral("ERNIE Image"), {QStringLiteral("Ernie Image")});
        add(QStringLiteral("Fibo 2"), {QStringLiteral("Fibo-2.0")});
        add(QStringLiteral("LTX"), {QStringLiteral("LTXAV")});
        return map;
    }();
    return names.value(engineName.toLower(), engineName);
}

QStringList modelFamilies(const QJsonArray &models) {
    QStringList out;
    for (const QJsonValue value : models) {
        const QJsonObject model = value.toObject();
        const QString resource = model.value(QStringLiteral("resource")).toString();
        // A template's families are its main models: a text encoder serves many (Qwen3 8B reads for Klein 9B and
        // others), so it is a picker family (#370) but never a template's (#369).
        if (resource.endsWith(QLatin1String("text-encoder")))
            continue;
        const QString family = modelFamily(resource, model.value(QStringLiteral("name")).toString());
        if (!family.isEmpty() && !out.contains(family))
            out << family;
    }
    return out;
}

} // namespace fugue
