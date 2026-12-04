// Style (spec 14.2): the prompt and a style's text, as the node's boxes hold it, made one
// prompt (engine/prompt_styles.h). No language model; Style Blend (text_generation.cpp) has one.
// The `style` input only says which style the boxes were filled from.

#include "engine/node_kernel.h"
#include "engine/prompt_styles.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

class StyleKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const auto text = [&context](const char *name) { return context.input(QLatin1String(name)).text(); };
        const QString made = composeStyled({text("prompt"), text("description"), text("keep"), styleUseOf(text("use"))});
        return Values{{QStringLiteral("text"), Value(made)}, {QStringLiteral("negative"), Value(text("negative"))}};
    }
};

} // namespace

void addPromptStyleKernels(Kernels &kernels) {
    kernels.add(QStringLiteral("fugue/style"), std::make_shared<StyleKernel>());
}

} // namespace fugue::nodes
