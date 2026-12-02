#include "photocraft/photocraft_json.h"

#include <cmath>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

namespace fugue::photocraft {

namespace {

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

namespace {

// What a row's `selection` or `prompt` says, or nothing for a word this version does not know.
std::optional<Need> needOf(const QJsonValue &value) {
    if (!value.isString())
        return std::nullopt;
    const QString word = value.toString();
    if (word == QLatin1String("required"))
        return Need::Required;
    if (word == QLatin1String("optional"))
        return Need::Optional;
    if (word == QLatin1String("none"))
        return Need::None;
    return std::nullopt;
}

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
        row.name = name.toString();
        row.fugueAction = fugueAction.toString();
        row.seed = seed.toBool();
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
            row.inputs.append(made);
        }
        // A word this version has no meaning for leaves the row out, as an action it has no words for: a newer companion may say more.
        const auto needSelection = needOf(selection);
        const auto needPrompt = needOf(prompt);
        const QString resultWord = result.toString();
        const bool knownResult = resultWord == QLatin1String("layer") || resultWord == QLatin1String("grow") || resultWord == QLatin1String("document");
        if (!needSelection || !needPrompt || !knownResult)
            continue;
        row.selection = *needSelection;
        row.prompt = *needPrompt;
        row.result = resultWord == QLatin1String("layer") ? ResultKind::Layer : resultWord == QLatin1String("grow") ? ResultKind::Grow : ResultKind::Document;
        rows.append(row);
    }
    return rows;
}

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
        out.event = Event::ofProgress(*at, *of, *preview);
    } else if (event == QLatin1String("done")) {
        FillResult result;
        result.outcome = Outcome::Done;
        result.layer = object->value(QLatin1String("layer")).toString();
        result.document = object->value(QLatin1String("document")).toString();
        const QJsonObject seconds = object->value(QLatin1String("seconds")).toObject();
        result.seconds = {seconds.value(QLatin1String("out")).toDouble(), seconds.value(QLatin1String("fugue")).toDouble(),
                          seconds.value(QLatin1String("back")).toDouble()};
        out.event = Event::ofResult(result);
    } else if (event == QLatin1String("failed")) {
        FillResult result;
        result.outcome = Outcome::Failed;
        result.reason = object->value(QLatin1String("reason")).toString();
        result.savedTo = object->value(QLatin1String("saved_to")).toString();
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

} // namespace fugue::photocraft
