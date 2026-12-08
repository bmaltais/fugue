#include "photocraft/photocraft_json.h"

#include <algorithm>
#include <cmath>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

namespace fugue::photocraft {

namespace {

// A seed: a whole number from 0 up to what a JSON number holds exactly (2^53 - 1). Fugue's seeds go past 32 bits.
std::optional<qint64> seedNumber(const QJsonValue &value) {
    if (!value.isDouble())
        return std::nullopt;
    const double number = value.toDouble();
    if (!std::isfinite(number) || number != std::floor(number) || number < 0 || number > 9007199254740991.0)
        return std::nullopt;
    return qint64(number);
}

// A whole number from a JSON number, or nothing.
std::optional<int> wholeNumber(const QJsonValue &value) {
    if (!value.isDouble())
        return std::nullopt;
    const double number = value.toDouble();
    if (!std::isfinite(number) || number != std::floor(number) || std::abs(number) > 1e9)
        return std::nullopt;
    return int(number);
}

// The object a text holds, or nothing with `*why` set (naming `what`).
std::optional<QJsonObject> objectOf(const QByteArray &text, const QString &what, QString *why) {
    QJsonParseError parse;
    const QJsonDocument document = QJsonDocument::fromJson(text, &parse);
    if (parse.error != QJsonParseError::NoError) {
        *why = QStringLiteral("%1 is not JSON (%2).").arg(what, parse.errorString());
        return std::nullopt;
    }
    if (!document.isObject()) {
        *why = QStringLiteral("%1 is not a JSON object.").arg(what);
        return std::nullopt;
    }
    return document.object();
}

// A string that may be absent or null.
std::optional<QString> optionalString(const QJsonObject &object, const char *key, QString *why) {
    const QJsonValue value = object.value(QLatin1String(key));
    if (value.isUndefined() || value.isNull())
        return QString();
    if (!value.isString()) {
        *why = QStringLiteral("\"%1\" is not text.").arg(QLatin1String(key));
        return std::nullopt;
    }
    return value.toString();
}

QString shortened(const QByteArray &line) {
    const QString text = QString::fromUtf8(line).trimmed();
    return text.size() > 160 ? text.left(160) + QChar(0x2026) : text;
}

} // namespace

std::optional<StatusReply> parseStatus(const QByteArray &text, QString *why) {
    const auto object = objectOf(text, QStringLiteral("The status"), why);
    if (!object)
        return std::nullopt;
    StatusReply reply;
    const QJsonValue connected = object->value(QLatin1String("connected"));
    if (!connected.isBool()) {
        *why = QStringLiteral("The status has no \"connected\" true or false.");
        return std::nullopt;
    }
    reply.connected = connected.toBool();
    const auto version = optionalString(*object, "version", why);
    const auto reason = version ? optionalString(*object, "reason", why) : std::nullopt;
    const auto code = reason ? optionalString(*object, "code", why) : std::nullopt;
    if (!version || !reason || !code)
        return std::nullopt;
    reply.code = *code;
    reply.version = *version;
    reply.reason = *reason;
    const QJsonValue document = object->value(QLatin1String("document"));
    if (!document.isUndefined() && !document.isNull()) {
        if (!document.isObject()) {
            *why = QStringLiteral("\"document\" is not an object.");
            return std::nullopt;
        }
        const QJsonObject fields = document.toObject();
        const auto width = wholeNumber(fields.value(QLatin1String("width")));
        const auto height = wholeNumber(fields.value(QLatin1String("height")));
        if (!fields.value(QLatin1String("name")).isString() || !width || !height || *width < 0 || *height < 0) {
            *why = QStringLiteral("\"document\" needs a name, a width and a height.");
            return std::nullopt;
        }
        reply.document = DocumentInfo{fields.value(QLatin1String("name")).toString(), *width, *height};
    }
    const QJsonValue selection = object->value(QLatin1String("selection"));
    if (!selection.isUndefined() && !selection.isNull()) {
        if (!selection.isObject()) {
            *why = QStringLiteral("\"selection\" is not an object.");
            return std::nullopt;
        }
        const QJsonObject fields = selection.toObject();
        const auto x = wholeNumber(fields.value(QLatin1String("x")));
        const auto y = wholeNumber(fields.value(QLatin1String("y")));
        const auto width = wholeNumber(fields.value(QLatin1String("width")));
        const auto height = wholeNumber(fields.value(QLatin1String("height")));
        if (!x || !y || !width || !height || *width < 0 || *height < 0) {
            *why = QStringLiteral("\"selection\" needs x, y, a width and a height.");
            return std::nullopt;
        }
        reply.selection = SelectionInfo{*x, *y, *width, *height};
    }
    // A selection with no picture, or a picture while not connected, is what the companion said: the panel reads the phase from the
    // first fact that is missing (phaseOfStatus), in the order connected, document, selection.
    return reply;
}

std::optional<LaunchReply> parseLaunch(const QByteArray &out, int exitCode, const QString &stderrTail, QString *why) {
    QString parseWhy;
    const auto object = objectOf(out, QStringLiteral("The answer of launch"), &parseWhy);
    if (exitCode != 0) {
        const QString said = object ? object->value(QLatin1String("error")).toString() : QString();
        if (!said.isEmpty())
            *why = said;
        else if (!stderrTail.trimmed().isEmpty())
            *why = stderrTail.trimmed();
        else
            *why = QStringLiteral("launch ended with code %1 and said nothing.").arg(exitCode);
        return std::nullopt;
    }
    if (!object) {
        *why = parseWhy;
        return std::nullopt;
    }
    const auto pid = wholeNumber(object->value(QLatin1String("pid")));
    const auto port = wholeNumber(object->value(QLatin1String("port")));
    if (!pid || !port || *pid <= 0 || *port <= 0) {
        *why = QStringLiteral("The answer of launch has no pid and port.");
        return std::nullopt;
    }
    return LaunchReply{*pid, *port};
}

std::optional<Need> needOf(const QString &word) {
    if (word == QLatin1String("required"))
        return Need::Required;
    if (word == QLatin1String("optional"))
        return Need::Optional;
    if (word == QLatin1String("none"))
        return Need::None;
    return std::nullopt;
}

std::optional<ResultKind> resultKindOf(const QString &word) {
    if (word == QLatin1String("layer"))
        return ResultKind::Layer;
    if (word == QLatin1String("grow"))
        return ResultKind::Grow;
    if (word == QLatin1String("document"))
        return ResultKind::Document;
    if (word == QLatin1String("selection"))
        return ResultKind::Selection;
    return std::nullopt;
}

QString wordOf(Need need) {
    switch (need) {
    case Need::Required: return QStringLiteral("required");
    case Need::Optional: return QStringLiteral("optional");
    case Need::None: return QStringLiteral("none");
    }
    return {};
}

QString wordOf(ResultKind kind) {
    switch (kind) {
    case ResultKind::Layer: return QStringLiteral("layer");
    case ResultKind::Grow: return QStringLiteral("grow");
    case ResultKind::Document: return QStringLiteral("document");
    case ResultKind::Selection: return QStringLiteral("selection");
    }
    return {};
}

namespace {

// What a row's `selection` or `prompt` says (a string), or nothing for a word this version does not know.
std::optional<Need> needOfValue(const QJsonValue &value) { return value.isString() ? needOf(value.toString()) : std::nullopt; }

} // namespace

std::optional<QList<ActionRow>> parseActions(const QByteArray &text, QString *why) {
    QJsonParseError parse;
    const QJsonDocument document = QJsonDocument::fromJson(text, &parse);
    if (parse.error != QJsonParseError::NoError) {
        *why = QStringLiteral("The list of actions is not JSON (%1).").arg(parse.errorString());
        return std::nullopt;
    }
    if (!document.isArray()) {
        *why = QStringLiteral("The list of actions is not a JSON list.");
        return std::nullopt;
    }
    QList<ActionRow> rows;
    int index = 0;
    for (const QJsonValue &value : document.array()) {
        ++index;
        const auto bad = [&](const QString &what) {
            *why = QStringLiteral("Action %1 of the list %2.").arg(index).arg(what);
            return std::nullopt;
        };
        if (!value.isObject())
            return bad(QStringLiteral("is not an object"));
        const QJsonObject object = value.toObject();
        const QJsonValue name = object.value(QLatin1String("name"));
        const QJsonValue fugueAction = object.value(QLatin1String("fugue_action"));
        const QJsonValue seed = object.value(QLatin1String("seed"));
        const QJsonValue inputs = object.value(QLatin1String("inputs"));
        if (!name.isString() || name.toString().isEmpty() || !fugueAction.isString() || fugueAction.toString().isEmpty())
            return bad(QStringLiteral("needs a name and a fugue_action"));
        if (!seed.isBool() || !inputs.isArray())
            return bad(QStringLiteral("needs \"seed\" true or false and a list of \"inputs\""));
        const QJsonValue selection = object.value(QLatin1String("selection"));
        const QJsonValue prompt = object.value(QLatin1String("prompt"));
        const QJsonValue result = object.value(QLatin1String("result"));
        if (!selection.isString() || !prompt.isString() || !result.isString())
            return bad(QStringLiteral("needs a selection, a prompt and a result"));
        ActionRow row;
        bool unknownResult = false; // a `results` word this version has no meaning for (below)
        row.name = name.toString();
        row.fugueAction = fugueAction.toString();
        row.seed = seed.toBool();
        // `count: {max: N}` is there for a row that makes variations; a row without it makes one result. A count that is not a whole number
        // from 2 up is no count (a newer companion may say more).
        if (const QJsonValue count = object.value(QLatin1String("count")); count.isObject())
            if (const auto max = wholeNumber(count.toObject().value(QLatin1String("max"))); max && *max >= 2)
                row.countMax = std::min(*max, 4);
        for (const QJsonValue &inputValue : inputs.toArray()) {
            const QJsonObject input = inputValue.toObject();
            const QJsonValue inputName = input.value(QLatin1String("name"));
            const QJsonValue choices = input.value(QLatin1String("choices"));
            const QJsonValue def = input.value(QLatin1String("default"));
            if (!inputValue.isObject() || !inputName.isString() || !choices.isArray() || (!def.isUndefined() && !def.isNull() && !def.isString()))
                return bad(QStringLiteral("has an input with no name, no list of choices or a default that is not text"));
            ActionInput made;
            made.name = inputName.toString();
            for (const QJsonValue &choice : choices.toArray()) {
                if (!choice.isString())
                    return bad(QStringLiteral("has a choice that is not text"));
                made.choices << choice.toString();
            }
            made.def = def.toString();
            // The optional keys of an input (photocraft_actions.h): a wrong type is a refusal, a missing key is none.
            const QJsonValue actionsValue = input.value(QLatin1String("fugue_actions"));
            if (!actionsValue.isUndefined() && !actionsValue.isNull()) {
                if (!actionsValue.isObject())
                    return bad(QStringLiteral("has an input whose fugue_actions is not an object"));
                const QJsonObject byChoice = actionsValue.toObject();
                for (auto it = byChoice.begin(); it != byChoice.end(); ++it) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        return bad(QStringLiteral("has a fugue_actions entry that is not an action name"));
                    made.fugueActions.insert(it.key(), it.value().toString());
                }
            }
            // How each choice answers (Create's Result as): a word this version has no meaning for leaves the row out, as for `result`.
            const QJsonValue resultsValue = input.value(QLatin1String("results"));
            if (!resultsValue.isUndefined() && !resultsValue.isNull()) {
                if (!resultsValue.isObject())
                    return bad(QStringLiteral("has an input whose results is not an object"));
                const QJsonObject byChoice = resultsValue.toObject();
                for (auto it = byChoice.begin(); it != byChoice.end(); ++it) {
                    if (const auto kind = resultKindOf(it.value().toString()))
                        made.results.insert(it.key(), *kind);
                    else
                        unknownResult = true;
                }
            }
            const QJsonValue dependsValue = input.value(QLatin1String("depends_on"));
            if (!dependsValue.isUndefined() && !dependsValue.isNull()) {
                const QJsonObject depends = dependsValue.toObject();
                const QJsonValue follows = depends.value(QLatin1String("input"));
                const QJsonValue byValue = depends.value(QLatin1String("choices"));
                if (!dependsValue.isObject() || !follows.isString() || follows.toString().isEmpty() || !byValue.isObject())
                    return bad(QStringLiteral("has an input whose depends_on has no input name and choices"));
                made.follows = follows.toString();
                const QJsonObject choicesObject = byValue.toObject();
                for (auto it = choicesObject.begin(); it != choicesObject.end(); ++it) {
                    if (!it.value().isArray())
                        return bad(QStringLiteral("has a depends_on choice that is not a list"));
                    QStringList offered;
                    for (const QJsonValue &choice : it.value().toArray()) {
                        if (!choice.isString())
                            return bad(QStringLiteral("has a depends_on choice that is not text"));
                        offered << choice.toString();
                    }
                    made.choicesBy.insert(it.key(), offered);
                }
            }
            // When the input matters (`only_when`): another input's value must be one of these.
            const QJsonValue onlyWhenValue = input.value(QLatin1String("only_when"));
            if (!onlyWhenValue.isUndefined() && !onlyWhenValue.isNull()) {
                const QJsonObject only = onlyWhenValue.toObject();
                const QJsonValue other = only.value(QLatin1String("input"));
                const QJsonValue values = only.value(QLatin1String("choices"));
                if (!onlyWhenValue.isObject() || !other.isString() || other.toString().isEmpty() || !values.isArray())
                    return bad(QStringLiteral("has an input whose only_when has no input name and choices"));
                made.onlyWhen = other.toString();
                for (const QJsonValue &choice : values.toArray()) {
                    if (!choice.isString())
                        return bad(QStringLiteral("has an only_when choice that is not text"));
                    made.onlyWhenChoices << choice.toString();
                }
            }
            // A number instead of choices (`range`, the Repaint margin), and an input a program shows apart (`advanced`).
            const QJsonValue rangeValue = input.value(QLatin1String("range"));
            if (!rangeValue.isUndefined() && !rangeValue.isNull()) {
                const QJsonObject range = rangeValue.toObject();
                const auto low = wholeNumber(range.value(QLatin1String("min")));
                const auto high = wholeNumber(range.value(QLatin1String("max")));
                if (!rangeValue.isObject() || !low || !high || *low > *high)
                    return bad(QStringLiteral("has an input whose range has no min and max"));
                made.numeric = true;
                made.low = *low;
                made.high = *high;
            }
            // A model file's name instead of choices (`model`, Fill's Model): which files it can take is Fugue's to list.
            const QJsonValue modelValue = input.value(QLatin1String("model"));
            if (!modelValue.isUndefined() && !modelValue.isNull()) {
                if (!modelValue.isBool())
                    return bad(QStringLiteral("has an input whose model is not true or false"));
                made.model = modelValue.toBool();
            }
            const QJsonValue advancedValue = input.value(QLatin1String("advanced"));
            if (!advancedValue.isUndefined() && !advancedValue.isNull()) {
                if (!advancedValue.isBool())
                    return bad(QStringLiteral("has an input whose advanced is not true or false"));
                made.advanced = advancedValue.toBool();
            }
            row.inputs.append(made);
        }
        // A word this version has no meaning for leaves the row out, as an action it has no words for: a newer companion may say more.
        const auto needSelection = needOfValue(selection);
        const auto needPrompt = needOfValue(prompt);
        const auto resultKind = resultKindOf(result.toString());
        if (!needSelection || !needPrompt || !resultKind || unknownResult)
            continue;
        row.selection = *needSelection;
        row.prompt = *needPrompt;
        row.result = *resultKind;
        rows.append(row);
    }
    return rows;
}

namespace {

// The variations a `done` line lists, or none. A `done` that says a job and a list that is not whole (a wrong type, a number out of order) has no
// variations here: the layers are in PhotoCraft all the same, and the window says the run is done as it does for one result.
Variations variationsOf(const QJsonObject &done) {
    const QJsonValue job = done.value(QLatin1String("job"));
    const QJsonValue list = done.value(QLatin1String("variations"));
    if (!job.isString() || job.toString().isEmpty() || !list.isArray())
        return {};
    Variations out;
    out.job = job.toString();
    for (const QJsonValue &value : list.toArray()) {
        const QJsonObject item = value.toObject();
        const auto index = wholeNumber(item.value(QLatin1String("index")));
        const QJsonValue layer = item.value(QLatin1String("layer"));
        const QJsonValue preview = item.value(QLatin1String("preview"));
        const QJsonValue seed = item.value(QLatin1String("seed"));
        if (!value.isObject() || !index || *index != out.items.size() + 1 || !layer.isString() || (!preview.isNull() && !preview.isUndefined() && !preview.isString())
            || (!seed.isNull() && !seed.isUndefined() && !seedNumber(seed)))
            return {};
        out.items.append({*index, layer.toString(), preview.toString(), seedNumber(seed).value_or(-1)});
    }
    const auto visible = wholeNumber(done.value(QLatin1String("visible")));
    out.visible = visible && *visible >= 1 && *visible <= out.items.size() ? *visible : 1;
    return out.items.size() > 1 ? out : Variations();
}

} // namespace

FillLine parseFillLine(const QByteArray &line) {
    FillLine out;
    QString why;
    const auto object = objectOf(line, QStringLiteral("A line of the fill"), &why);
    if (!object) {
        out.why = why + QLatin1Char(' ') + QStringLiteral("It said: %1").arg(shortened(line));
        return out;
    }
    const QJsonValue eventValue = object->value(QLatin1String("event"));
    if (!eventValue.isString()) {
        out.why = QStringLiteral("A line of the fill has no \"event\". It said: %1").arg(shortened(line));
        return out;
    }
    const QString event = eventValue.toString();
    if (event == QLatin1String("state")) {
        const QString state = object->value(QLatin1String("state")).toString();
        if (state == QLatin1String("handing_out"))
            out.event = Event::ofStep(Step::HandingOut);
        else if (state == QLatin1String("generating"))
            out.event = Event::ofStep(Step::Generating);
        else if (state == QLatin1String("handing_back"))
            out.event = Event::ofStep(Step::HandingBack);
        else {
            out.why = QStringLiteral("A state event names no state Fugue knows. It said: %1").arg(shortened(line));
            return out;
        }
    } else if (event == QLatin1String("progress")) {
        const auto at = wholeNumber(object->value(QLatin1String("step")));
        // `of` is the companion's estimate of the frame count and may be null (0: not known); `preview` may be null (no picture).
        const QJsonValue ofValue = object->value(QLatin1String("of"));
        const std::optional<int> of = ofValue.isNull() || ofValue.isUndefined() ? std::optional<int>(0) : wholeNumber(ofValue);
        const auto preview = optionalString(*object, "preview", &why);
        if (!at || !of || *at < 0 || *of < 0 || !preview) {
            out.why = QStringLiteral("A progress event needs a step, an of that is a number or null, and a preview that is a file or null. It said: %1").arg(shortened(line));
            return out;
        }
        // With a count above 1 the line says which variation it is for; a missing or odd pair is none (the line is still a frame).
        const auto variation = wholeNumber(object->value(QLatin1String("variation")));
        const auto variations = wholeNumber(object->value(QLatin1String("variations")));
        const bool known = variation && variations && *variation >= 1 && *variations >= *variation;
        out.event = Event::ofProgress(*at, *of, *preview, known ? *variation : 0, known ? *variations : 0);
    } else if (event == QLatin1String("done")) {
        FillResult result;
        result.outcome = Outcome::Done;
        result.layer = object->value(QLatin1String("layer")).toString();
        // Variations that are a document each (Create): how many pictures were opened.
        if (const QJsonValue documents = object->value(QLatin1String("documents")); documents.isArray() && documents.toArray().size() > 1)
            result.documents = int(documents.toArray().size());
        const QJsonObject seconds = object->value(QLatin1String("seconds")).toObject();
        result.seconds = {seconds.value(QLatin1String("out")).toDouble(), seconds.value(QLatin1String("fugue")).toDouble(),
                          seconds.value(QLatin1String("back")).toDouble()};
        result.variations = variationsOf(*object);
        out.event = Event::ofResult(result);
    } else if (event == QLatin1String("failed")) {
        FillResult result;
        result.outcome = Outcome::Failed;
        result.reason = object->value(QLatin1String("reason")).toString();
        result.savedTo = object->value(QLatin1String("saved_to")).toString();
        result.code = object->value(QLatin1String("code")).toString();
        out.event = Event::ofResult(result);
    } else if (event == QLatin1String("cancelled")) {
        FillResult result;
        result.outcome = Outcome::Cancelled;
        out.event = Event::ofResult(result);
    } else {
        out.kind = FillLine::Kind::Ignored; // a newer companion's event
        return out;
    }
    out.kind = FillLine::Kind::Event;
    return out;
}

SettleAnswer parseSettle(const QByteArray &out, int exitCode, const QString &stderrTail) {
    const auto refused = [](const QString &reason, const QString &code) {
        SettleAnswer answer;
        answer.kind = SettleAnswer::Kind::Refused;
        answer.reason = reason;
        answer.code = code;
        return answer;
    };
    QString why;
    const auto object = objectOf(out.trimmed(), QStringLiteral("The companion's answer"), &why);
    const QString event = object ? object->value(QLatin1String("event")).toString() : QString();
    if (event == QLatin1String("failed") || exitCode != 0) {
        const QString reason = object ? object->value(QLatin1String("reason")).toString() : QString();
        const QString code = object ? object->value(QLatin1String("code")).toString() : QString();
        if (!reason.isEmpty())
            return refused(reason, code.isEmpty() ? QStringLiteral("failed") : code);
        return refused(!stderrTail.trimmed().isEmpty() ? stderrTail.trimmed() : QStringLiteral("The companion ended with code %1 and said nothing.").arg(exitCode),
                       QStringLiteral("failed"));
    }
    SettleAnswer answer;
    if (event == QLatin1String("picked")) {
        const auto visible = wholeNumber(object->value(QLatin1String("visible")));
        if (!visible || *visible < 1)
            return refused(QStringLiteral("The companion's answer to the pick has no variation. It said: %1").arg(shortened(out)), QStringLiteral("failed"));
        answer.kind = SettleAnswer::Kind::Picked;
        answer.visible = *visible;
        return answer;
    }
    if (event == QLatin1String("kept")) {
        answer.kind = SettleAnswer::Kind::Kept;
        for (const QJsonValue &value : object->value(QLatin1String("kept")).toArray())
            if (const auto index = wholeNumber(value))
                answer.kept.append(*index);
        answer.layer = object->value(QLatin1String("layer")).toString();
        if (answer.kept.isEmpty())
            return refused(QStringLiteral("The companion's answer to the keep names no variation. It said: %1").arg(shortened(out)), QStringLiteral("failed"));
        return answer;
    }
    if (event == QLatin1String("discarded")) {
        answer.kind = SettleAnswer::Kind::Discarded;
        return answer;
    }
    return refused(object ? QStringLiteral("The companion said something Fugue cannot read. It said: %1").arg(shortened(out)) : why + QLatin1Char(' ') + QStringLiteral("It said: %1").arg(shortened(out)),
                   QStringLiteral("failed"));
}

} // namespace fugue::photocraft
