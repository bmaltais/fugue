#pragma once

// The input files of a workflow (Load Image's picture, a painted mask or canvas; spec Appendix A, 14.4): the
// literals that name files, which saving, opening a template and copying one out each rewrite or read.
// Which inputs hold one is InputSpec::holdsInputFile, the one predicate for all of them.

#include <QString>

#include <functional>

#include "engine/document.h"

namespace fugue {

class Registry;

// Calls `visit` with the node id, the input name and the value of every input that holds an input
// file (InputSpec::holdsInputFile: widget `file`, `mask` or `paint`) and whose value is a text literal, in the graph and in each group definition.
// A group instance's input counts when it feeds such an input, through nested groups. A node
// whose type is not installed is skipped. `visit` may change the value.
void forEachFileLiteral(Document &document, const Registry &registry,
                        const std::function<void(const QString &node, const QString &input, InputValue &value)> &visit);

// The same for every input that names a skill folder (InputSpec::holdsSkill, engine/skills.h).
void forEachSkillLiteral(Document &document, const Registry &registry,
                         const std::function<void(const QString &node, const QString &input, InputValue &value)> &visit);

} // namespace fugue
