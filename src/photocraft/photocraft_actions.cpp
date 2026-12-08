#include "photocraft/photocraft_actions.h"

#include <algorithm>
#include <cmath>

#include <QCoreApplication>
#include <QSet>

#include "engine/app_input.h"
#include "engine/canvas_act.h"
#include "look.h"
#include "photocraft/photocraft_json.h"

namespace fugue::photocraft {

namespace {

// Fugue's words, one table: the companion's name, then the words. The texts are listed with QT_TRANSLATE_NOOP and translated when they are
// shown. The labels are the Canvas task bar's (the names of its actions: Generative fill, Remove, Expand, Upscale, Remove background). The
// primary says what pressing it does, with the More menu's name where it fits (spec 4.3: Remove background on both). An action in More has
// one name: the menu's row, the segment that shows it once chosen (More grows to its widest name), the primary and PhotoCraft's Filter row.
struct ActionWords {
    const char *name;
    const char *label;
    const char *shortLabel;
    const char *verb;
    ActionPlace place = ActionPlace::Bar;
    const char *glyph = "";
    const char *description = nullptr;
    const char *promptLabel = nullptr;   // an action whose prompt is not "what to put in the selection" says what it is
    const char *promptBlocker = nullptr;
};
constexpr ActionWords kActions[] = {
    {"fill", QT_TRANSLATE_NOOP("PhotoCraft", "Generative fill"), QT_TRANSLATE_NOOP("PhotoCraft", "Fill"), QT_TRANSLATE_NOOP("PhotoCraft", "Generate"),
     ActionPlace::Bar, "", nullptr, QT_TRANSLATE_NOOP("PhotoCraft", "Describe what goes here, or leave empty to fill from around it")},
    {"remove", QT_TRANSLATE_NOOP("PhotoCraft", "Remove"), QT_TRANSLATE_NOOP("PhotoCraft", "Remove"), QT_TRANSLATE_NOOP("PhotoCraft", "Remove"),
     ActionPlace::Bar, "", QT_TRANSLATE_NOOP("PhotoCraft", "Removes what is selected and fills in from around it.")},
    {"expand", QT_TRANSLATE_NOOP("PhotoCraft", "Expand"), QT_TRANSLATE_NOOP("PhotoCraft", "Expand"), QT_TRANSLATE_NOOP("PhotoCraft", "Expand"),
     ActionPlace::Bar, "", nullptr, QT_TRANSLATE_NOOP("PhotoCraft", "Describe the new area (optional)")},
    {"create", QT_TRANSLATE_NOOP("PhotoCraft", "Create"), QT_TRANSLATE_NOOP("PhotoCraft", "Create"), QT_TRANSLATE_NOOP("PhotoCraft", "Create"),
     ActionPlace::Make, "image-plus", nullptr, QT_TRANSLATE_NOOP("PhotoCraft", "Describe the picture"), QT_TRANSLATE_NOOP("PhotoCraft", "Describe the picture.")},
    {"select", QT_TRANSLATE_NOOP("PhotoCraft", "Select by words"), QT_TRANSLATE_NOOP("PhotoCraft", "Select by words"), QT_TRANSLATE_NOOP("PhotoCraft", "Select by words"),
     ActionPlace::Select, "text-cursor-input", nullptr, QT_TRANSLATE_NOOP("PhotoCraft", "What to select, e.g. the left flower pot"),
     QT_TRANSLATE_NOOP("PhotoCraft", "Say what to select.")},
    {"select-subject", QT_TRANSLATE_NOOP("PhotoCraft", "Select subject"), QT_TRANSLATE_NOOP("PhotoCraft", "Select subject"), QT_TRANSLATE_NOOP("PhotoCraft", "Select subject"),
     ActionPlace::Select, "scan", QT_TRANSLATE_NOOP("PhotoCraft", "Finds the main subject and selects it.")},
    {"cutout", QT_TRANSLATE_NOOP("PhotoCraft", "Remove background"), QT_TRANSLATE_NOOP("PhotoCraft", "Remove background"), QT_TRANSLATE_NOOP("PhotoCraft", "Remove background"),
     ActionPlace::Picture, "scissors", QT_TRANSLATE_NOOP("PhotoCraft", "Puts the subject on a new layer and hides the rest.")},
    {"upscale", QT_TRANSLATE_NOOP("PhotoCraft", "Upscale"), QT_TRANSLATE_NOOP("PhotoCraft", "Upscale"), QT_TRANSLATE_NOOP("PhotoCraft", "Upscale"),
     ActionPlace::Picture, "scaling"},
};

struct InputWords {
    const char *name;
    const char *label;
};
constexpr InputWords kInputs[] = {
    {"ratio", QT_TRANSLATE_NOOP("PhotoCraft", "Shape")},
    {"orientation", QT_TRANSLATE_NOOP("PhotoCraft", "Orientation")},
    {"side", QT_TRANSLATE_NOOP("PhotoCraft", "Side")},
    {"amount", QT_TRANSLATE_NOOP("PhotoCraft", "Amount")},
    {"scale", QT_TRANSLATE_NOOP("PhotoCraft", "Scale")},
    {"method", QT_TRANSLATE_NOOP("PhotoCraft", "Method")},
    {"strength", QT_TRANSLATE_NOOP("PhotoCraft", "Strength")}, // Fugue's own name for it: the Canvas task bar's Advanced popover says it too
    {"model", QT_TRANSLATE_NOOP("PhotoCraft", "Model")}, // the task bar's Advanced popover says it too
    {"repaint_margin", QT_TRANSLATE_NOOP("PhotoCraft", "Margin")}, // Fugue's Repaint margin: the full name does not fit the 88 px label column
    {"size", QT_TRANSLATE_NOOP("PhotoCraft", "Size")},
    {"result_as", QT_TRANSLATE_NOOP("PhotoCraft", "Output")},
};

struct ChoiceWords {
    const char *input;
    const char *choice;
    const char *text;       // alone, on the chooser
    const char *inSentence; // inside a sentence ("Expanded right by 25%")
};
constexpr ChoiceWords kChoices[] = {
    {"ratio", "none", QT_TRANSLATE_NOOP("PhotoCraft", "One side"), QT_TRANSLATE_NOOP("PhotoCraft", "one side")},
    {"ratio", "original", QT_TRANSLATE_NOOP("PhotoCraft", "Original"), QT_TRANSLATE_NOOP("PhotoCraft", "the original shape")},
    {"ratio", "1:1", QT_TRANSLATE_NOOP("PhotoCraft", "1:1"), QT_TRANSLATE_NOOP("PhotoCraft", "1:1")},
    {"ratio", "5:4", QT_TRANSLATE_NOOP("PhotoCraft", "5:4"), QT_TRANSLATE_NOOP("PhotoCraft", "5:4")},
    {"ratio", "4:3", QT_TRANSLATE_NOOP("PhotoCraft", "4:3"), QT_TRANSLATE_NOOP("PhotoCraft", "4:3")},
    {"ratio", "3:2", QT_TRANSLATE_NOOP("PhotoCraft", "3:2"), QT_TRANSLATE_NOOP("PhotoCraft", "3:2")},
    {"ratio", "16:9", QT_TRANSLATE_NOOP("PhotoCraft", "16:9"), QT_TRANSLATE_NOOP("PhotoCraft", "16:9")},
    {"orientation", "landscape", QT_TRANSLATE_NOOP("PhotoCraft", "Landscape"), QT_TRANSLATE_NOOP("PhotoCraft", "landscape")},
    {"orientation", "portrait", QT_TRANSLATE_NOOP("PhotoCraft", "Portrait"), QT_TRANSLATE_NOOP("PhotoCraft", "portrait")},
    {"side", "left", QT_TRANSLATE_NOOP("PhotoCraft", "Left"), QT_TRANSLATE_NOOP("PhotoCraft", "left")},
    {"side", "right", QT_TRANSLATE_NOOP("PhotoCraft", "Right"), QT_TRANSLATE_NOOP("PhotoCraft", "right")},
    {"side", "top", QT_TRANSLATE_NOOP("PhotoCraft", "Top"), QT_TRANSLATE_NOOP("PhotoCraft", "top")},
    {"side", "bottom", QT_TRANSLATE_NOOP("PhotoCraft", "Bottom"), QT_TRANSLATE_NOOP("PhotoCraft", "bottom")},
    {"amount", "25%", QT_TRANSLATE_NOOP("PhotoCraft", "25%"), QT_TRANSLATE_NOOP("PhotoCraft", "25%")},
    {"amount", "50%", QT_TRANSLATE_NOOP("PhotoCraft", "50%"), QT_TRANSLATE_NOOP("PhotoCraft", "50%")},
    {"scale", "2x", QT_TRANSLATE_NOOP("PhotoCraft", "2×"), QT_TRANSLATE_NOOP("PhotoCraft", "2×")},
    {"scale", "3x", QT_TRANSLATE_NOOP("PhotoCraft", "3×"), QT_TRANSLATE_NOOP("PhotoCraft", "3×")},
    {"scale", "4x", QT_TRANSLATE_NOOP("PhotoCraft", "4×"), QT_TRANSLATE_NOOP("PhotoCraft", "4×")},
    {"method", "fast", QT_TRANSLATE_NOOP("PhotoCraft", "Fast"), QT_TRANSLATE_NOOP("PhotoCraft", "fast")},
    {"method", "best", QT_TRANSLATE_NOOP("PhotoCraft", "Best detail"), QT_TRANSLATE_NOOP("PhotoCraft", "best detail")},
    {"size", "square", QT_TRANSLATE_NOOP("PhotoCraft", "Square"), QT_TRANSLATE_NOOP("PhotoCraft", "square")},
    {"size", "landscape", QT_TRANSLATE_NOOP("PhotoCraft", "Landscape"), QT_TRANSLATE_NOOP("PhotoCraft", "landscape")},
    {"size", "portrait", QT_TRANSLATE_NOOP("PhotoCraft", "Portrait"), QT_TRANSLATE_NOOP("PhotoCraft", "portrait")},
    {"result_as", "image", QT_TRANSLATE_NOOP("PhotoCraft", "New image"), QT_TRANSLATE_NOOP("PhotoCraft", "a new image")},
    {"result_as", "layer", QT_TRANSLATE_NOOP("PhotoCraft", "New layer"), QT_TRANSLATE_NOOP("PhotoCraft", "a layer")},
};

QString said(const char *text) { return QCoreApplication::translate("PhotoCraft", text); }

const ActionWords *actionWords(const QString &name) {
    for (const ActionWords &words : kActions)
        if (name == QLatin1String(words.name))
            return &words;
    return nullptr;
}

// An own workflow's input as a row under Options (slice C), or nothing for one that keeps its default: the prompt, seed and model have rows of
// their own, and a number that is not whole, or has no range, is not asked. What it is comes from the App form's reading of its target.
std::optional<ShownInput> ownInput(const canvas::ActionInput &given, const Document &document, const Registry &registry) {
    const bool strength = given.role == QLatin1String("strength");
    if (!given.role.isEmpty() && !strength)
        return std::nullopt;
    const app::AppInput input = app::describeInput(given, document, &registry);
    ShownInput made;
    made.name = given.key();
    made.label = given.label.trimmed().isEmpty() ? made.name : given.label.trimmed(); // the person's words
    made.advanced = true;
    const auto range = [&](double scale) {
        made.numeric = true;
        made.low = int(std::ceil(input.binding.min.value_or(0) * scale - 1e-9));
        made.high = int(std::floor(input.binding.max.value_or(1.0) * scale + 1e-9));
        const double def = input.defaultValue.isDouble() ? input.defaultValue.toDouble() : input.initial.toDouble(made.high / scale);
        made.def = QString::number(std::clamp(int(std::lround(def * scale)), made.low, made.high));
        return made.low < made.high ? std::optional<ShownInput>(made) : std::nullopt;
    };
    if (strength) {
        made.label = said(QT_TRANSLATE_NOOP("PhotoCraft", "Strength"));
        made.percent = true;
        std::optional<ShownInput> out = range(100);
        if (out)
            out->low = std::max(out->low, 1); // nothing redrawn is no run
        return out;
    }
    if (input.kind == QLatin1String("toggle")) {
        made.choices = {{QStringLiteral("true"), said(QT_TRANSLATE_NOOP("PhotoCraft", "On"))}, {QStringLiteral("false"), said(QT_TRANSLATE_NOOP("PhotoCraft", "Off"))}};
        made.def = input.initial.toBool() ? QStringLiteral("true") : QStringLiteral("false");
        return made;
    }
    if (input.kind == QLatin1String("choice")) {
        for (const QString &word : *input.binding.choices)
            made.choices.append({word, word});
        made.def = input.initial.toString();
        return made;
    }
    if (input.kind == QLatin1String("number") && input.spec && input.spec->integer && input.binding.min && input.binding.max)
        return range(1);
    if (given.role.isEmpty() && input.spec && input.spec->widget() == QLatin1String("file")) {
        made.file = true;
        made.fileNeeded = app::isBlank(input.defaultValue);
        return made;
    }
    return std::nullopt;
}

} // namespace

QList<ShownAction> ownActions(const QList<canvas::ActionEntry> &entries, const QList<ActionRow> &companionRows, const Registry *registry) {
    QSet<QString> runByCompanion; // every Fugue action a companion row runs, a method's too (Upscale's Best detail)
    for (const ActionRow &row : companionRows) {
        if (row.name == QLatin1String(kWorkflowRoute))
            continue; // the route's marker names no action of Fugue's
        runByCompanion.insert(row.fugueAction);
        for (const ActionInput &input : row.inputs)
            for (const QString &id : input.fugueActions)
                runByCompanion.insert(id);
    }
    QList<ShownAction> out;
    for (const canvas::ActionEntry &entry : entries) {
        if (!entry.own || runByCompanion.contains(entry.id))
            continue;
        // By role, not by key: a role's input may carry a name of its own.
        const auto byRole = [&](const char *role) -> const canvas::ActionInput * {
            if (entry.action)
                for (const canvas::ActionInput &input : entry.action->inputs)
                    if (input.role == QLatin1String(role))
                        return &input;
            return nullptr;
        };
        const auto has = [&](const char *role) { return byRole(role) != nullptr; };
        if (entry.action && (entry.action->selection == QLatin1String("bounds") || has("layer")))
            continue;
        const bool broken = !entry.broken.isEmpty() || !entry.action;
        ShownAction shown;
        shown.row.name = QLatin1String(kWorkflowPrefix) + entry.id;
        shown.row.fugueAction = entry.id;
        shown.place = ActionPlace::Own;
        const QString name = entry.action ? entry.action->name.trimmed() : QString();
        shown.label = name.isEmpty() ? entry.id : name;
        shown.shortLabel = shown.label;
        shown.verb = said(QT_TRANSLATE_NOOP("PhotoCraft", "Run"));
        shown.glyph = entry.action && look::hasGlyph(entry.action->glyph) ? entry.action->glyph : QStringLiteral("workflow");
        if (broken) {
            shown.row.selection = Need::None; // nothing runs: the models line says why first
            out.append(shown);
            continue;
        }
        const canvas::ActionGraph &graph = entry.graph;
        if (graph.takesClick())
            continue;
        if (graph.makesSelection())
            shown.row.result = ResultKind::Selection;
        else if (!graph.news.isEmpty() && graph.writes.isEmpty())
            shown.row.result = ResultKind::Document;
        else if (!graph.writes.isEmpty() && graph.news.isEmpty())
            shown.row.result = ResultKind::Layer;
        else
            continue; // New and Write together, or neither
        const canvas::Action &action = *entry.action;
        shown.row.selection = needOf(action.selection).value_or(Need::Required);
        if (const canvas::ActionInput *prompt = byRole("prompt")) {
            shown.row.prompt = action.needsPrompt() ? Need::Required : Need::Optional;
            if (prompt->label.trimmed().compare(prompt->role, Qt::CaseInsensitive) != 0) // "Prompt" says nothing: the generic words do
                shown.promptLabel = prompt->label;
        } else {
            shown.description = action.description;
        }
        shown.row.seed = has("seed");
        shown.row.countMax = shown.row.seed && shown.row.result != ResultKind::Selection && graph.writes.size() <= 1 ? 4 : 1;
        if (const canvas::ActionInput *model = byRole("model")) {
            ShownInput made;
            made.name = model->key();
            made.label = said(QT_TRANSLATE_NOOP("PhotoCraft", "Model"));
            made.model = true;
            made.advanced = true;
            shown.inputs.append(made);
        }
        if (registry)
            for (const canvas::ActionInput &input : action.inputs)
                if (std::optional<ShownInput> made = ownInput(input, entry.document, *registry)) {
                    for (const canvas::ActionInput &other : action.inputs)
                        if (made->file && isSwitch(other) && !input.targets.isEmpty() && other.bypass.contains(input.targets.first().node))
                            made->fileSwitch = other.key();
                    shown.inputs.append(*made);
                }
        out.append(shown);
    }
    return out;
}

bool hasWordsForAction(const QString &name) { return actionWords(name) != nullptr; }

QString wordsOfChoice(const QString &input, const QString &choice, bool inSentence) {
    for (const ChoiceWords &words : kChoices)
        if (input == QLatin1String(words.input) && choice == QLatin1String(words.choice))
            return said(inSentence ? words.inSentence : words.text);
    return {};
}

QList<ShownAction> shownActions(const QList<ActionRow> &rows) {
    QList<ShownAction> out;
    for (const ActionRow &row : rows) {
        const ActionWords *words = actionWords(row.name);
        if (!words)
            continue;
        ShownAction shown;
        shown.row = row;
        shown.label = said(words->label);
        shown.shortLabel = said(words->shortLabel);
        shown.verb = said(words->verb);
        shown.place = words->place;
        shown.glyph = QLatin1String(words->glyph);
        if (words->description)
            shown.description = said(words->description);
        if (words->promptLabel)
            shown.promptLabel = said(words->promptLabel);
        if (words->promptBlocker)
            shown.promptBlocker = said(words->promptBlocker);
        for (const ActionInput &input : row.inputs) {
            const InputWords *label = nullptr;
            for (const InputWords &candidate : kInputs)
                if (input.name == QLatin1String(candidate.name))
                    label = &candidate;
            if (!label)
                continue;
            ShownInput made;
            made.name = input.name;
            made.label = said(label->label);
            made.advanced = input.advanced;
            if (input.model) {
                made.model = true; // a name, "" its default: nothing to word, so the choices stay empty
                shown.inputs.append(made);
                continue;
            }
            if (input.numeric) {
                made.numeric = true;
                made.percent = true; // the companion's numbers are percents (Strength, Margin)
                made.low = input.low;
                made.high = input.high;
                bool ok = false;
                const int def = input.def.toInt(&ok);
                made.def = QString::number(ok ? std::clamp(def, input.low, input.high) : input.low);
                shown.inputs.append(made);
                continue;
            }
            for (const QString &choice : input.choices)
                if (const QString text = wordsOfChoice(input.name, choice); !text.isEmpty())
                    made.choices.append({choice, text});
            if (made.choices.isEmpty())
                continue;
            made.def = made.choices.first().value;
            for (const ShownChoice &choice : std::as_const(made.choices))
                if (choice.value == input.def)
                    made.def = input.def;
            made.onlyWhen = input.onlyWhen;
            made.onlyWhenChoices = input.onlyWhenChoices;
            made.fugueActions = input.fugueActions;
            made.results = input.results;
            if (!input.follows.isEmpty())
                for (auto it = input.choicesBy.cbegin(); it != input.choicesBy.cend(); ++it) {
                    QList<ShownChoice> offered;
                    for (const QString &choice : it.value())
                        if (const QString text = wordsOfChoice(input.name, choice); !text.isEmpty())
                            offered.append({choice, text});
                    if (!offered.isEmpty())
                        made.choicesBy.insert(it.key(), offered);
                }
            if (!made.choicesBy.isEmpty())
                made.follows = input.follows;
            shown.inputs.append(made);
        }
        out.append(shown);
    }
    // In the table's order, not the companion's: the bar's Fill, Remove, Expand, then the More menu's groups (spec 4.3).
    const auto rank = [](const ShownAction &action) { return actionWords(action.row.name) - std::begin(kActions); };
    std::stable_sort(out.begin(), out.end(), [&](const ShownAction &a, const ShownAction &b) { return rank(a) < rank(b); });
    return out;
}

} // namespace fugue::photocraft
