// Style (spec 14.2): the prompt and a style's text, as the node's boxes hold it, made one
// prompt (engine/prompt_styles.h). No language model; Style Blend (text_generation.cpp) has one.
// The `style` input only says which style the boxes were filled from.

#include "engine/node_kernel.h"
#include "engine/prompt_styles.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

QString libraryKey(const Values &inputs) {
    const auto text = [&inputs](const char *name) { return inputs.value(QLatin1String(name)).text(); };
    const StyleTexts boxes = resolvedStyle(text("style"), styleUseOf(text("use")), {text("description"), text("keep"), text("negative")});
    if (boxes.description == text("description"))
        return {};
    return boxes.description + QChar(0x1f) + boxes.keep + QChar(0x1f) + boxes.negative;
}

std::optional<Error> unknownStyle(const Values &inputs) {
    const auto text = [&inputs](const char *name) { return inputs.value(QLatin1String(name)).text(); };
    const QString id = text("style");
    // A known style always has a text, so an empty one here means the id names nothing.
    if (id.isEmpty() || !resolvedStyle(id, styleUseOf(text("use")), {text("description"), text("keep"), text("negative")}).description.trimmed().isEmpty())
        return std::nullopt;
    return makeError(QStringLiteral("node_failed"), QStringLiteral("The style \u201c%1\u201d is not on this computer, and Description is empty.").arg(id),
                     QStringLiteral("Pick a style, or type the description."));
}

namespace {

class StyleKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const auto text = [&context](const char *name) { return context.input(QLatin1String(name)).text(); };
        if (const std::optional<Error> unknown = unknownStyle(context.inputs))
            return *unknown;
        const StyleTexts boxes = textsOf(context.inputs);
        const QString made = composeStyled({text("prompt"), boxes.description, boxes.keep, styleUseOf(text("use"))});
        return Values{{QStringLiteral("text"), Value(made)}, {QStringLiteral("negative"), Value(boxes.negative)}};
    }
    QString keyExtra(const Values &inputs) const override { return libraryKey(inputs); }

private:
    static StyleTexts textsOf(const Values &inputs) {
        const auto text = [&inputs](const char *name) { return inputs.value(QLatin1String(name)).text(); };
        return resolvedStyle(text("style"), styleUseOf(text("use")), {text("description"), text("keep"), text("negative")});
    }
};

} // namespace

void addPromptStyleKernels(Kernels &kernels) {
    kernels.add(QStringLiteral("fugue/style"), std::make_shared<StyleKernel>());
}

} // namespace fugue::nodes
