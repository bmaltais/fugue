#include "photocraft/photocraft_json.h"

#include <cmath>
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
