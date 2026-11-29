// Which parts of a model each stage reads on a helper (one source for Fugue and the helper, as restore.h is).
//
// A staged job (encode, sample, decode, vae_encode) names every part of its model in params.context, the same set for every stage of a
// generation, so the stages share one engine context. The library's staged program keeps only the statements its result depends on
// (fugue_stage.cpp, Rendered::cut), so a stage loads only some parts:
//   - text.encode reads the text encoders (llm, t5xxl, clip_l, clip_g, clip_vision, the tokenizer). So does latent.sample of an edit (the
//     request has reference images) of Qwen Image or MOSS-Image: building its program, the library opens the text encoder's header to ask
//     whether it has a vision tower (generation_image.cpp, prompt_has_vision, for Qwen Image other than Layered, and MOSS-Image other than
//     its moss-image-edit layout, which this list does not tell apart). No other stage opens one: Wan's sample wants a clip_vision_path but
//     only as a name (generation_video.cpp), its vision encoder is cut with the text encoder, and decode and vae_encode get no references.
//   - the LoRAs go with text.encode and latent.sample only (Fugue sends them to those two).
//   - every stage reads the diffusion model or the checkpoint (the model's family is read from its header) and the VAE (the sample takes
//     the latent's shape from it; decode and vae_encode run it).
// Fugue's download on run asks a host only for the parts its stages read there (run_targets.cpp, helperStageReads), and the helper stands in
// for a part the stage does not read and the host does not have (standInFor), instead of refusing the job for it.
#pragma once

#include <string>

namespace fugue_helper {

enum class ModelPart { TextEncoder, Lora, Other };

// The part a context key of a job ("llm_path", "vae_path", "loras", ...) names.
inline ModelPart partOfContextKey(const std::string &key) {
    for (const char *text : {"llm_path", "t5xxl_path", "clip_l_path", "clip_g_path", "clip_vision_path", "tokenizer"})
        if (key == text)
            return ModelPart::TextEncoder;
    return key == "loras" ? ModelPart::Lora : ModelPart::Other;
}

// The part a Fugue resource type ("fugue/text-encoder", ...) is.
inline ModelPart partOfResource(const std::string &resource) {
    for (const char *text : {"fugue/text-encoder", "fugue/clip-vision", "fugue/tokenizer"})
        if (resource == text)
            return ModelPart::TextEncoder;
    return resource == "fugue/lora" ? ModelPart::Lora : ModelPart::Other;
}

// The library's model names (sd_get_model_version_name, `fugue-helper --inspect`'s "version") whose edit sample reads the text encoder.
inline bool editSampleReadsTextEncoder(const std::string &version) {
    return version == "Qwen Image" || version == "Qwen Image 2.1" || version == "MOSS-Image";
}

// What else decides it, for a sample: whether the request has reference images (an edit), and whether the model is one whose edit sample
// reads the text encoder (editSampleReadsTextEncoder; true when the model is not known).
struct StageFacts {
    bool references = false;
    bool editReadsTextEncoder = true;
};

// Whether a stage of `capability` reads `part`. A capability that is no staged one (upscale, restore, anything else) reads all it is given.
inline bool stageReads(const std::string &capability, ModelPart part, const StageFacts &facts = {}) {
    const bool staged = capability == "text.encode" || capability == "latent.sample" || capability == "latent.decode" || capability == "latent.encode";
    if (!staged)
        return true;
    switch (part) {
    case ModelPart::TextEncoder:
        return capability == "text.encode" || (capability == "latent.sample" && facts.references && facts.editReadsTextEncoder);
    case ModelPart::Lora:
        return capability == "text.encode" || capability == "latent.sample";
    case ModelPart::Other:
        break;
    }
    return true;
}

// What a job's context gets in place of a part the stage does not read and the host does not have: a path that names the file and is not
// there (the engine still wants a text encoder's path to build its program, and never opens it for such a stage). `root` is a models folder.
inline std::string standInFor(const std::string &root, const std::string &name) {
    return (root.empty() || root.back() == '/' ? root : root + "/") + "fugue-absent/" + name;
}

} // namespace fugue_helper
