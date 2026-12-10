#include "model_shape.h"

#include <QCollator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QtEndian>

#include <algorithm>
#include <cstring>

namespace fugue {

namespace {

// Tensor shapes by name, outermost dimension first (safetensors' order; GGUF stores them the
// other way round and is turned).
using Shapes = QHash<QString, QList<qint64>>;

struct Header {
    Shapes shapes;
    QByteArray architecture;            // GGUF general.architecture
    std::optional<int> embeddingLength; // GGUF <architecture>.embedding_length
    // ComfyUI's quantization, read from the payloads of the .comfy_quant tensors (safetensors):
    // the formats in the file, and whether any payload could not be read as one.
    QSet<QString> quantFormats;
    bool quantUnreadable = false;
};

// ComfyUI quantization formats stable-diffusion.cpp at the pin loads and that gave a correct picture
// in a real run on an RTX 3090 (#340): int8_tensorwise, in a Qwen-Image 2.1 diffusion model and a
// Qwen3-VL text encoder. A format is added here only after such a run; any other is refused.
// The pin reads convrot_w4a4 and asym_w4a8_int8 too; they were not run.
const QStringList kAllowedQuantFormats{QStringLiteral("int8_tensorwise")};
// The longest quantization payload (a format line is under 100 bytes) and the most such tensors
// read from one file (a 70B model has about 600): a bigger one is not a ComfyUI quantization file.
constexpr qint64 kLongestQuantPayload = 4096;
constexpr int kMostQuantTensors = 8192;

// The longest header read: a GGUF file's tokenizer metadata is a few MB, a safetensors header
// well under one. Anything beyond is not a model header.
constexpr qint64 kLongestHeader = 64 * 1024 * 1024;
// The most metadata fields, tensors or list items a header may count (a tokenizer has ~250k).
constexpr quint64 kMostEntries = 10 * 1000 * 1000;
// SD3's pooled vector joins CLIP-L's 768 and CLIP-G's 1280.
constexpr int kSd3ClipLWidth = 768;
constexpr int kSd3ClipGWidth = 1280;
// Ideogram 4.6 reads 13 layers of Qwen3-VL 8B (the engine's out_layers 1, 4, ..., 34, 36), stacked in one 13 x 4096 wide feature.
constexpr int kIdeogramTextTaps = 13;
// Ideogram 4.6 draws sides of 256 to 8192, at most 4096 x 4096 in all, and at most 6:1 (docs/models/ideogram4.md of the engine).
constexpr SizeLimits kIdeogramSizeLimits{256, 8192, qint64(4096) * 4096, 6};

// Reads a GGUF header field by field, failing once for good on a short or absurd read.
class GgufReader {
public:
    explicit GgufReader(QFile &file) : m_file(file) {}
    bool ok() const { return m_ok && m_file.pos() <= kLongestHeader; }

    template <typename T> T number() {
        T value{};
        if (m_file.read(reinterpret_cast<char *>(&value), sizeof value) != sizeof value)
            m_ok = false;
        return qFromLittleEndian(value); // GGUF is little-endian
    }
    QByteArray string() {
        const quint64 size = number<quint64>();
        if (!ok() || size > quint64(kLongestHeader)) {
            m_ok = false;
            return {};
        }
        QByteArray bytes = m_file.read(qint64(size));
        if (bytes.size() != qint64(size))
            m_ok = false;
        return bytes;
    }
    // A metadata value of GGUF type `type`: an integer when it is one, else skipped.
    std::optional<qint64> value(quint32 type) {
        switch (type) {
        case 0: return number<quint8>();
        case 1: return number<qint8>();
        case 2: return number<quint16>();
        case 3: return number<qint16>();
        case 4: return number<quint32>();
        case 5: return number<qint32>();
        case 10: return qint64(number<quint64>());
        case 11: return number<qint64>();
        case 6: number<float>(); return std::nullopt;
        case 7: number<quint8>(); return std::nullopt;
        case 12: number<double>(); return std::nullopt;
        case 8: string(); return std::nullopt;
        case 9: {
            const quint32 itemType = number<quint32>();
            const quint64 count = number<quint64>();
            // A list of lists is no model header, and reading one could recurse without end.
            if (!ok() || count > kMostEntries || itemType == 9) {
                m_ok = false;
                return std::nullopt;
            }
            for (quint64 i = 0; i < count && ok(); ++i)
                value(itemType);
            return std::nullopt;
        }
        default:
            m_ok = false;
            return std::nullopt;
        }
    }

private:
    QFile &m_file;
    bool m_ok = true;
};

std::optional<Header> readGguf(QFile &file) {
    GgufReader in(file);
    const quint32 version = in.number<quint32>();
    if (version < 2) // version 1 counted in 32 bits; nothing current writes it
        return std::nullopt;
    const quint64 tensors = in.number<quint64>();
    const quint64 fields = in.number<quint64>();
    if (!in.ok() || tensors > kMostEntries || fields > kMostEntries)
        return std::nullopt;
    Header header;
    QByteArray architecture;
    QHash<QByteArray, qint64> integers;
    for (quint64 i = 0; i < fields && in.ok(); ++i) {
        const QByteArray key = in.string();
        const quint32 type = in.number<quint32>();
        if (key == "general.architecture" && type == 8) {
            architecture = in.string();
            continue;
        }
        if (const std::optional<qint64> number = in.value(type); number && key.endsWith(".embedding_length"))
            integers.insert(key, *number);
    }
    for (quint64 i = 0; i < tensors && in.ok(); ++i) {
        const QString name = QString::fromUtf8(in.string());
        const quint32 rank = in.number<quint32>();
        if (rank > 8)
            return std::nullopt;
        QList<qint64> shape;
        for (quint32 d = 0; d < rank; ++d)
            shape.prepend(qint64(in.number<quint64>()));
        in.number<quint32>(); // the element type
        in.number<quint64>(); // the data offset
        header.shapes.insert(name, shape);
    }
    if (!in.ok())
        return std::nullopt;
    header.architecture = architecture;
    if (const auto found = integers.constFind(architecture + ".embedding_length"); found != integers.constEnd())
        header.embeddingLength = int(*found);
    return header;
}

std::optional<Header> readSafetensors(QFile &file) {
    quint64 size = 0;
    if (file.read(reinterpret_cast<char *>(&size), sizeof size) != sizeof size)
        return std::nullopt;
    size = qFromLittleEndian(size);
    if (size > quint64(kLongestHeader))
        return std::nullopt;
    const QJsonDocument document = QJsonDocument::fromJson(file.read(qint64(size)));
    if (!document.isObject())
        return std::nullopt;
    Header header;
    const QJsonObject tensors = document.object();
    const qint64 dataStart = qint64(sizeof size) + qint64(size);
    int quantTensors = 0;
    for (auto it = tensors.begin(); it != tensors.end(); ++it) {
        QList<qint64> shape;
        for (const QJsonValue &d : it.value().toObject().value(QStringLiteral("shape")).toArray())
            shape.append(d.toInteger());
        header.shapes.insert(it.key(), shape);
        if (!it.key().endsWith(QLatin1String(".comfy_quant")) || header.quantUnreadable)
            continue;
        // The payload is JSON like {"format": "int8_tensorwise"}; anything else is unreadable.
        const QJsonArray offsets = it.value().toObject().value(QStringLiteral("data_offsets")).toArray();
        const qint64 begin = offsets.size() == 2 ? offsets.at(0).toInteger(-1) : -1;
        const qint64 end = offsets.size() == 2 ? offsets.at(1).toInteger(-1) : -1;
        QString format;
        if (++quantTensors <= kMostQuantTensors && begin >= 0 && end > begin && end - begin <= kLongestQuantPayload
            && file.seek(dataStart + begin)) {
            const QByteArray payload = file.read(end - begin);
            if (payload.size() == end - begin)
                format = QJsonDocument::fromJson(payload).object().value(QStringLiteral("format")).toString();
        }
        if (format.isEmpty())
            header.quantUnreadable = true;
        else
            header.quantFormats.insert(format);
    }
    return header;
}

// The shape of a tensor whose name ends with one of `suffixes`, tried in order; of two with
// the same suffix, the one first by name, so the answer never depends on the hash's order.
std::optional<QList<qint64>> tensor(const Shapes &shapes, const QStringList &suffixes) {
    QStringList names = shapes.keys();
    names.sort();
    for (const QString &suffix : suffixes)
        for (const QString &name : std::as_const(names))
            if (name == suffix || name.endsWith(QLatin1Char('.') + suffix))
                return shapes.value(name);
    return std::nullopt;
}

bool hasTensor(const Shapes &shapes, const QString &part) {
    for (auto it = shapes.begin(); it != shapes.end(); ++it)
        if (it.key().startsWith(part) || it.key().contains(QLatin1Char('.') + part))
            return true;
    return false;
}

// A CLIP vision file: `vision_model.embeddings.*` (at the start of a name, or after a prefix such as `vision_tower.`), and no language
// model beside it. A VLM text encoder (Gemma 3's `vision_tower.vision_model.embeddings.*` with its `language_model.*`) holds the
// same tensors but is a text encoder. Anything else may be there: CLIP's projections, `logit_bias`, `scaled_fp8`, a llava
// `multi_modal_projector.*`.
bool isClipVisionFile(const Shapes &shapes) {
    bool vision = false;
    for (auto it = shapes.begin(); it != shapes.end(); ++it) {
        const QString &name = it.key();
        if (name.contains(QLatin1String("language_model.")) || name.startsWith(QLatin1String("model.layers."))
            || name.contains(QLatin1String("embed_tokens")) || name.startsWith(QLatin1String("lm_head")))
            return false;
        vision = vision || name.contains(QLatin1String("vision_model.embeddings."));
    }
    return vision;
}

// The input width of a linear layer or the input channels of a convolution.
std::optional<int> inputWidth(const std::optional<QList<qint64>> &shape) {
    if (!shape || shape->size() < 2 || shape->at(1) <= 0)
        return std::nullopt;
    return int(shape->at(1));
}

// A LoRA or LyCORIS file: low-rank pieces named for the layers they change (kohya's lora_up and
// lora_down, PEFT's lora_A and lora_B, LoKr, LoHa).
bool isLora(const Shapes &shapes) {
    static const QStringList marks{QStringLiteral("lora_up."),  QStringLiteral("lora_down."), QStringLiteral("lora_A."),
                                   QStringLiteral("lora_B."),   QStringLiteral("lokr_w1"),    QStringLiteral("hada_w1")};
    for (auto it = shapes.begin(); it != shapes.end(); ++it)
        for (const QString &mark : marks)
            if (it.key().contains(mark))
                return true;
    return false;
}

// The layers a LoRA changes and their input widths: the low-rank down piece (lora_A,
// lora_down) is [rank, input, ...]. Text-encoder layers are left out. Kept: kLoraLayersKept,
// spread over the names in order, so the first and last blocks are among them.
// Every layer a LoRA changes, with its widths, by tensor name (text-encoder layers left out):
// PEFT's lora_A [rank, input] and lora_B [output, rank] (".default" between, as PEFT saves),
// kohya's lora_down and lora_up the same, LoHa's hada_w1_a [output, rank] and hada_w1_b [rank,
// input], and LoKr's lokr_w1 and lokr_w2, whose Kronecker product is the layer (4x4 and
// 1024x1024 make 4096x4096).
QList<std::pair<QString, ModelShape::Widths>> changedLayers(const Shapes &shapes) {
    static const QRegularExpression piece(
        QStringLiteral("^(.*)\\.(lora_A|lora_down)(\\.default)?\\.weight$|^(.*)\\.lokr_w1$|^(.*)\\.hada_w1_a$"));
    QList<std::pair<QString, ModelShape::Widths>> layers;
    for (auto it = shapes.begin(); it != shapes.end(); ++it) {
        const QString &name = it.key();
        if (name.startsWith(QLatin1String("lora_te")) || name.contains(QLatin1String("text_encoder")))
            continue;
        const QRegularExpressionMatch match = piece.match(name);
        if (!match.hasMatch())
            continue;
        if (!match.captured(5).isEmpty()) { // LoHa: w1_a [output, rank], w1_b [rank, input]
            const QList<qint64> a = it.value(), b = shapes.value(match.captured(5) + QStringLiteral(".hada_w1_b"));
            if (!a.isEmpty() && a.at(0) > 0)
                if (const std::optional<int> in = inputWidth(b))
                    layers.append({match.captured(5), ModelShape::Widths{*in, int(a.at(0))}});
            continue;
        }
        if (!match.captured(4).isEmpty()) { // LoKr
            const QList<qint64> w1 = it.value(), w2 = shapes.value(match.captured(4) + QStringLiteral(".lokr_w2"));
            if (w1.size() == 2 && w2.size() == 2 && w1.at(0) > 0 && w1.at(1) > 0 && w2.at(0) > 0 && w2.at(1) > 0)
                layers.append({match.captured(4), ModelShape::Widths{int(w1.at(1) * w2.at(1)), int(w1.at(0) * w2.at(0))}});
            continue;
        }
        const QString layer = match.captured(1);
        const QString up = layer + (match.captured(2) == QLatin1String("lora_A") ? QStringLiteral(".lora_B") : QStringLiteral(".lora_up"))
                           + match.captured(3) + QStringLiteral(".weight");
        const QList<qint64> upShape = shapes.value(up);
        if (const std::optional<int> in = inputWidth(it.value()); in && !upShape.isEmpty() && upShape.at(0) > 0)
            layers.append({layer, ModelShape::Widths{*in, int(upShape.at(0))}});
    }
    return layers;
}

// The layers a LoRA changes, as a shape keeps them: kLoraLayersKept, spread over the names in
// number order (blocks.2 before blocks.10), so the first and last blocks are among them.
QHash<QString, ModelShape::Widths> loraLayers(QList<std::pair<QString, ModelShape::Widths>> changed) {
    QCollator collator;
    collator.setNumericMode(true);
    std::sort(changed.begin(), changed.end(), [&](const auto &a, const auto &b) { return collator.compare(a.first, b.first) < 0; });
    QHash<QString, ModelShape::Widths> layers;
    const qsizetype count = changed.size();
    const qsizetype kept = std::min<qsizetype>(count, kLoraLayersKept);
    for (qsizetype i = 0; i < kept; ++i) {
        const auto &[layer, widths] = changed.at(kept > 1 ? i * (count - 1) / (kept - 1) : 0);
        layers.insert(layerKey(layer), widths);
    }
    return layers;
}

// Why stable-diffusion.cpp at the pin cannot load these tensors, or empty (ModelShape::unloadable).
// A ComfyUI quantization is refused unless every format in the file is allowed (kAllowedQuantFormats),
// and the message names the formats that are not.
QString unloadableFormat(const Header &header) {
    bool comfyQuant = false, qweight = false, projDown = false, scaledZeros = false;
    for (auto it = header.shapes.begin(); it != header.shapes.end(); ++it) {
        const QString &name = it.key();
        if (name.endsWith(QLatin1String(".weight_codebook"))) // GPTQ files carry comfy_quant too
            return QStringLiteral("GPTQ");
        comfyQuant = comfyQuant || name.endsWith(QLatin1String(".comfy_quant"));
        qweight = qweight || name.endsWith(QLatin1String(".qweight"));
        projDown = projDown || name.endsWith(QLatin1String(".proj_down"));
        scaledZeros = scaledZeros || name.endsWith(QLatin1String(".scaled_zeros"));
    }
    if (comfyQuant) {
        if (header.quantUnreadable || header.quantFormats.isEmpty())
            return QStringLiteral("a ComfyUI quantization whose metadata cannot be read");
        QStringList refused;
        for (const QString &format : header.quantFormats)
            if (!kAllowedQuantFormats.contains(format))
                refused << format;
        if (!refused.isEmpty()) {
            refused.sort(); // the hash's order must not show in the message
            return QStringLiteral("ComfyUI %1 quantization").arg(refused.join(QStringLiteral(", ")));
        }
    }
    if (qweight && projDown)
        return QStringLiteral("SVDQuant (Nunchaku)");
    if (qweight && scaledZeros)
        return QStringLiteral("AWQ");
    return {};
}

// A UNet's layer, as SD 1.5 and SDXL name them (LDM or diffusers, kohya's underscores too).
bool isUnetLayer(const QString &name) {
    for (const char *part : {"input_blocks", "output_blocks", "down_blocks", "up_blocks", "mid_block", "middle_block"})
        if (name.contains(QLatin1String(part)))
            return true;
    return false;
}

ModelShape shapeOf(const Header &header) {
    const Shapes &shapes = header.shapes;
    ModelShape shape;
    shape.unloadable = unloadableFormat(header);
    shape.seedvr2Model = hasTensor(shapes, QStringLiteral("vid_in.proj.weight"));
    shape.seedvr2StoredEmbeddings = hasTensor(shapes, QStringLiteral("positive_conditioning"));
    shape.seedvr2Vae = hasTensor(shapes, QStringLiteral("encoder.conv_out.bias")) &&
                       hasTensor(shapes, QStringLiteral("decoder.up_blocks.0.upsamplers.0.upscale_conv.weight"));
    if (isLora(shapes)) { // its tensors are named after the model's: none of the figures below
        shape.kind = ModelKind::Lora;
        const QList<std::pair<QString, ModelShape::Widths>> changed = changedLayers(shapes);
        shape.layers = loraLayers(changed);
        QHash<int, int> widths; // how many layers take each input width
        for (const auto &[layer, width] : changed)
            ++widths[width.in];
        // A UNet's or a transformer's, by every tensor's name, the text encoder's left out.
        bool unet = false, any = false;
        for (auto it = shapes.begin(); it != shapes.end(); ++it) {
            const QString &name = it.key();
            shape.nativeLoraNames = shape.nativeLoraNames || name.startsWith(QLatin1String("diffusion_model."));
            if (name.startsWith(QLatin1String("lora_te")) || name.contains(QLatin1String("text_encoder")))
                continue;
            any = true;
            unet = unet || isUnetLayer(name);
        }
        if (any)
            shape.unet = unet;
        int most = 0;
        for (auto it = widths.begin(); it != widths.end(); ++it)
            if (it.value() > most) {
                most = it.value();
                shape.hidden = it.key();
            }
        return shape;
    }
    // Ideogram 4.6 (the engine's own test, model_loader.cpp: ref_latent_proj with reference_latent_indicator; llm_cond_proj is the one
    // that is its alone): its text goes through llm_cond_norm and llm_cond_proj, 53248 wide = 13 taps of Qwen3-VL 8B's 4096, and its
    // 128-wide input_proj takes 2x2 patches of flux2-vae's 32 channels. The INT8 ConvRot file names its tensors the same (and adds
    // .comfy_quant ones); a ComfyUI file may prefix them with diffusion_model.
    const bool ideogram = hasTensor(shapes, QStringLiteral("llm_cond_proj."));
    shape.textWidth = inputWidth(
        tensor(shapes, {QStringLiteral("cap_embedder.1.weight"), QStringLiteral("llm_cond_proj.weight"), QStringLiteral("txt_in.weight"),
                        QStringLiteral("txt_in.in_layer.weight"), QStringLiteral("context_embedder.weight"), QStringLiteral("text_embedding.0.weight"),
                        QStringLiteral("text_embedder.proj.weight"), QStringLiteral("txtmlp.1.weight")}));
    shape.clipWidth = inputWidth(tensor(shapes, {QStringLiteral("vector_in.in_layer.weight")}));
    // SD3's pooled vector: CLIP-L (768) and CLIP-G (1280) joined, 2048 wide.
    if (const std::optional<int> pooled = inputWidth(tensor(shapes, {QStringLiteral("y_embedder.mlp.0.weight")}));
        pooled && *pooled == kSd3ClipLWidth + kSd3ClipGWidth && hasTensor(shapes, QStringLiteral("joint_blocks."))) {
        shape.clipWidth = kSd3ClipLWidth;
        shape.clipGWidth = kSd3ClipGWidth;
    }
    // Wan 2.1 image-to-video reads a CLIP vision model through img_emb.
    shape.clipVisionWidth = inputWidth(tensor(shapes, {QStringLiteral("img_emb.proj.1.weight")}));
    // Chroma (the engine finds it by this tensor too, model_loader.cpp) and Chroma Radiance.
    shape.chroma = hasTensor(shapes, QStringLiteral("distilled_guidance_layer.in_proj."));
    // LTX's 32x VAE: its transformer's patchify_proj and adaln_single (no 2x2 patching, so 32 pixels a latent token).
    if (hasTensor(shapes, QStringLiteral("patchify_proj.")) && hasTensor(shapes, QStringLiteral("adaln_single.")))
        shape.sizeStep = 32;
    // MiniMax-H3 (video_patch_proj with condition_proj, the engine's test: a 16x VAE, 2x2) and SenseNova U1.5 (language_model layers with
    // q_proj_mot_gen, pixels straight to 32-pixel patches).
    if ((hasTensor(shapes, QStringLiteral("video_patch_proj.")) && hasTensor(shapes, QStringLiteral("condition_proj.")))
        || hasTensor(shapes, QStringLiteral("self_attn.q_proj_mot_gen.")))
        shape.sizeStep = 32;
    // A CLIP vision file (ComfyUI's clip_vision folder): vision_model.*, with no diffusion layers.
    // Only at the start of the name, and with nothing else in the file but CLIP's own projections: a VLM text encoder (Gemma 3's
    // `vision_tower.vision_model.embeddings.*`, SigLIP or InternVL parts beside an LLM) holds the same tensors deeper in and is no
    // CLIP vision file.
    if (isClipVisionFile(shapes)) {
        shape.isClipVision = true;
        if (const auto cls = tensor(shapes, {QStringLiteral("vision_model.embeddings.class_embedding")}); cls && !cls->isEmpty())
            shape.clipVisionWidth = int(cls->last());
        // Its 3x14x14 patch_embedding would read as a diffusion model's image input: it is none, and no text encoder.
        if (!hasTensor(shapes, QStringLiteral("text_model.")))
            return shape;
    }
    // A VLM text encoder's vision tower (SigLIP, CLIP: patch_embedding, position_embedding) is no diffusion model's image input.
    Shapes withoutVisionTower = shapes;
    for (auto it = withoutVisionTower.begin(); it != withoutVisionTower.end();)
        it = it.key().contains(QLatin1String("vision_model.")) || it.key().contains(QLatin1String("vision_tower.")) ? withoutVisionTower.erase(it) : std::next(it);
    std::optional<QList<qint64>> image =
        tensor(withoutVisionTower, {QStringLiteral("x_embedder.weight"), QStringLiteral("all_x_embedder.2-1.weight"), QStringLiteral("img_in.weight"),
                        QStringLiteral("x_embedder.proj.weight"), QStringLiteral("input_blocks.0.0.weight"),
                        QStringLiteral("patch_embedding.weight"), QStringLiteral("video_embedder.weight"), QStringLiteral("first.weight")});
    if (!image && ideogram)
        image = tensor(shapes, {QStringLiteral("input_proj.weight")});
    // A diffusers UNet names its input convolution conv_in (a VAE has encoder.conv_in and
    // decoder.conv_in): only SDXL Inpaint's, which takes 9 channels, is read from it.
    if (!image) {
        const auto it = shapes.constFind(QStringLiteral("conv_in.weight"));
        if (it != shapes.constEnd() && it->size() == 4 && it->at(1) == 9 && hasTensor(shapes, QStringLiteral("down_blocks.")))
            image = *it;
    }
    if (image && image->size() == 2 && image->at(0) > 0) // a transformer's: its block width
        shape.hidden = int(image->at(0));
    if (const std::optional<int> in = inputWidth(image)) // a linear layer takes 2x2 patches of the channels
        shape.latentChannels = image->size() == 2 ? (*in % 4 == 0 ? std::optional<int>(*in / 4) : std::nullopt) : in;
    // Qwen-Image 2.1 takes the 64 channels of its VAE as they are, with no 2x2 patching.
    if (image && image->size() == 2 && shape.latentChannels && hasTensor(shapes, QStringLiteral("time_text_embed."))
        && hasTensor(shapes, QStringLiteral("txt_in.in_layer.")))
        shape.latentChannels = inputWidth(image);
    // An inpaint model takes the masked picture in its input beside the noise (14.4), as Wan's
    // image-to-video takes its first frame, and makes the channels its VAE has: SD 1.x, 2.x and SDXL
    // Inpaint read 9 (4 noise, 4 masked picture, 1 mask) through the convolution and make 4; FLUX.1
    // Fill reads 96 (16 noise, 16 masked picture, 64 for the mask packed in patches) and Flex.2
    // 49 (the same with a mask of 1 channel and 16 of control) and make 16.
    if (image && image->size() == 4 && shape.latentChannels == 9)
        shape.latentChannels = 4;
    else if (image && image->size() == 2 && hasTensor(shapes, QStringLiteral("vector_in.")) &&
             (shape.latentChannels == 96 || shape.latentChannels == 49))
        shape.latentChannels = 16;
    const bool diffusion = shape.textWidth || shape.latentChannels;
    // MOSS-Image (the engine's own test): it reads Qwen3.5 through its text_embedder and needs the
    // official Qwen3.5 tokenizer.json, which no model file holds.
    const bool moss = hasTensor(shapes, QStringLiteral("video_embedder.")) && hasTensor(shapes, QStringLiteral("shared_block_modulation."));
    if (diffusion) {
        // Wan (text_embedding and a 3D patch_embedding) reads UMT5, a T5, and takes a video VAE.
        const bool wan = hasTensor(shapes, QStringLiteral("text_embedding.0.")) && hasTensor(shapes, QStringLiteral("patch_embedding."));
        // An image-to-video model takes its start frame in the input: 16 noise channels, 4 for the
        // mask and 16 for the frame's latent (36), though it makes 16, as Wan's VAE has.
        if (wan && shape.latentChannels == 36)
            shape.latentChannels = 16;
        // FLUX.1 (vector_in) and SD3 (context_embedder with joint_blocks); a diffusers FLUX.2 has a
        // context_embedder too, reading an LLM.
        const bool t5 = wan || shape.chroma || hasTensor(shapes, QStringLiteral("vector_in."))
                        || (hasTensor(shapes, QStringLiteral("context_embedder.")) && hasTensor(shapes, QStringLiteral("joint_blocks.")));
        shape.textKind = t5 ? TextKind::T5 : TextKind::Llm;
        // Krea 2 (#684): its text goes through txtfusion (a 12-to-1 projector over the encoder's layers) into txtmlp,
        // and it takes the Wan VAE of Qwen-Image; stable-diffusion.cpp finds it by txtfusion.projector.
        const bool krea2 = hasTensor(shapes, QStringLiteral("txtfusion.projector."));
        shape.videoVae = wan || krea2 || (hasTensor(shapes, QStringLiteral("time_text_embed.")) && hasTensor(shapes, QStringLiteral("txt_in.")));
        // The LLM it reads: Qwen-Image Qwen2.5-VL (txt_in.weight), but Qwen-Image 2.1 Qwen3-VL
        // (txt_in.in_layer, text_norm); Z-Image (cap_embedder) and FLUX.2 (txt_in with no vector_in) Qwen3.
        if (krea2) // Qwen3-VL 4B
            shape.llmFamily = QStringLiteral("qwen3");
        else if (*shape.videoVae && !wan)
            shape.llmFamily = hasTensor(shapes, QStringLiteral("txt_in.in_layer.")) ? QStringLiteral("qwen3") : QStringLiteral("qwen2.5");
        else if (!t5 && (hasTensor(shapes, QStringLiteral("cap_embedder.")) || hasTensor(shapes, QStringLiteral("txt_in.")) || ideogram))
            shape.llmFamily = QStringLiteral("qwen3");
        if (ideogram) {
            shape.textTaps = kIdeogramTextTaps;
            shape.readsQwen3Vl = true;
            shape.sizeLimits = kIdeogramSizeLimits;
        }
        if (moss) {
            shape.llmFamily = QStringLiteral("qwen3.5");
            shape.tokenizerId = QStringLiteral("qwen3.5-tokenizer");
        }
        // Ming-Image is a Lumina2 transformer with no pad tokens (the engine's own test, model_loader.cpp: a cap_embedder and no
        // x_pad_token, and not the L2P decoder); it reads the Ling-mini encoder through the Ling tokenizer.json, which no model file holds.
        // Taken only for a file that has the layers (noise_refiner): a header that is nothing but a cap_embedder is Z-Image's, as before.
        if (!t5 && hasTensor(shapes, QStringLiteral("cap_embedder.")) && hasTensor(shapes, QStringLiteral("noise_refiner.")) &&
            !hasTensor(shapes, QStringLiteral("x_pad_token")) && !hasTensor(shapes, QStringLiteral("local_decoder."))) {
            shape.llmFamily = QStringLiteral("ling");
            shape.tokenizerId = QStringLiteral("ming-ling-tokenizer");
            shape.videoVae = true;       // its VAE is a Wan-style one (3D convolutions, 16 channels)...
            shape.pictureChannels = 4;   // ...that also makes the alpha channel, which Wan's and Qwen-Image's do not
        }
        shape.unet = hasTensor(shapes, QStringLiteral("input_blocks.")) || hasTensor(shapes, QStringLiteral("down_blocks."));
        // The engine's TI2V test is a patch_embedding of 3072 x 48 x 2 x 2 (a Wan 2.1 Fun Control takes 48 channels too, at 5120 wide).
    // The engine aligns to its VAE's scale times the model's down factor: 8 x 8 for a UNet; Wan 2.2 TI2V (a 48-channel video
        // VAE, 16x, with 2x2 patches) and Qwen-Image 2.1 (64 channels, 16x, 2x2) 16 x 2.
        if (*shape.unet)
            shape.sizeStep = 64;
        else if ((wan && shape.latentChannels == 48 && image && image->at(0) == 3072) || (*shape.videoVae && !wan && shape.latentChannels == 64))
            shape.sizeStep = 32;
        // A checkpoint carries its VAE (first_stage_model.decoder) beside the diffusion model.
        shape.kind = tensor(shapes, {QStringLiteral("decoder.conv_in.weight")}) ? ModelKind::Checkpoint : ModelKind::DiffusionModel;
        for (auto it = shapes.begin(); it != shapes.end(); ++it) // what a LoRA may change
            if (it.key().endsWith(QLatin1String(".weight")) && it.value().size() >= 2 && it.value().at(0) > 0)
                if (const std::optional<int> in = inputWidth(it.value())) {
                    const QString key = layerKey(it.key().chopped(7));
                    shape.layers.insert(key, ModelShape::Widths{*in, int(it.value().at(0))});
                    shape.layerFamilies.insert(layerFamily(key));
                }
    } else if (const std::optional<QList<qint64>> decoder =
                   tensor(shapes, {QStringLiteral("decoder.conv_in.weight"), QStringLiteral("decoder.conv1.weight")})) {
        shape.latentChannels = inputWidth(decoder);
        shape.videoVae = decoder->size() == 5;
        // The last layer's output: a video VAE's head, or a picture VAE's conv_out.
        if (const std::optional<QList<qint64>> out = tensor(shapes, {QStringLiteral("decoder.head.2.weight"), QStringLiteral("decoder.conv_out.weight")});
            out && !out->isEmpty() && out->at(0) > 0)
            shape.pictureChannels = int(out->at(0));
        shape.kind = ModelKind::Vae;
    }
    shape.hiddenSize = header.embeddingLength;
    if (!shape.hiddenSize)
        shape.hiddenSize = inputWidth(tensor(shapes, {QStringLiteral("embed_tokens.weight"), QStringLiteral("token_embd.weight"),
                                                   QStringLiteral("token_embedding.weight"), QStringLiteral("shared.weight")}));
    if (shape.hiddenSize && !diffusion) {
        if (!shape.kind)
            shape.kind = ModelKind::TextEncoder;
        const QByteArray &arch = header.architecture;
        // Ming-Image's Ling-mini encoder: a language model (thinker) and its connector, whose proj_out makes the width the diffusion
        // model reads. The GGUF calls its architecture t5encoder, which it is not.
        const bool ling = hasTensor(shapes, QStringLiteral("thinker.layers.")) && hasTensor(shapes, QStringLiteral("connector.layers."));
        if (ling) {
            shape.textKind = TextKind::Llm;
            shape.llmFamily = QStringLiteral("ling");
            // The two tensors the engine itself looks for (conditioner, MingImageTE's has_vision).
            shape.visionTower = hasTensor(shapes, QStringLiteral("vision.patch_embed.proj.weight")) &&
                                hasTensor(shapes, QStringLiteral("linear_proj.0.weight"));
            if (const std::optional<QList<qint64>> out = tensor(shapes, {QStringLiteral("proj_out.weight")}); out && out->size() == 2 && out->at(0) > 0)
                shape.hiddenSize = int(out->at(0));
        } else if (arch.startsWith("t5") || hasTensor(shapes, QStringLiteral("encoder.block.")))
            shape.textKind = TextKind::T5;
        else if (arch == "clip" || hasTensor(shapes, QStringLiteral("text_model.")))
            shape.textKind = TextKind::Clip;
        else
            shape.textKind = TextKind::Llm;
        if (shape.textKind == TextKind::Llm && !ling) {
            // The engine's own test for a vision tower in the file (generation_image.cpp, prompt_has_vision).
            shape.visionTower = hasTensor(shapes, QStringLiteral("visual."));
            // GGUF says its architecture; safetensors' layers tell (8.10's pairings, helper.md).
            if (arch == "qwen3" || arch == "qwen3vl" || (arch.isEmpty() && hasTensor(shapes, QStringLiteral("self_attn.q_norm.")) &&
                                    !hasTensor(shapes, QStringLiteral("linear_attn."))))
                shape.llmFamily = QStringLiteral("qwen3");
            else if (arch.startsWith("qwen35") || (arch.isEmpty() && hasTensor(shapes, QStringLiteral("linear_attn."))))
                shape.llmFamily = QStringLiteral("qwen3.5");
            else if (arch.startsWith("qwen2") || (arch.isEmpty() && hasTensor(shapes, QStringLiteral("model.layers.")) &&
                                                  hasTensor(shapes, QStringLiteral("visual."))))
                shape.llmFamily = QStringLiteral("qwen2.5");
            // Qwen3-VL: its architecture in GGUF (a text-only conversion, the vision projector a file of its own), else the vision tower
            // its safetensors hold. Plain Qwen3 is as wide (8B: 4096) but a different model.
            shape.qwen3vl = shape.llmFamily == QLatin1String("qwen3") && (arch == "qwen3vl" || shape.visionTower);
        }
    }
    return shape;
}

} // namespace

QString layerKey(const QString &tensorName) {
    QString name = tensorName;
    for (const char *prefix : {"model.diffusion_model.", "diffusion_model.", "base_model.model.", "transformer.", "lora_unet_"})
        if (name.startsWith(QLatin1String(prefix)))
            name.remove(0, qsizetype(std::strlen(prefix)));
    static const QRegularExpression separators(QStringLiteral("[._]+"));
    return name.replace(separators, QStringLiteral("."));
}

QString layerFamily(const QString &key) {
    static const QRegularExpression number(QStringLiteral("\\d+"));
    return QString(key).replace(number, QStringLiteral("#"));
}

QString tokenizerReader(const QString &tokenizerId) {
    if (tokenizerId == QLatin1String("qwen3.5-tokenizer"))
        return QStringLiteral("MOSS Image");
    if (tokenizerId == QLatin1String("ming-ling-tokenizer"))
        return QStringLiteral("Ming-Image");
    return {};
}

QString modelKindName(ModelKind kind) {
    switch (kind) {
    case ModelKind::DiffusionModel: return QStringLiteral("diffusion-model");
    case ModelKind::TextEncoder: return QStringLiteral("text-encoder");
    case ModelKind::Vae: return QStringLiteral("vae");
    case ModelKind::Lora: return QStringLiteral("lora");
    case ModelKind::Checkpoint: return QStringLiteral("checkpoint");
    }
    return {};
}

std::optional<ModelShape> readModelShape(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    // GGUF says what it is in its first bytes; safetensors does not, so its name says.
    std::optional<Header> header;
    if (file.read(4) == "GGUF")
        header = readGguf(file);
    else if (path.endsWith(QLatin1String(".safetensors"), Qt::CaseInsensitive) && file.seek(0))
        header = readSafetensors(file);
    if (!header)
        return std::nullopt;
    return shapeOf(*header);
}

QString sizeLimitProblem(const SizeLimits &limits, int width, int height) {
    if (width < limits.minSide || height < limits.minSide)
        return QStringLiteral("has a side under %1 px").arg(limits.minSide);
    if (limits.maxSide > 0 && (width > limits.maxSide || height > limits.maxSide))
        return QStringLiteral("has a side over %1 px").arg(limits.maxSide);
    if (limits.maxArea > 0 && qint64(width) * height > limits.maxArea)
        return QStringLiteral("is over %1 megapixels in all").arg(double(limits.maxArea) / (1024 * 1024), 0, 'g', 4);
    if (limits.maxAspect > 0 && std::max(width, height) > qint64(limits.maxAspect) * std::min(width, height))
        return QStringLiteral("is more than %1:1").arg(limits.maxAspect);
    return {};
}

Fit textEncoderFits(const ModelShape &diffusionModel, const ModelShape &textEncoder) {
    if (diffusionModel.textKind && textEncoder.textKind && *diffusionModel.textKind != *textEncoder.textKind)
        return Fit::DoesNotFit;
    if (!diffusionModel.textWidth || !textEncoder.hiddenSize || *textEncoder.hiddenSize <= 0)
        return Fit::Unknown;
    const int width = *diffusionModel.textWidth;
    const int hidden = *textEncoder.hiddenSize;
    // Qwen3-VL is as wide as Qwen3 (8B: 4096) and not the same model; an encoder of a family not told is not refused here.
    if (diffusionModel.readsQwen3Vl && !textEncoder.qwen3vl && !textEncoder.llmFamily.isEmpty())
        return Fit::DoesNotFit;
    if (diffusionModel.textTaps)
        return width == *diffusionModel.textTaps * hidden ? Fit::Fits : Fit::DoesNotFit;
    return width % hidden == 0 && width / hidden >= 1 && width / hidden <= 3 ? Fit::Fits : Fit::DoesNotFit;
}

Fit loadableTextEncoderFits(const ModelShape &diffusionModel, const ModelShape &textEncoder) {
    if (!textEncoder.unloadable.isEmpty())
        return Fit::DoesNotFit;
    // The T5 of Wan and FLUX.1 (t5xxl_path) is the one T5 Load Models takes; CLIP has its own input.
    if (textEncoder.textKind && *textEncoder.textKind != TextKind::Llm &&
        !(loadsT5(diffusionModel) && *textEncoder.textKind == TextKind::T5))
        return Fit::DoesNotFit;
    if (!diffusionModel.llmFamily.isEmpty() && !textEncoder.llmFamily.isEmpty()
        && diffusionModel.llmFamily != textEncoder.llmFamily)
        return Fit::DoesNotFit;
    return textEncoderFits(diffusionModel, textEncoder);
}

bool loadsT5(const ModelShape &diffusionModel) {
    const bool wan = diffusionModel.textKind == TextKind::T5 && diffusionModel.videoVae.value_or(false);
    // FLUX.1 and SD3 read a CLIP-L beside it (clipWidth); Chroma reads the T5 alone.
    return wan || diffusionModel.chroma || (diffusionModel.textKind == TextKind::T5 && diffusionModel.clipWidth);
}

Fit loadableClipFits(const ModelShape &diffusionModel, const ModelShape &clip) {
    if (!clip.unloadable.isEmpty())
        return Fit::DoesNotFit;
    if (clip.textKind && *clip.textKind != TextKind::Clip)
        return Fit::DoesNotFit;
    if (!diffusionModel.textKind) // nothing known of the model
        return Fit::Unknown;
    if (!diffusionModel.clipWidth)
        return Fit::DoesNotFit;
    if (!clip.hiddenSize)
        return Fit::Unknown;
    return *clip.hiddenSize == *diffusionModel.clipWidth ? Fit::Fits : Fit::DoesNotFit;
}

Fit loadableClipGFits(const ModelShape &diffusionModel, const ModelShape &clip) {
    if (!clip.unloadable.isEmpty())
        return Fit::DoesNotFit;
    if (clip.textKind && *clip.textKind != TextKind::Clip)
        return Fit::DoesNotFit;
    if (!diffusionModel.textKind) // nothing known of the model
        return Fit::Unknown;
    if (!diffusionModel.clipGWidth)
        return Fit::DoesNotFit;
    if (!clip.hiddenSize)
        return Fit::Unknown;
    return *clip.hiddenSize == *diffusionModel.clipGWidth ? Fit::Fits : Fit::DoesNotFit;
}

Fit loadableClipVisionFits(const ModelShape &diffusionModel, const ModelShape &clipVision) {
    if (!clipVision.unloadable.isEmpty())
        return Fit::DoesNotFit;
    if (clipVision.kind && !clipVision.isClipVision) // a file known to be something else
        return Fit::DoesNotFit;
    if (!diffusionModel.textKind) // nothing known of the model
        return Fit::Unknown;
    if (!diffusionModel.clipVisionWidth)
        return Fit::DoesNotFit;
    if (!clipVision.isClipVision || !clipVision.clipVisionWidth)
        return Fit::Unknown;
    return *clipVision.clipVisionWidth == *diffusionModel.clipVisionWidth ? Fit::Fits : Fit::DoesNotFit;
}

Fit vaeFits(const ModelShape &diffusionModel, const ModelShape &vae) {
    if (!vae.unloadable.isEmpty())
        return Fit::DoesNotFit;
    if (diffusionModel.videoVae && vae.videoVae && *diffusionModel.videoVae != *vae.videoVae)
        return Fit::DoesNotFit;
    // Ming-Image makes a picture with an alpha channel: a VAE of 3 channels (Wan's, Qwen-Image's) drops it, though its latents are 16 wide too.
    if (diffusionModel.pictureChannels && vae.pictureChannels && *diffusionModel.pictureChannels != *vae.pictureChannels)
        return Fit::DoesNotFit;
    if (!diffusionModel.latentChannels || !vae.latentChannels)
        return Fit::Unknown;
    return *diffusionModel.latentChannels == *vae.latentChannels ? Fit::Fits : Fit::DoesNotFit;
}

bool ModelShapes::known(const QString &path, std::optional<ModelShape> *shape) {
    const QFileInfo info(path);
    QMutexLocker lock(&m_mutex);
    const auto found = m_entries.constFind(path);
    if (found == m_entries.constEnd() || found->size != info.size()
        || found->modified != info.lastModified().toMSecsSinceEpoch())
        return false;
    *shape = found->shape;
    return true;
}

Fit loraFits(const ModelShape &diffusionModel, const ModelShape &lora, LayerMismatch *mismatch) {
    int matched = 0;
    for (auto it = lora.layers.begin(); it != lora.layers.end(); ++it) {
        const auto found = diffusionModel.layers.constFind(it.key());
        if (found == diffusionModel.layers.constEnd()) {
            // A block of a family the model has, at an index it lacks: made for a deeper model.
            if (diffusionModel.layerFamilies.contains(layerFamily(it.key()))) {
                if (mismatch)
                    *mismatch = LayerMismatch{it.key(), it.value(), {}};
                return Fit::DoesNotFit;
            }
            continue;
        }
        if (!(*found == it.value())) {
            if (mismatch)
                *mismatch = LayerMismatch{it.key(), it.value(), *found};
            return Fit::DoesNotFit;
        }
        ++matched;
    }
    if (matched > 0)
        return Fit::Fits;
    // Named as ComfyUI saves one and none of it found: made for another model.
    if (lora.nativeLoraNames && !diffusionModel.layers.isEmpty() && !lora.layers.isEmpty())
        return Fit::DoesNotFit;
    // Other namings (kohya's, diffusers') stable-diffusion.cpp renames itself; their structure
    // still tells: a UNet's LoRA on a transformer (or the other way round), or another width.
    if (lora.unet && diffusionModel.unet && *lora.unet != *diffusionModel.unet)
        return Fit::DoesNotFit;
    if (lora.hidden && diffusionModel.hidden && !diffusionModel.unet.value_or(true) && *lora.hidden != *diffusionModel.hidden)
        return Fit::DoesNotFit;
    return Fit::Unknown;
}

ModelShapes &ModelShapes::shared() {
    static ModelShapes &shapes = *new ModelShapes; // never destroyed: a detached worker may still read it at exit
    return shapes;
}

std::optional<ModelShape> ModelShapes::of(const QString &path) {
    if (path.isEmpty()) // a checkpoint has no separate diffusion model: nothing to read
        return std::nullopt;
    const QFileInfo info(path);
    const qint64 size = info.size();
    const qint64 modified = info.lastModified().toMSecsSinceEpoch();
    {
        QMutexLocker lock(&m_mutex);
        const auto found = m_entries.constFind(path);
        if (found != m_entries.constEnd() && found->size == size && found->modified == modified)
            return found->shape;
    }
    const std::optional<ModelShape> shape = readModelShape(path); // outside the lock: it reads a file
    QMutexLocker lock(&m_mutex);
    m_entries.insert(path, Entry{size, modified, shape});
    return shape;
}

} // namespace fugue
