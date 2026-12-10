#pragma once

// The built-in node kernels, one function per file and per ticket, so tickets
// never edit the same file. Each adds the kernels for the manifests under
// src/nodes/manifests/ that it owns (spec 14.1).

#include "engine/node_kernel.h"

namespace fugue::nodes {

void addBasicKernels(Kernels &kernels);           // basic.cpp
void addCanvasKernels(Kernels &kernels);          // canvas_nodes.cpp
void addCameraMoveKernels(Kernels &kernels);      // camera_move.cpp
void addChangeMaskKernels(Kernels &kernels);      // change_mask.cpp
void addAlignToOriginalKernels(Kernels &kernels); // align_to_original.cpp
void addFitSilhouetteKernels(Kernels &kernels);      // fit_silhouette.cpp
void addColorMatchKernels(Kernels &kernels);      // color_match.cpp
void addComponentKernels(Kernels &kernels);       // components.cpp
void addCropStitchKernels(Kernels &kernels);      // crop_stitch.cpp
void addImageGenerationKernels(Kernels &kernels); // image_generation.cpp
void addImageSizeKernels(Kernels &kernels);       // image_size.cpp
void addMaskKernels(Kernels &kernels);            // mask.cpp
void addLutKernels(Kernels &kernels);             // lut.cpp
void addToneKernels(Kernels &kernels);            // tone_ops.cpp
void addDrawTextKernels(Kernels &kernels);        // draw_text.cpp
void addImageGridKernels(Kernels &kernels);       // image_grid.cpp
void addCollageKernels(Kernels &kernels);         // collage.cpp
void addPauseKernels(Kernels &kernels);           // pause.cpp
// A node that waits for a person's approval of one value (Pause; Video Frame picking by hand, 9.10): nothing when the run passes it,
// from its `resume`, its stored `approved` (the value's content hash) and `keeps` (its mode keeps the last approval); else the node's
// `waiting_for_you`, or `needs_person` on the command line, holding the value's hash. `what` is what the person does ("look at its
// value and press Continue"); `button` the node's button that goes on ("Continue"), which the waiting hint names.
std::optional<Error> approval(const NodeContext &context, const Value &value, bool keeps, const QString &what, const QString &button); // pause.cpp
// A row of a node's `loras` repeat (Apply LoRAs, Generate Video, 6.1.2): `lora_<n>`, `strength_<n>`, `enabled_<n>`. `on` when it
// is enabled and its strength is not 0: a row that is not on changes nothing.
struct LoraRow {
    int number = 0;
    QJsonObject lora;
    double strength = 1;
    bool on = true;
};
// The rows of the node's first repeat whose LoRA is picked, on or not, in row order.
QList<LoraRow> loraRows(const NodeContext &context); // components.cpp
void addMediaGenerationKernels(Kernels &kernels); // media_generation.cpp
void addPixelKernels(Kernels &kernels);           // pixel.cpp
void addSaveMediaKernels(Kernels &kernels);       // save_media.cpp
void addDynamicPromptKernels(Kernels &kernels);  // dynamic_prompt.cpp
void addTextTemplateKernels(Kernels &kernels);   // text_template.cpp
void addTextNodeKernels(Kernels &kernels);       // text_nodes.cpp
void addPromptStyleKernels(Kernels &kernels);    // prompt_style.cpp
// Style and Style Blend: the library text a node with an empty Description will use, for its cache key; empty when its own boxes are.
QString libraryKey(const Values &inputs);        // prompt_style.cpp
// Their error for a `style` id this machine does not have, with nothing typed in Description; nothing otherwise.
std::optional<Error> unknownStyle(const Values &inputs); // prompt_style.cpp
// Text Template's check of a template alone (the text editors name its first problem as it is typed): empty when it fills.
Errors checkTextTemplate(const QString &text);   // text_template.cpp
// Text Encode's prompt check (12.6): the highest item a prompt names by its list input's item label ("Picture 3",
// "<Picture 3>", case and the space ignored, with `itemLabel` "Picture %1") when that is above `linked`, the items the input holds;
// 0 when every one named is linked.
int unlinkedItemMentioned(const QString &prompt, const QString &itemLabel, int linked); // components.cpp
void addExpressionKernels(Kernels &kernels);     // expression.cpp
void addSwitchKernels(Kernels &kernels);         // switch.cpp
void addTextGenerationKernels(Kernels &kernels);  // text_generation.cpp
void addUpscaleKernels(Kernels &kernels);         // upscale.cpp
void addRestoreKernels(Kernels &kernels);         // restore.cpp
void addUpscaleVideoModelKernels(Kernels &kernels); // upscale_video_model.cpp
void addVideoFrameKernels(Kernels &kernels);       // video_frame.cpp
void addView3dKernels(Kernels &kernels);          // view_3d.cpp
void addPanoramaViewKernels(Kernels &kernels);   // panorama_view.cpp
void addObject3dKernels(Kernels &kernels);        // object_3d.cpp
void addRenderSplatKernels(Kernels &kernels);     // render_splat.cpp
void addStraightenSplatKernels(Kernels &kernels); // straighten_splat.cpp
void addSelectSplatRegionKernels(Kernels &kernels); // select_splat_region.cpp
void addCharacterKernels(Kernels &kernels);       // character.cpp
void addRemoveBackgroundKernels(Kernels &kernels); // remove_background.cpp
void addSegmentKernels(Kernels &kernels);          // segment.cpp
void addFindByTextKernels(Kernels &kernels);       // find_by_text.cpp
void addRemoveObjectKernels(Kernels &kernels);     // remove_object.cpp
void addDepthKernels(Kernels &kernels);            // depth.cpp

} // namespace fugue::nodes
