#pragma once

// A test's own workflow (PhotoCraft panel, slice 5 C): what CanvasActions would find for a person's template with one input of each kind.

#include <QJsonDocument>
#include <QJsonObject>

#include "engine/canvas_act.h"
#include "engine/registry.h"

namespace test_support {

// An own workflow with one input of each kind under Options (slice 5 C), on a node type of its own: a choice, a toggle, a switch, a whole number,
// a number that is not whole, strength, and a picture file. `registry` gets the node type.
inline fugue::canvas::ActionEntry knobs(fugue::Registry &registry) {
    const fugue::Errors added = registry.addManifest(QJsonDocument::fromJson(R"({"manifest": 1, "id": "io.example.tools/knobs", "version": "1.0.0", "name": "Knobs",
        "runtime": {"kind": "builtin"}, "inputs": [
        {"name": "look", "type": "text", "choices": ["soft", "hard", "flat"], "default": "hard"},
        {"name": "sharpen", "type": "boolean", "default": true},
        {"name": "steps", "type": "number", "integer": true, "min": 1, "max": 50, "default": 8},
        {"name": "cfg", "type": "number", "min": 0, "max": 10, "default": 1.5},
        {"name": "denoise", "type": "number", "min": 0, "max": 1, "default": 1},
        {"name": "amount", "type": "number", "min": 0, "default": 0.5},
        {"name": "file", "type": "text", "widget": "file"}],
        "outputs": [{"name": "text", "type": "text"}]})").object());
    if (fugue::hasErrors(added))
        qFatal("bad fixture manifest: %s", qPrintable(added.first().message));
    registry.setPackVersion(QStringLiteral("io.example.tools"), QStringLiteral("1.0.0"));
    fugue::canvas::ActionEntry out;
    out.id = QStringLiteral("knobs");
    out.own = true;
    out.document = fugue::Document::load(R"({"fugue": 1, "graph": {"nodes": {"k": {"type": "io.example.tools/knobs", "version": "1.0.0", "inputs": {"steps": 12}},
        "extra": {"type": "io.example.tools/knobs", "version": "1.0.0"}}}})").value();
    fugue::canvas::Action action;
    action.name = QStringLiteral("Knobs");
    const auto input = [&](const QString &role, const QString &name, const QString &target, const QString &label = {}) {
        fugue::canvas::ActionInput made;
        made.role = role;
        made.name = name;
        if (!target.isEmpty())
            made.targets << *fugue::PortRef::parse(target);
        made.label = label;
        action.inputs << made;
        return &action.inputs.last();
    };
    input({}, "look", "k.look", "Look");
    input({}, "sharpen", "k.sharpen");
    input({}, "extra", {}, "Extra pass")->bypass = QStringList{"extra"}; // a switch
    input({}, "steps", "k.steps", "Steps");
    input({}, "cfg", "k.cfg", "Guidance"); // not whole: keeps its default
    input("strength", {}, "k.denoise")->min = 0.05;
    input({}, "reference", "k.file", "Reference");
    out.action = action;
    out.graph.writes = QStringList{"write"};
    return out;
}

} // namespace test_support
