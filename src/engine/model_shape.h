#pragma once

// How a model file plugs into the others of a model (#85, spec 2.5): read from its header, never
// by hashing or loading it. A GGUF file's metadata and tensor list, or a safetensors file's JSON
// header, give the shapes of a few telling tensors:
//
//   diffusion model  text width     the input of its text projection: cap_embedder.1 (Z-Image,
//                                   Lumina 2), txt_in (FLUX, Qwen-Image), context_embedder (SD3)
//                    latent channels the input of its image projection: x_embedder or img_in, a
//                                   linear one taking 2x2 patches (64 = 16 channels), a
//                                   convolution taking channels (SD3, a UNet's input_blocks.0.0)
//   text encoder     hidden size    GGUF <architecture>.embedding_length, else the width of its
//                                   token embedding
//   VAE              latent channels the input of decoder.conv_in (decoder.conv1 in a video VAE)
//
// Widths alone mix kinds up (T5-XXL and Qwen3-8B are both 4096 wide; FLUX.1's VAE and Qwen-Image's
// both take 16 channels), so the tensor names also tell the kind, never the file's name:
//
//   text encoder     T5 (encoder.block.*), CLIP (text_model.*), else an LLM (GGUF's architecture
//                    says t5 or clip too)
//   diffusion model  reads T5 when it has vector_in (FLUX.1), SD3's context_embedder, or is Wan
//                    (text_embedding beside patch_embedding), else an LLM (Z-Image, FLUX.2,
//                    Qwen-Image); wants a video VAE when it is Qwen-Image (time_text_embed beside
//                    txt_in) or Wan
//   VAE              a video VAE when its first decoder convolution is 3D (Qwen-Image, Wan)
//
// A LoRA fits a model whose layers it changes are there with the same input widths (loraFits).
//
// A LoRA that changes a layer of a block family the model has, at an index it does not (FLUX.1's
// double_blocks.18 on Klein 4B, as wide but shallower), does not fit either.
//
// A LoRA none of whose layers is found in the model, under any naming, does not fit when it is
// for a UNet and the model is not (or the other way round), or when most of its layers take a
// width the model's blocks do not (a 3072-wide FLUX.1 LoRA on the 4096-wide Klein 9B).
//
// Families and formats, from tensor names too: an LLM encoder is Qwen3 (q_norm in its
// attention), Qwen3.5 (linear_attn layers) or Qwen2.5 (neither); Z-Image and FLUX.2 read Qwen3,
// Qwen-Image Qwen2.5-VL (Qwen-Image 2.1, with txt_in.in_layer, Qwen3-VL), Krea 2 (txtfusion.projector; first and
// txtmlp.1 give its 16 channels and 2560-wide text, it wants the Wan VAE) Qwen3-VL 4B, so another family does not fit. A file in a quantization
// stable-diffusion.cpp cannot load fits nothing: a ComfyUI quantization (comfy_quant tensors,
// whose JSON payloads give the formats) unless every format in the file is one a real run
// proved (int8_tensorwise; nvfp4, as in fp8mixed files, aborts the helper), GPTQ (weight_codebook),
// SVDQuant (Nunchaku: qweight with proj_down), AWQ (qweight with scaled_zeros).
//
// What a file is (ModelShape::kind): a LoRA by its low-rank tensors (lora_A/lora_B, lora_up/
// lora_down, LoKr, LoHa), a checkpoint by a diffusion model and a VAE decoder in one file, else
// a diffusion model, a VAE or a text encoder by the figures above.
//
// A text encoder fits a diffusion model of its kind whose text width is 1 to 3 times its hidden
// size (FLUX.2 Klein reads three Qwen3 layers stacked: 7680 = 3 x 2560), or exactly textTaps times it
// (Ideogram 4.6 reads 13 layers of Qwen3-VL 8B: 53248 = 13 x 4096, from llm_cond_proj; input_proj gives its 32 channels); a VAE fits one of its
// kind whose latent channels are its own. A figure the header does not give leaves the fit
// unknown, never "does not fit".

#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>

#include <optional>

namespace fugue {

enum class TextKind { Llm, T5, Clip };

// What a file is, by its tensor names (#86): for a folder of one kind of model.
enum class ModelKind { DiffusionModel, TextEncoder, Vae, Lora, Checkpoint };

// The size of picture a diffusion model draws that its engine accepts, known from the file before a run (Ideogram 4.6: sides 256 to
// 8192, area at most 4096 x 4096, shape at most 6:1). A family that has limits sets them in readModelShape; none means not told.
struct SizeLimits {
    int minSide = 1;
    int maxSide = 0;       // 0: no maximum
    qint64 maxArea = 0;    // pixels; 0: no maximum
    int maxAspect = 0;     // the longer side over the shorter, at most; 0: no maximum
};

struct ModelShape {
    std::optional<int> textWidth;      // a diffusion model's
    std::optional<int> latentChannels; // a diffusion model's or a VAE's
    std::optional<int> hiddenSize;     // a text encoder's
    std::optional<int> clipWidth;      // a diffusion model's pooled CLIP vector (FLUX.1's vector_in); none when it reads no CLIP
    // A diffusion model's pooled CLIP-G vector (SD3's y_embedder takes CLIP-L's 768 and CLIP-G's 1280 in one 2048-wide vector,
    // so clipWidth is 768 for SD3 too); none when it reads no CLIP-G.
    std::optional<int> clipGWidth;
    // A diffusion model's CLIP vision input (Wan 2.1 image-to-video's img_emb): the width it takes; none when it reads none.
    // A CLIP vision file's (vision_model.*): isClipVision, with the width of its class embedding here too.
    std::optional<int> clipVisionWidth;
    bool isClipVision = false;
    // The pixels a picture is aligned to for this diffusion model (the engine's VAE scale times the model's down factor,
    // generation_program.cpp): 64 for a UNet; 32 for Wan 2.2 TI2V, Qwen-Image 2.1 and LTX (a 16x or 32x VAE); 0 when not known
    // (16 is taken, which every other family divides).
    int sizeStep = 0;
    // Chroma and Chroma Radiance (distilled_guidance_layer): they read a T5-XXL alone, no CLIP.
    bool chroma = false;
    // A diffusion model that reads this many of its text encoder's layers stacked (Ideogram 4.6: 13), so its text width is that many
    // times the encoder's hidden size; none when it reads the one or the 1 to 3 of the pairing rule below.
    std::optional<int> textTaps;
    // A diffusion model that reads Qwen3-VL (Ideogram 4.6; a plain Qwen3 as wide does not fit), and an encoder that is one.
    bool readsQwen3Vl = false;
    bool qwen3vl = false;
    // The sizes a diffusion model draws; none when its family's limits are not known.
    std::optional<SizeLimits> sizeLimits;
    // A text encoder's kind, or the kind a diffusion model reads.
    std::optional<TextKind> textKind;
    // A VAE's: whether it is a video VAE; a diffusion model's: whether it wants one.
    std::optional<bool> videoVae;
    // The channels of the picture a VAE decodes to (3, or 4 with an alpha channel: Ming-Image's, Qwen-Image Layered's), and the picture a
    // diffusion model makes: 4 for Ming-Image, whose output keeps its transparency; none when it is not told, and then any VAE fits.
    std::optional<int> pictureChannels;
    std::optional<ModelKind> kind;
    // A diffusion model's linear and convolution layers, a LoRA's changed ones (up to
    // kLoraLayersKept, spread over its names): the widths of each, by layerKey().
    struct Widths {
        int in = 0;
        int out = 0;
        bool operator==(const Widths &other) const { return in == other.in && out == other.out; }
    };
    QHash<QString, Widths> layers;
    // A diffusion model's layer keys with every number "#" (double.blocks.#.img.attn.proj): a
    // LoRA's layer of such a family at an index the model lacks is for a deeper model.
    QSet<QString> layerFamilies;
    // A LoRA named as ComfyUI saves one (diffusion_model.<layer>), which stable-diffusion.cpp
    // applies as it is: none of its layers in a model means it is for another model.
    bool nativeLoraNames = false;
    // Whether a diffusion model is a UNet (SD 1.5, SDXL: input_blocks, down_blocks) or a LoRA
    // changes one; nothing when not told.
    std::optional<bool> unet;
    // A transformer diffusion model's block width (its image projection's output), or the width
    // most of a LoRA's layers take; nothing when not told.
    std::optional<int> hidden;
    // A language model text encoder's family ("qwen3", "qwen3.5", "qwen2.5", "ling"), or the one a
    // diffusion model reads; empty when not known.
    QString llmFamily;
    // The catalog id of the tokenizer.json the engine takes as a file of its own (the `tokenizer` context option) because no model
    // file carries it: MOSS-Image's official Qwen3.5 one ("qwen3.5-tokenizer"), Ming-Image's Ling one ("ming-ling-tokenizer").
    // Empty for a model that reads none.
    QString tokenizerId;
    // A language model text encoder file that holds a vision tower (Ming-Image's Ling, a Qwen-VL): only then can the engine
    // read reference pictures with it, for a model that needs it to.
    bool visionTower = false;
    // The quantization stable-diffusion.cpp has no kernels for that the file is in ("ComfyUI
    // nvfp4 quantization", "GPTQ"); empty when it can load it.
    QString unloadable;
    // SeedVR2 (Restore Image, #346): a diffusion model that carries its stored embeddings, the only form the
    // engine recognises (the GGUF and fp8 repackagings keep them in another file); and its VAE.
    bool seedvr2Model = false;
    bool seedvr2StoredEmbeddings = false;
    bool seedvr2Vae = false;
};

// The model that reads the catalog tokenizer `tokenizerId` (ModelShape::tokenizerId), as a message names it ("MOSS Image"); empty for another id.
QString tokenizerReader(const QString &tokenizerId);

// What is wrong with a picture of `width` x `height` for a model with these limits, in words that follow "it" (has a side over 8192 px): empty when
// it fits. The first limit broken: a side, then the area, then the shape.
QString sizeLimitProblem(const SizeLimits &limits, int width, int height);

// What a file is, as a pack.json resource type names the files it holds ("files", 6.4):
// "diffusion-model", "text-encoder", "vae", "lora" or "checkpoint".
QString modelKindName(ModelKind kind);

// How many of a LoRA's layers a shape keeps: enough to see its blocks and widths, few enough
// for a folder of hundreds.
inline constexpr int kLoraLayersKept = 64;

// A layer's name as both a model and a LoRA write it: without the usual prefixes
// (model.diffusion_model., diffusion_model., transformer., lora_unet_, ...) and the tensor's
// suffix (.weight, .lora_A.weight, ...), every run of "." and "_" one ".", so kohya's
// lora_unet_double_blocks_0_x and double_blocks.0.x meet, and blocks.1.10 is not blocks.11.0.
QString layerKey(const QString &tensorName);
// layerKey() with every number "#": the family a layer belongs to.
QString layerFamily(const QString &key);

// The shape of the file at `path`; nothing when it is neither GGUF nor safetensors or cannot be
// read. Reads only the header (megabytes at most, for a tokenizer held in GGUF metadata).
std::optional<ModelShape> readModelShape(const QString &path);

enum class Fit { Unknown, Fits, DoesNotFit };

Fit textEncoderFits(const ModelShape &diffusionModel, const ModelShape &textEncoder);
// textEncoderFits for Load Models' text encoder input: one LLM encoder (`llm_path`, spec 14.3), or
// the T5 of Wan (UMT5) or FLUX.1 (`t5xxl_path`). A CLIP encoder does not fit there (it goes in
// the CLIP-L input), nor does a T5 where the model reads none.
Fit loadableTextEncoderFits(const ModelShape &diffusionModel, const ModelShape &textEncoder);
// Whether Load Models loads the T5 a diffusion model reads: Wan's, FLUX.1's, SD3's and Chroma's.
bool loadsT5(const ModelShape &diffusionModel);
// textEncoderFits for Load Models' CLIP-L input (`clip_l_path`): a CLIP encoder as wide as the
// pooled vector the diffusion model reads (FLUX.1's 768). A model that reads no CLIP takes none.
Fit loadableClipFits(const ModelShape &diffusionModel, const ModelShape &clip);
// Load Models' CLIP-G input (`clip_g_path`): SD3 reads CLIP-G (1280 wide) beside its CLIP-L and T5.
Fit loadableClipGFits(const ModelShape &diffusionModel, const ModelShape &clip);
// Load Models' CLIP Vision input (`clip_vision_path`): a CLIP vision file as wide as the model's img_emb takes
// (Wan 2.1 image-to-video, 1280 for CLIP-H). A model with no img_emb takes none.
Fit loadableClipVisionFits(const ModelShape &diffusionModel, const ModelShape &clipVision);
Fit vaeFits(const ModelShape &diffusionModel, const ModelShape &vae);
// A LoRA fits a diffusion model when the layers it changes that the model has are as wide in
// both, and at least one is found; none found tells nothing (another naming, as kohya's SDXL
// names against a UNet's); one of another width does not fit (a Klein 4B LoRA on Klein 9B).
// `mismatch`, when given, gets the first layer that is another width: its key and both widths.
struct LayerMismatch {
    QString layer;
    ModelShape::Widths lora, model;
};
Fit loraFits(const ModelShape &diffusionModel, const ModelShape &lora, LayerMismatch *mismatch = nullptr);

// readModelShape remembered per file, for as long as its size and modification time stay.
// Thread-safe.
class ModelShapes {
public:
    // The process's: every reader of headers shares it, so a file is read once.
    static ModelShapes &shared();

    std::optional<ModelShape> of(const QString &path);
    // What of() remembers for `path`, without reading it: false when it would have to read.
    bool known(const QString &path, std::optional<ModelShape> *shape);

private:
    struct Entry {
        qint64 size = -1;
        qint64 modified = 0;
        std::optional<ModelShape> shape;
    };
    QMutex m_mutex;
    QHash<QString, Entry> m_entries;
};

} // namespace fugue
