#include "document.h"

#include "engine/registry.h"
#include "engine/host_availability.h"

#include "engine/canonical.h"
#include "engine/hash.h"
#include "engine/ids.h"
#include "engine/json.h"
#include "engine/model_use.h"
#include "engine/port_type.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSet>

#include <algorithm>

#include <cmath>

namespace fugue {

namespace {

const QString invalidDocument = QStringLiteral("invalid_document");

QString shown(const QJsonValue &value) {
    if (value.isUndefined())
        return QStringLiteral("nothing");
    return QString::fromUtf8(canonicalJson(value).value_or("?"));
}

// Where an error is: the message prefix and the node it is about.
struct Place {
    QString prefix; // "Group local/x: " inside a group definition, else empty
    QString node;   // the node id, or empty
    QString input;
    QString output;

    QString nodeText() const {
        return prefix + (prefix.isEmpty() ? QStringLiteral("Node ") : QStringLiteral("node ")) + node +
               QStringLiteral(": ");
    }
};

class Checker {
public:
    explicit Checker(Errors &errors) : m_errors(errors) {}

    void fail(const Place &place, const QString &message, const QJsonArray &valid = {}) {
        Error error = makeError(invalidDocument, message);
        error.node = place.node;
        error.input = place.input;
        error.output = place.output;
        error.valid = valid;
        m_errors << error;
        m_failed = true;
    }

    void fail(const QString &message) { fail(Place{}, message); }

    bool failed() const { return m_failed; }
    qsizetype count() const { return m_errors.size(); }

private:
    Errors &m_errors;
    bool m_failed = false;
};

bool isWhole(const QJsonValue &v) {
    return v.isDouble() && v.toDouble() == std::trunc(v.toDouble());
}

// --- input values -----------------------------------------------------------

std::optional<InputValue> readValue(Checker &c, const Place &place, const QJsonValue &v, bool inList) {
    const QString at = place.node.isEmpty() ? place.prefix + QStringLiteral("Exposed input ") + place.input +
                                                  QStringLiteral(": ")
                                            : place.nodeText() + QStringLiteral("input ") + place.input +
                                                  QStringLiteral(": ");
    if (v.isNull()) {
        c.fail(place, at + QStringLiteral("null is not a value; leave the input out."));
        return std::nullopt;
    }
    if (v.isBool() || v.isDouble() || v.isString())
        return InputValue::fromJson(v);
    if (v.isArray()) {
        if (inList) {
            c.fail(place, at + QStringLiteral("a list cannot hold a list."));
            return std::nullopt;
        }
        bool ok = true;
        for (const QJsonValue item : v.toArray())
            ok &= readValue(c, place, item, true).has_value();
        return ok ? std::optional<InputValue>(InputValue::fromJson(v)) : std::nullopt;
    }

    const QJsonObject o = v.toObject();
    const auto onlyKey = [&](const char *key) {
        bool ok = true;
        for (auto it = o.begin(); it != o.end(); ++it)
            if (it.key() != QLatin1String(key)) {
                c.fail(place, at + QStringLiteral("an object with \"%1\" has no other keys; remove \"%2\".")
                                       .arg(QLatin1String(key), it.key()));
                ok = false;
            }
        return ok;
    };

    if (o.contains("from")) {
        const std::optional<PortRef> from = PortRef::parse(o.value("from").toString());
        bool ok = onlyKey("from");
        if (!o.value("from").isString() || !from || !isNodeId(from->node) || !isPortName(from->port)) {
            c.fail(place, at + QStringLiteral("\"from\" must be \"<node id>.<output name>\", not %1.")
                                   .arg(shown(o.value("from"))));
            ok = false;
        }
        return ok ? std::optional<InputValue>(InputValue::fromJson(v)) : std::nullopt;
    }
    if (o.contains("auto")) {
        bool ok = onlyKey("auto");
        if (o.value("auto") != QJsonValue("random")) {
            c.fail(place, at + QStringLiteral("\"auto\" must be \"random\", not %1.").arg(shown(o.value("auto"))),
                   QJsonArray{"random"});
            ok = false;
        }
        return ok ? std::optional<InputValue>(InputValue::fromJson(v)) : std::nullopt;
    }
    if (o.contains("resource")) {
        bool ok = true;
        const std::optional<PortType> type = PortType::parse(o.value("resource").toString());
        if (!o.value("resource").isString() || !type || type->isBuiltin() || type->isAny()) {
            c.fail(place, at + QStringLiteral("\"resource\" must be a declared resource type id, not %1.")
                                   .arg(shown(o.value("resource"))));
            ok = false;
        }
        if (o.contains("hash") && !isSha256(o.value("hash").toString())) {
            c.fail(place, at + QStringLiteral("\"hash\" must be \"sha256:\" and 64 lowercase hex digits, not %1.")
                                   .arg(shown(o.value("hash"))));
            ok = false;
        }
        if (o.contains("name") && !o.value("name").isString()) {
            c.fail(place, at + QStringLiteral("a resource handle's \"name\" must be a string."));
            ok = false;
        }
        for (const char *key : {"derived", "needs"})
            if (o.contains(QLatin1String(key)) && !o.value(QLatin1String(key)).isObject()) {
                c.fail(place, at + QStringLiteral("a resource handle's \"%1\" must be an object.")
                                       .arg(QLatin1String(key)));
                ok = false;
            }
        if (o.contains("path")) {
            c.fail(place, at + QStringLiteral("a resource handle never holds a path; Fugue finds the file by "
                                              "its hash. Remove \"path\"."));
            ok = false;
        }
        return ok ? std::optional<InputValue>(InputValue::fromJson(v)) : std::nullopt;
    }
    c.fail(place, at + QStringLiteral("an object value must be a link {\"from\": ...}, {\"auto\": \"random\"} "
                                      "or a resource handle {\"resource\": ...}, not %1.")
                           .arg(shown(v)));
    return std::nullopt;
}

// --- nodes ------------------------------------------------------------------

std::optional<Node> readNode(Checker &c, const QString &prefix, const QString &id, const QJsonValue &v) {
    const Place place{prefix, id, {}, {}};
    if (!v.isObject()) {
        c.fail(place, place.nodeText().chopped(2) + QStringLiteral(" must be an object."));
        return std::nullopt;
    }
    const QJsonObject o = v.toObject();
    const QString at = place.nodeText();
    bool ok = true;
    const auto fail = [&](const QString &message, const QJsonArray &valid = {}) {
        c.fail(place, at + message, valid);
        ok = false;
    };

    Node node;
    node.type = o.value("type").toString();
    if (!isTypeId(node.type))
        fail(QStringLiteral("\"type\" must be a node type or group id such as \"fugue/text\", not %1.")
                 .arg(shown(o.value("type"))));
    if (const std::optional<Version> version = Version::parse(o.value("version").toString()))
        node.version = *version;
    else
        fail(QStringLiteral("\"version\" must be a semver version such as \"1.0.0\", not %1.")
                 .arg(shown(o.value("version"))));

    if (o.contains("mode")) {
        // "normal" is the absence of `mode`, never written.
        const std::optional<NodeMode> mode = parseNodeMode(o.value("mode").toString());
        if (mode && *mode != NodeMode::Normal)
            node.mode = *mode;
        else
            fail(QStringLiteral("\"mode\" must be \"bypass\" or \"mute\", not %1; leave it out for normal.")
                     .arg(shown(o.value("mode"))),
                 QJsonArray{nodeModeName(NodeMode::Bypass), nodeModeName(NodeMode::Mute)});
    }
    for (const auto &[key, out] : {std::pair<const char *, QString *>{"provider", &node.provider},
                                   std::pair<const char *, QString *>{"frozen", &node.frozen}}) {
        const QJsonValue value = o.value(QLatin1String(key));
        if (value.isUndefined())
            continue;
        if (!value.isString() || value.toString().isEmpty())
            fail(QStringLiteral("\"%1\" must be a non-empty string, not %2.").arg(QLatin1String(key), shown(value)));
        *out = value.toString();
    }
    const QJsonValue inputs = o.value("inputs");
    if (!inputs.isUndefined() && !inputs.isObject())
        fail(QStringLiteral("\"inputs\" must be an object keyed by input name."));
    const QJsonObject inputObject = inputs.toObject();
    for (auto it = inputObject.begin(); it != inputObject.end(); ++it) {
        Place inputPlace = place;
        inputPlace.input = it.key();
        if (!isPortName(it.key())) {
            c.fail(inputPlace, at + QStringLiteral("input name \"%1\" must match [a-z][a-z0-9_]*.").arg(it.key()));
            ok = false;
            continue;
        }
        if (const std::optional<InputValue> value = readValue(c, inputPlace, it.value(), false))
            node.inputs.insert(it.key(), *value);
        else
            ok = false;
    }

    for (auto it = o.begin(); it != o.end(); ++it)
        if (!QStringList{"type", "version", "inputs", "mode", "provider", "frozen"}.contains(it.key()))
            node.extra.insert(it.key(), it.value());
    return ok ? std::optional<Node>(node) : std::nullopt;
}

Nodes readNodes(Checker &c, const QString &prefix, const QJsonValue &v, const QString &where) {
    Nodes nodes;
    if (!v.isObject()) {
        c.fail(prefix + QStringLiteral("\"%1\" must be an object keyed by node id.").arg(where));
        return nodes;
    }
    const QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (!isNodeId(it.key())) {
            c.fail(prefix + QStringLiteral("Node id \"%1\" must match [a-z][a-z0-9_-]{0,31}; '.' and '/' are "
                                           "separators.")
                                .arg(it.key()));
            continue;
        }
        if (const std::optional<Node> node = readNode(c, prefix, it.key(), it.value()))
            nodes.insert(it.key(), *node);
    }
    return nodes;
}

// --- groups -----------------------------------------------------------------

bool isInnerRef(const std::optional<PortRef> &ref) {
    return ref && isNodeId(ref->node) && isPortName(ref->port);
}

std::optional<GroupDefinition> readGroup(Checker &c, const QString &id, const QJsonValue &v) {
    const QString prefix = QStringLiteral("Group ") + id + QStringLiteral(": ");
    if (!v.isObject()) {
        c.fail(QStringLiteral("Group %1 must be an object.").arg(id));
        return std::nullopt;
    }
    const QJsonObject o = v.toObject();
    bool ok = true;
    const auto fail = [&](const Place &place, const QString &message) {
        c.fail(place, prefix + message);
        ok = false;
    };

    GroupDefinition group;
    if (const std::optional<Version> version = Version::parse(o.value("version").toString()))
        group.version = *version;
    else
        fail({}, QStringLiteral("\"version\" must be a semver version such as \"1.0.0\", not %1.")
                     .arg(shown(o.value("version"))));
    group.name = o.value("name").toString();
    if (!o.value("name").isString() || group.name.isEmpty())
        fail({}, QStringLiteral("\"name\" must be a display name."));
    for (const auto &[key, out] : {std::pair<const char *, QString *>{"description", &group.description},
                                   std::pair<const char *, QString *>{"category", &group.category}}) {
        const QJsonValue value = o.value(QLatin1String(key));
        if (!value.isUndefined() && !value.isString())
            fail({}, QStringLiteral("\"%1\" must be a string.").arg(QLatin1String(key)));
        *out = value.toString();
    }

    // Exposed inputs.
    if (!o.value("inputs").isArray())
        fail({}, QStringLiteral("\"inputs\" must be a list of exposed inputs (it may be empty)."));
    QSet<QString> seen;
    for (const QJsonValue entry : o.value("inputs").toArray()) {
        const QJsonObject e = entry.toObject();
        GroupInput input;
        input.name = e.value("name").toString();
        const Place place{prefix, {}, input.name, {}};
        const QString at = QStringLiteral("exposed input ") + input.name + QStringLiteral(": ");
        bool inputOk = true;
        const auto inputFail = [&](const QString &message) {
            fail(place, at + message);
            inputOk = false;
        };
        if (!entry.isObject() || !isPortName(input.name)) {
            fail(place, QStringLiteral("an exposed input needs a \"name\" matching [a-z][a-z0-9_]*, not %1.")
                            .arg(shown(e.value("name"))));
            continue;
        }
        if (seen.contains(input.name))
            inputFail(QStringLiteral("the name is used more than once."));
        seen.insert(input.name);

        const QJsonValue targets = e.value("targets");
        if (!targets.isArray() || targets.toArray().isEmpty())
            inputFail(QStringLiteral("\"targets\" must list at least one \"<inner node id>.<input name>\"."));
        for (const QJsonValue target : targets.toArray()) {
            const std::optional<PortRef> ref = PortRef::parse(target.toString());
            if (!target.isString() || !isInnerRef(ref))
                inputFail(QStringLiteral("target %1 must be \"<inner node id>.<input name>\".").arg(shown(target)));
            else
                input.targets << *ref;
        }
        for (const auto &[key, out] : {std::pair<const char *, QString *>{"label", &input.label},
                                       std::pair<const char *, QString *>{"section", &input.section}}) {
            const QJsonValue value = e.value(QLatin1String(key));
            if (!value.isUndefined() && !value.isString())
                inputFail(QStringLiteral("\"%1\" must be a string.").arg(QLatin1String(key)));
            *out = value.toString();
        }
        for (const auto &[key, out] : {std::pair<const char *, std::optional<double> *>{"min", &input.min},
                                       std::pair<const char *, std::optional<double> *>{"max", &input.max}}) {
            const QJsonValue value = e.value(QLatin1String(key));
            if (value.isUndefined())
                continue;
            if (!value.isDouble())
                inputFail(QStringLiteral("\"%1\" must be a number.").arg(QLatin1String(key)));
            else
                *out = value.toDouble();
        }
        if (e.contains("choices")) {
            QStringList choices;
            bool strings = e.value("choices").isArray();
            for (const QJsonValue choice : e.value("choices").toArray()) {
                strings &= choice.isString();
                choices << choice.toString();
            }
            if (!strings || choices.isEmpty())
                inputFail(QStringLiteral("\"choices\" must be a non-empty list of strings."));
            input.choices = choices;
        }
        if (e.contains("default")) {
            const std::optional<InputValue> value = readValue(c, place, e.value("default"), false);
            if (!value)
                inputOk = ok = false;
            else if (value->kind() == InputValue::Kind::Link)
                inputFail(QStringLiteral("a default cannot be a link."));
            input.defaultValue = value;
        }
        for (auto it = e.begin(); it != e.end(); ++it)
            if (!QStringList{"name", "targets", "label", "section", "default", "min", "max", "choices"}.contains(
                    it.key()))
                input.extra.insert(it.key(), it.value());
        if (inputOk)
            group.inputs << input;
    }

    // Exposed outputs.
    if (!o.value("outputs").isArray())
        fail({}, QStringLiteral("\"outputs\" must be a list of exposed outputs (it may be empty)."));
    seen.clear();
    for (const QJsonValue entry : o.value("outputs").toArray()) {
        const QJsonObject e = entry.toObject();
        GroupOutput output;
        output.name = e.value("name").toString();
        const Place place{prefix, {}, {}, output.name};
        const QString at = QStringLiteral("exposed output ") + output.name + QStringLiteral(": ");
        if (!entry.isObject() || !isPortName(output.name)) {
            fail(place, QStringLiteral("an exposed output needs a \"name\" matching [a-z][a-z0-9_]*, not %1.")
                            .arg(shown(e.value("name"))));
            continue;
        }
        if (seen.contains(output.name))
            fail(place, at + QStringLiteral("the name is used more than once."));
        seen.insert(output.name);
        const std::optional<PortRef> from = PortRef::parse(e.value("from").toString());
        if (!e.value("from").isString() || !isInnerRef(from)) {
            fail(place, at + QStringLiteral("\"from\" must be \"<inner node id>.<output name>\", not %1.")
                                 .arg(shown(e.value("from"))));
            continue;
        }
        output.from = *from;
        if (e.contains("label")) {
            if (!e.value("label").isString())
                fail(place, at + QStringLiteral("\"label\" must be text, not %1.").arg(shown(e.value("label"))));
            output.label = e.value("label").toString();
        }
        for (auto it = e.begin(); it != e.end(); ++it)
            if (it.key() != "name" && it.key() != "from" && it.key() != "label")
                output.extra.insert(it.key(), it.value());
        group.outputs << output;
    }

    const qsizetype before = c.count();
    group.nodes = readNodes(c, prefix, o.value("nodes"), QStringLiteral("nodes"));
    if (c.count() != before)
        ok = false;

    for (auto it = o.begin(); it != o.end(); ++it)
        if (!QStringList{"version", "name", "description", "category", "inputs", "outputs", "nodes"}.contains(
                it.key()))
            group.extra.insert(it.key(), it.value());
    return ok ? std::optional<GroupDefinition>(group) : std::nullopt;
}

// --- layout and requires: shape only ------------------------------------------

bool isNumbers(const QJsonValue &v, int count) {
    const QJsonArray array = v.toArray();
    if (!v.isArray() || array.size() != count)
        return false;
    for (const QJsonValue item : array)
        if (!item.isDouble())
            return false;
    return true;
}

class ShapeCheck {
public:
    explicit ShapeCheck(Checker &c) : m_c(c) {}

    // Checks o[key] when present; `test` says whether the value is right.
    template <typename Test>
    void field(const QJsonObject &o, const QString &path, const char *key, Test test, const char *what) {
        const QJsonValue v = o.value(QLatin1String(key));
        if (!v.isUndefined() && !test(v))
            m_c.fail(QStringLiteral("%1.%2 must be %3.").arg(path, QLatin1String(key), QLatin1String(what)));
    }

    bool object(const QJsonValue &v, const QString &path) {
        if (v.isObject())
            return true;
        m_c.fail(QStringLiteral("%1 must be an object.").arg(path));
        return false;
    }

    bool list(const QJsonValue &v, const QString &path) {
        if (v.isArray())
            return true;
        m_c.fail(QStringLiteral("%1 must be a list.").arg(path));
        return false;
    }

    void layout(const QJsonObject &o, const QString &path, bool top) {
        const auto isPair = [](const QJsonValue &v) { return isNumbers(v, 2); };
        const auto isString = [](const QJsonValue &v) { return v.isString(); };
        const auto isBool = [](const QJsonValue &v) { return v.isBool(); };
        const auto isStrings = [](const QJsonValue &v) {
            if (!v.isArray())
                return false;
            for (const QJsonValue item : v.toArray())
                if (!item.isString())
                    return false;
            return true;
        };

        // "gap" is not checked: the canvas ignores a value it cannot use, and a spacing is no reason to refuse a workflow.
        if (o.contains("nodes") && object(o.value("nodes"), path + ".nodes")) {
            const QJsonObject nodes = o.value("nodes").toObject();
            for (auto it = nodes.begin(); it != nodes.end(); ++it) {
                const QString at = path + ".nodes." + it.key();
                if (!object(it.value(), at))
                    continue;
                const QJsonObject n = it.value().toObject();
                field(n, at, "pos", isPair, "a pair of numbers [x, y]");
                field(n, at, "size", isPair, "a pair of numbers [width, height]");
                field(n, at, "collapsed", isBool, "true or false");
                field(n, at, "pinned", isBool, "true or false");
                field(n, at, "color", isString, "a theme role name or a hex color #rrggbb");
                field(n, at, "title", isString, "a string");
                field(n, at, "increment", isStrings, "a list of input names");
            }
        }
        if (o.contains("frames") && list(o.value("frames"), path + ".frames")) {
            const QJsonArray frames = o.value("frames").toArray();
            for (qsizetype i = 0; i < frames.size(); ++i) {
                const QString at = QStringLiteral("%1.frames[%2]").arg(path).arg(i);
                if (!object(frames.at(i), at))
                    continue;
                const QJsonObject f = frames.at(i).toObject();
                field(f, at, "id", isString, "a string");
                field(f, at, "title", isString, "a string");
                field(f, at, "color", isString, "a theme role name or a hex color #rrggbb");
                field(f, at, "rect", [](const QJsonValue &v) { return isNumbers(v, 4); },
                      "four numbers [x, y, width, height]");
                field(f, at, "nodes", isStrings, "a list of node ids");
                field(f, at, "bypassed", isStrings, "a list of node ids");
            }
        }
        if (o.contains("links") && object(o.value("links"), path + ".links")) {
            const QJsonObject links = o.value("links").toObject();
            for (auto it = links.begin(); it != links.end(); ++it) {
                const QString at = path + ".links." + it.key();
                if (!object(it.value(), at))
                    continue;
                field(it.value().toObject(), at, "points",
                      [&](const QJsonValue &v) {
                          if (!v.isArray())
                              return false;
                          for (const QJsonValue point : v.toArray())
                              if (!isPair(point))
                                  return false;
                          return true;
                      },
                      "a list of [x, y] points");
                // "tag" and "tag_inside" (a group instance's face link: the inner inputs that were tagged) are not checked either: a
                // value that is not true or false is a plain wire to the canvas, and drawing is no reason to refuse a workflow.
            }
        }
        if (o.contains("comments") && list(o.value("comments"), path + ".comments")) {
            const QJsonArray comments = o.value("comments").toArray();
            for (qsizetype i = 0; i < comments.size(); ++i) {
                const QString at = QStringLiteral("%1.comments[%2]").arg(path).arg(i);
                if (!object(comments.at(i), at))
                    continue;
                const QJsonObject n = comments.at(i).toObject();
                field(n, at, "id", isString, "a string");
                field(n, at, "text", isString, "a string");
                field(n, at, "pos", isPair, "a pair of numbers [x, y]");
                field(n, at, "size", isPair, "a pair of numbers [width, height]");
            }
        }
        if (o.contains("panels") && list(o.value("panels"), path + ".panels")) {
            // Calls `check` on each object of the list `key` of `in`, and refuses what is not one.
            const auto each = [&](const QJsonObject &in, const QString &at, const QString &key, const auto &check) {
                if (!in.contains(key) || !list(in.value(key), at + "." + key))
                    return;
                const QJsonArray entries = in.value(key).toArray();
                for (qsizetype i = 0; i < entries.size(); ++i) {
                    const QString entry = QStringLiteral("%1.%2[%3]").arg(at, key).arg(i);
                    if (object(entries.at(i), entry))
                        check(entries.at(i).toObject(), entry);
                }
            };
            const char *color = "a theme role name or a hex color #rrggbb";
            each(o, path, "panels", [&](const QJsonObject &panel, const QString &at) {
                field(panel, at, "id", isString, "a string");
                field(panel, at, "title", isString, "a string");
                field(panel, at, "color", isString, color);
                field(panel, at, "pos", isPair, "a pair of numbers [x, y]");
                each(panel, at, "sections", [&](const QJsonObject &section, const QString &in) {
                    field(section, in, "title", isString, "a string");
                    field(section, in, "color", isString, color);
                    each(section, in, "items", [&](const QJsonObject &item, const QString &where) {
                        for (const char *key : {"frame", "node", "type", "input"})
                            field(item, where, key, isString, "a string");
                    });
                });
            });
        }
        if (!top)
            return;
        if (o.contains("view") && object(o.value("view"), path + ".view")) {
            const QJsonObject view = o.value("view").toObject();
            field(view, path + ".view", "center", isPair, "a pair of numbers [x, y]");
            field(view, path + ".view", "zoom",
                  [](const QJsonValue &v) { return v.isDouble() && v.toDouble() > 0; }, "a number above 0");
        }
        if (o.contains("groups") && object(o.value("groups"), path + ".groups")) {
            const QJsonObject groups = o.value("groups").toObject();
            for (auto it = groups.begin(); it != groups.end(); ++it)
                if (object(it.value(), path + ".groups." + it.key()))
                    layout(it.value().toObject(), path + ".groups." + it.key(), false);
        }
    }

    void requirements(const QJsonObject &o) {
        const auto isVersion = [](const QJsonValue &v) { return Version::parse(v.toString()).has_value(); };
        field(o, "requires", "fugue", isVersion, "the version of Fugue, such as \"0.1.0\"");
        if (o.contains("nodes") && object(o.value("nodes"), "requires.nodes")) {
            const QJsonObject nodes = o.value("nodes").toObject();
            for (auto it = nodes.begin(); it != nodes.end(); ++it)
                if (!isTypeId(it.key()) || !isVersion(it.value()))
                    m_c.fail(QStringLiteral("requires.nodes.%1 must map a node type id to a version such as "
                                            "\"1.0.0\".")
                                 .arg(it.key()));
        }
        if (o.contains("packs") && object(o.value("packs"), "requires.packs")) {
            const QJsonObject packs = o.value("packs").toObject();
            for (auto it = packs.begin(); it != packs.end(); ++it) {
                const QString at = "requires.packs." + it.key();
                if (!object(it.value(), at))
                    continue;
                field(it.value().toObject(), at, "version", isVersion, "a version such as \"1.0.0\"");
                field(it.value().toObject(), at, "source", [](const QJsonValue &v) { return v.isString(); },
                      "a string");
                field(it.value().toObject(), at, "name", [](const QJsonValue &v) { return v.isString(); },
                      "a string");
            }
        }
        if (o.contains("models") && list(o.value("models"), "requires.models")) {
            const QJsonArray models = o.value("models").toArray();
            for (qsizetype i = 0; i < models.size(); ++i) {
                const QString at = QStringLiteral("requires.models[%1]").arg(i);
                if (!object(models.at(i), at))
                    continue;
                const QJsonObject m = models.at(i).toObject();
                field(m, at, "hash", [](const QJsonValue &v) { return isSha256(v.toString()); },
                      "\"sha256:\" and 64 lowercase hex digits");
                for (const char *key : {"resource", "name", "source"})
                    field(m, at, key, [](const QJsonValue &v) { return v.isString(); }, "a string");
            }
        }
    }

private:
    Checker &m_c;
};

// --- writing ------------------------------------------------------------------

QJsonObject nodeJson(const Node &node) {
    QJsonObject o = node.extra;
    o.insert("type", node.type);
    o.insert("version", node.version.toString());
    QJsonObject inputs;
    for (auto it = node.inputs.begin(); it != node.inputs.end(); ++it)
        inputs.insert(it.key(), it.value().toJson());
    o.insert("inputs", inputs);
    if (node.mode != NodeMode::Normal)
        o.insert("mode", nodeModeName(node.mode));
    if (!node.provider.isEmpty())
        o.insert("provider", node.provider);
    if (!node.frozen.isEmpty())
        o.insert("frozen", node.frozen);
    return o;
}

QJsonObject nodesJson(const Nodes &nodes) {
    QJsonObject o;
    for (auto it = nodes.begin(); it != nodes.end(); ++it)
        o.insert(it.key(), nodeJson(it.value()));
    return o;
}

QJsonObject graphJson(const Graph &graph) {
    QJsonObject o = graph.extra;
    o.insert("nodes", nodesJson(graph.nodes));
    if (!graph.provider.isEmpty())
        o.insert("provider", graph.provider);
    if (!graph.runOn.isEmpty())
        o.insert("run_on", graph.runOn);
    return o;
}

QJsonObject groupJson(const GroupDefinition &group) {
    QJsonObject o = group.extra;
    o.insert("version", group.version.toString());
    o.insert("name", group.name);
    if (!group.description.isEmpty())
        o.insert("description", group.description);
    if (!group.category.isEmpty())
        o.insert("category", group.category);
    QJsonArray inputs;
    for (const GroupInput &input : group.inputs) {
        QJsonObject i = input.extra;
        i.insert("name", input.name);
        QJsonArray targets;
        for (const PortRef &target : input.targets)
            targets << target.toString();
        i.insert("targets", targets);
        if (!input.label.isEmpty())
            i.insert("label", input.label);
        if (!input.section.isEmpty())
            i.insert("section", input.section);
        if (input.defaultValue)
            i.insert("default", input.defaultValue->toJson());
        if (input.min)
            i.insert("min", *input.min);
        if (input.max)
            i.insert("max", *input.max);
        if (input.choices)
            i.insert("choices", QJsonArray::fromStringList(*input.choices));
        inputs << i;
    }
    o.insert("inputs", inputs);
    QJsonArray outputs;
    for (const GroupOutput &output : group.outputs) {
        QJsonObject out = output.extra;
        out.insert("name", output.name);
        out.insert("from", output.from.toString());
        if (!output.label.isEmpty())
            out.insert("label", output.label);
        outputs << out;
    }
    o.insert("outputs", outputs);
    o.insert("nodes", nodesJson(group.nodes));
    return o;
}

QJsonObject groupsJson(const QMap<QString, GroupDefinition> &groups) {
    QJsonObject o;
    for (auto it = groups.begin(); it != groups.end(); ++it)
        o.insert(it.key(), groupJson(it.value()));
    return o;
}

// --- Unicode ------------------------------------------------------------------

bool validUnicode(const QString &text) {
    return canonicalJson(QJsonValue(text)).has_value();
}

// Every place in `v` that holds a lone surrogate, as a dotted path.
void findLoneSurrogates(const QJsonValue &v, const QString &path, Errors &errors) {
    const auto report = [&](const QString &where) {
        errors << makeError(invalidDocument,
                            QStringLiteral("The text at %1 is not valid Unicode (a lone UTF-16 surrogate).").arg(where));
    };
    if (v.isString() && !validUnicode(v.toString())) {
        report(path);
    } else if (v.isArray()) {
        const QJsonArray array = v.toArray();
        for (qsizetype i = 0; i < array.size(); ++i)
            findLoneSurrogates(array.at(i), QStringLiteral("%1[%2]").arg(path).arg(i), errors);
    } else if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (!validUnicode(it.key())) {
                report(QStringLiteral("a key in ") + (path.isEmpty() ? QStringLiteral("the top level") : path));
                continue;
            }
            findLoneSurrogates(it.value(), path.isEmpty() ? it.key() : path + u'.' + it.key(), errors);
        }
    }
}

// --- requirements -------------------------------------------------------------

// Every handle with a hash anywhere inside `v` (derived handles nest them).
void collectModels(const QJsonValue &v, QMap<QString, QJsonObject> &models) {
    if (v.isArray()) {
        for (const QJsonValue item : v.toArray())
            collectModels(item, models);
        return;
    }
    if (!v.isObject())
        return;
    const QJsonObject o = v.toObject();
    const QString hash = o.value("hash").toString();
    if (o.value("resource").isString() && isSha256(hash) && !models.contains(hash)) {
        QJsonObject entry{{"resource", o.value("resource")}, {"hash", hash}};
        if (o.value("name").isString())
            entry.insert("name", o.value("name"));
        models.insert(hash, entry);
    }
    for (auto it = o.begin(); it != o.end(); ++it)
        collectModels(it.value(), models);
}

void collectResources(const InputValue &value, QMap<QString, QJsonObject> &models) {
    if (value.kind() == InputValue::Kind::Resource)
        collectModels(value.handle(), models);
    else if (value.kind() == InputValue::Kind::List)
        for (const InputValue &item : value.items())
            collectResources(item, models);
}

} // namespace

// --- PortRef and InputValue ---------------------------------------------------

std::optional<PortRef> PortRef::parse(const QString &text) {
    const QStringList parts = text.split(u'.');
    if (parts.size() != 2 || parts[0].isEmpty() || parts[1].isEmpty())
        return std::nullopt;
    return PortRef{parts[0], parts[1]};
}

QString PortRef::toString() const {
    return node + u'.' + port;
}

InputValue InputValue::literal(const QJsonValue &value) {
    return InputValue(Kind::Literal, value);
}

InputValue InputValue::link(const PortRef &from) {
    return InputValue(Kind::Link, QJsonObject{{"from", from.toString()}});
}

InputValue InputValue::autoRandom() {
    return InputValue(Kind::Auto, QJsonObject{{"auto", "random"}});
}

InputValue InputValue::resource(const QJsonObject &handle) {
    return InputValue(Kind::Resource, handle);
}

InputValue InputValue::list(const QList<InputValue> &items) {
    QJsonArray array;
    for (const InputValue &item : items)
        array << item.toJson();
    return InputValue(Kind::List, array);
}

InputValue InputValue::fromJson(const QJsonValue &json) {
    if (json.isArray())
        return InputValue(Kind::List, json);
    if (json.isObject()) {
        const QJsonObject o = json.toObject();
        if (o.contains("from"))
            return InputValue(Kind::Link, json);
        if (o.contains("auto"))
            return InputValue(Kind::Auto, json);
        return InputValue(Kind::Resource, json);
    }
    return InputValue(Kind::Literal, json);
}

QJsonValue InputValue::literal() const {
    return m_kind == Kind::Literal ? m_json : QJsonValue(QJsonValue::Undefined);
}

PortRef InputValue::from() const {
    if (m_kind != Kind::Link)
        return {};
    return PortRef::parse(m_json.toObject().value("from").toString()).value_or(PortRef{});
}

QString InputValue::autoMode() const {
    return m_kind == Kind::Auto ? m_json.toObject().value("auto").toString() : QString();
}

QJsonObject InputValue::handle() const {
    return m_kind == Kind::Resource ? m_json.toObject() : QJsonObject();
}

QList<InputValue> InputValue::items() const {
    QList<InputValue> list;
    if (m_kind == Kind::List)
        for (const QJsonValue item : m_json.toArray())
            list << fromJson(item);
    return list;
}

QString newNodeId(const Nodes &taken) {
    static const char letters[] = "abcdefghijklmnopqrstuvwxyz";
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    QRandomGenerator *random = QRandomGenerator::global();
    while (true) {
        QString id(1, QLatin1Char(letters[random->bounded(26)]));
        for (int i = 1; i < 6; ++i)
            id += QLatin1Char(alphabet[random->bounded(36)]);
        if (!taken.contains(id))
            return id;
    }
}

QString nodeModeName(NodeMode mode) {
    switch (mode) {
    case NodeMode::Bypass:
        return QStringLiteral("bypass");
    case NodeMode::Mute:
        return QStringLiteral("mute");
    case NodeMode::Normal:
        break;
    }
    return QStringLiteral("normal");
}

std::optional<NodeMode> parseNodeMode(const QString &text) {
    for (const NodeMode mode : {NodeMode::Normal, NodeMode::Bypass, NodeMode::Mute})
        if (text == nodeModeName(mode))
            return mode;
    return std::nullopt;
}

// --- Document -----------------------------------------------------------------

const GroupDefinition *Document::group(const QString &id) const {
    const auto found = groups.constFind(id);
    return found == groups.constEnd() ? nullptr : &found.value();
}

bool Document::hasAutomaticPin(const QString &id) const {
    const auto found = graph.nodes.constFind(id);
    if (found == graph.nodes.constEnd() || found->provider.isEmpty())
        return false;
    const QJsonObject mark = layout.value(QStringLiteral("nodes")).toObject().value(id).toObject().value(QStringLiteral("host_pin")).toObject();
    return !mark.isEmpty() && mark.value(QStringLiteral("host")).toString() == found->provider;
}

// The collectors behind load() and fromJson(): they gather every problem as they go.
namespace {

std::optional<Document> documentFromJson(const QJsonObject &json, Errors &errors);

std::optional<Document> documentFromBytes(const QByteArray &bytes, Errors &errors) {
    const Result<QJsonDocument> parsed = parseJson(bytes, QStringLiteral("The file"));
    if (!parsed) {
        errors << parsed.error();
        return std::nullopt;
    }
    const QJsonDocument &json = parsed.value();
    Checker c(errors);
    if (!json.isObject()) {
        c.fail(QStringLiteral("A workflow must be a JSON object."));
        return std::nullopt;
    }
    const qsizetype before = errors.size();
    std::optional<Document> document = documentFromJson(json.object(), errors);
    for (qsizetype i = before; i < errors.size(); ++i)
        if (errors.at(i).code == QLatin1String("unsupported_format_version"))
            return std::nullopt;
    Errors unicode;
    findLoneSurrogates(json.object(), {}, unicode);
    if (unicode.isEmpty())
        return document;
    errors << unicode;
    return std::nullopt;
}

std::optional<Document> documentFromJson(const QJsonObject &json, Errors &errors) {
    Checker c(errors);
    Document document;

    const QJsonValue format = json.value("fugue");
    if (isWhole(format) && format.toDouble() > 1) {
        errors << makeError(QStringLiteral("unsupported_format_version"),
                            QStringLiteral("This workflow uses format %1; this Fugue reads format 1.").arg(shown(format)),
                            QStringLiteral("Open it with a newer Fugue."));
        return std::nullopt;
    }
    if (format != QJsonValue(1))
        c.fail(QStringLiteral("\"fugue\" must be the format version 1, not %1.").arg(shown(format)));

    const QJsonValue graph = json.value("graph");
    if (!graph.isObject()) {
        c.fail(QStringLiteral("\"graph\" must be an object with \"nodes\"."));
    } else {
        const QJsonObject g = graph.toObject();
        document.graph.nodes = readNodes(c, {}, g.value("nodes"), QStringLiteral("graph.nodes"));
        const QJsonValue provider = g.value("provider");
        if (!provider.isUndefined() && (!provider.isString() || provider.toString().isEmpty()))
            c.fail(QStringLiteral("\"graph.provider\" must be the name of a provider instance, not %1.")
                       .arg(shown(provider)));
        document.graph.provider = provider.toString();
        const QJsonValue runOn = g.value("run_on");
        if (!runOn.isUndefined() && (!runOn.isString() || runOn.toString().isEmpty()))
            c.fail(QStringLiteral("\"graph.run_on\" must be \"auto\", \"local\" or the name of a provider instance, not %1.")
                       .arg(shown(runOn)));
        document.graph.runOn = runOn.toString() == QLatin1String("auto") ? QString() : runOn.toString();
        for (auto it = g.begin(); it != g.end(); ++it)
            if (it.key() != "nodes" && it.key() != "provider" && it.key() != "run_on")
                document.graph.extra.insert(it.key(), it.value());
    }

    ShapeCheck shape(c);
    const auto section = [&](const char *key, const char *what) -> std::optional<QJsonObject> {
        const QJsonValue v = json.value(QLatin1String(key));
        if (v.isUndefined())
            return std::nullopt;
        if (!v.isObject()) {
            c.fail(QStringLiteral("\"%1\" must be %2.").arg(QLatin1String(key), QLatin1String(what)));
            return std::nullopt;
        }
        return v.toObject();
    };
    if (const auto groups = section("groups", "an object keyed by group id")) {
        document.present.groups = true;
        for (auto it = groups->begin(); it != groups->end(); ++it) {
            if (!isTypeId(it.key())) {
                c.fail(QStringLiteral("Group id \"%1\" must be \"<namespace>/<name>\", such as "
                                      "\"local/two-pass\".")
                           .arg(it.key()));
                continue;
            }
            if (const std::optional<GroupDefinition> group = readGroup(c, it.key(), it.value()))
                document.groups.insert(it.key(), *group);
        }
    }
    if (const auto layout = section("layout", "an object")) {
        document.present.layout = true;
        document.layout = *layout;
        shape.layout(*layout, QStringLiteral("layout"), true);
    }
    if (const auto requirements = section("requires", "an object")) {
        document.present.requirements = true;
        document.requirements = *requirements;
        shape.requirements(*requirements);
    }
    if (const auto run = section("run", "an object")) {
        document.present.run = true;
        document.run = *run;
    }
    for (auto it = json.begin(); it != json.end(); ++it)
        if (!QStringList{"fugue", "graph", "groups", "layout", "requires", "run"}.contains(it.key()))
            document.extra.insert(it.key(), it.value());

    if (c.failed())
        return std::nullopt;
    return document;
}

} // namespace

Result<Document> Document::load(const QByteArray &bytes) {
    Errors problems;
    std::optional<Document> document = documentFromBytes(bytes, problems);
    return collected(std::move(document), std::move(problems));
}

Result<Document> Document::fromJson(const QJsonObject &json) {
    Errors problems;
    std::optional<Document> document = documentFromJson(json, problems);
    return collected(std::move(document), std::move(problems));
}

Result<Document> Document::loadFile(const QString &path) {
    const QFileInfo info(path);
    if (!info.exists() || info.isDir())
        return makeError(QStringLiteral("file_not_found"),
                         info.isDir() ? QStringLiteral("%1 is a folder, not a workflow file.").arg(path)
                                      : QStringLiteral("There is no file %1.").arg(path));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return makeError(QStringLiteral("permission_denied"),
                         QStringLiteral("%1 cannot be read: %2.").arg(path, file.errorString()));
    // A .fugueapp or .fuguepack is a zip, not JSON: say so (and never read a package of gigabytes into memory to fail on it).
    if (file.peek(4) == QByteArray("PK\x03\x04", 4))
        return makeError(QStringLiteral("invalid_document"),
                         QStringLiteral("%1 is a package (a zip), not a workflow file.").arg(path),
                         QStringLiteral("Open it with `fugue --app <file>` (an app) or `fugue <file>`; the CLI commands take a workflow file or a template id."));
    return load(file.readAll());
}

QJsonObject Document::toJson() const {
    QJsonObject o = extra;
    o.insert("fugue", format);
    o.insert("graph", graphJson(graph));
    if (present.groups || !groups.isEmpty())
        o.insert("groups", groupsJson(groups));
    if (present.layout || !layout.isEmpty())
        o.insert("layout", layout);
    if (present.requirements || !requirements.isEmpty())
        o.insert("requires", requirements);
    if (present.run || !run.isEmpty())
        o.insert("run", run);
    return o;
}

QByteArray Document::save() const {
    return writeJson(toJson());
}

Errors Document::saveFile(const QString &path) const {
    return writeJsonFile(path, toJson());
}

QString Document::sourceHash() const {
    return canonicalHash(QJsonObject{{"graph", graphJson(graph)}, {"groups", groupsJson(groups)}});
}

QJsonArray Document::models() const {
    QMap<QString, QJsonObject> found;
    const auto addNodes = [&](const Nodes &nodes) {
        for (const Node &node : nodes)
            for (const InputValue &value : node.inputs)
                collectResources(value, found);
    };
    addNodes(graph.nodes);
    for (const GroupDefinition &group : groups) {
        addNodes(group.nodes);
        for (const GroupInput &input : group.inputs)
            if (input.defaultValue)
                collectResources(*input.defaultValue, found);
    }
    // What `requires` already says of a hash: where it can be had and its size (#89).
    QMap<QString, QJsonObject> recorded;
    for (const QJsonValue entry : requirements.value("models").toArray()) {
        QJsonObject known;
        if (entry.toObject().value("source").isString())
            known.insert("source", entry.toObject().value("source"));
        if (const QJsonValue size = entry.toObject().value("size"); size.isDouble() && size.toDouble() >= 0)
            known.insert("size", size);
        if (!known.isEmpty())
            recorded.insert(entry.toObject().value("hash").toString(), known);
    }
    QJsonArray list;
    for (auto it = found.begin(); it != found.end(); ++it) {
        QJsonObject entry = it.value();
        const QJsonObject known = recorded.value(it.key());
        for (auto field = known.begin(); field != known.end(); ++field)
            entry.insert(field.key(), field.value());
        list << entry;
    }
    return list;
}

QJsonArray Document::standInOriginals(const QJsonArray &current) const {
    QJsonArray kept;
    for (const QJsonValue value : requirements.value("models").toArray()) {
        const QJsonObject entry = value.toObject();
        const QString hash = entry.value("hash").toString();
        if (hash.isEmpty() || entry.value("source").toString().isEmpty())
            continue;
        bool inUse = false;
        for (const QJsonValue use : current)
            if (use.toObject().value("hash").toString() == hash)
                inUse = true;
        if (inUse)
            continue;
        for (const QJsonValue use : current)
            if (originalOf(use.toObject(), QJsonArray{entry})) {
                kept << entry;
                break;
            }
    }
    return kept;
}

QJsonArray Document::recordedModels() const {
    QJsonArray list = models();
    for (const QJsonValue entry : standInOriginals(list))
        list << entry;
    return list;
}

QJsonArray Document::providerModels() const {
    QJsonArray list;
    QSet<QString> seen;
    const auto add = [&](const InputValue &value, const auto &self) -> void {
        if (value.kind() == InputValue::Kind::Resource) {
            const QJsonObject handle = value.handle();
            const QString resource = handle.value("resource").toString();
            const QString name = handle.value("name").toString();
            const QString key = resource + QLatin1Char('\n') + name;
            if (!resource.isEmpty() && !name.isEmpty() && handle.value("hash").toString().isEmpty() && !seen.contains(key)) {
                seen.insert(key);
                list << QJsonObject{{"resource", resource}, {"name", name}};
            }
        } else if (value.kind() == InputValue::Kind::List) {
            for (const InputValue &item : value.items())
                self(item, self);
        }
    };
    const auto addNodes = [&](const Nodes &nodes) {
        for (const Node &node : nodes)
            for (const InputValue &value : node.inputs)
                add(value, add);
    };
    addNodes(graph.nodes);
    for (const GroupDefinition &group : groups) {
        addNodes(group.nodes);
        for (const GroupInput &input : group.inputs)
            if (input.defaultValue)
                add(*input.defaultValue, add);
    }
    return list;
}

QJsonArray Document::unhashedFiles() const {
    QJsonArray list;
    QSet<QString> seen;
    const auto add = [&](const InputValue &value, const auto &self) -> void {
        if (value.kind() == InputValue::Kind::Resource) {
            const QJsonObject handle = value.handle();
            const QString resource = handle.value("resource").toString();
            const QString name = handle.value("name").toString();
            const QString key = resource + QLatin1Char('\n') + name;
            const QJsonValue size = handle.value("size");
            const QString sized = key + QLatin1Char('\n') + (size.isDouble() ? QString::number(size.toDouble(), 'f', 0) : QString());
            if (handle.value("hash").toString().isEmpty() && isHostFile(handle) && !seen.contains(sized)) {
                seen.insert(sized);
                QJsonObject file{{"resource", resource}, {"name", name}};
                if (size.isDouble() && size.toDouble() > 0)
                    file.insert("size", size);
                list << file;
            }
        } else if (value.kind() == InputValue::Kind::List) {
            for (const InputValue &item : value.items())
                self(item, self);
        }
    };
    const auto addNodes = [&](const Nodes &nodes) {
        for (const Node &node : nodes)
            for (const InputValue &value : node.inputs)
                add(value, add);
    };
    addNodes(graph.nodes);
    for (const GroupDefinition &group : groups) {
        addNodes(group.nodes);
        for (const GroupInput &input : group.inputs)
            if (input.defaultValue)
                add(*input.defaultValue, add);
    }
    return list;
}

void Document::refreshRequirements(const QString &appVersion, const Registry *registry) {
    QMap<QString, Version> types;
    const auto addNodes = [&](const Nodes &nodes) {
        for (const Node &node : nodes)
            if (!groups.contains(node.type) && (!types.contains(node.type) || types[node.type] < node.version))
                types[node.type] = node.version;
    };
    addNodes(graph.nodes);
    for (const GroupDefinition &group : groups)
        addNodes(group.nodes);

    QJsonObject nodes;
    QSet<QString> packsUsed;
    QMap<QString, QString> packVersionUsed; // the pack version that holds the newest major used
    for (auto it = types.begin(); it != types.end(); ++it) {
        nodes.insert(it.key(), it.value().toString());
        const QString pack = typeNamespace(it.key());
        if (pack != "fugue" && pack != "local") {
            packsUsed.insert(pack);
            const NodeType *type = registry ? registry->nodeTypeFor(it.key(), it.value().major) : nullptr;
            if (type && !type->packVersion.isEmpty())
                packVersionUsed[pack] = type->packVersion;
        }
    }
    QJsonArray modelList = models();
    // A recorded model a current handle stands in for (a file swapped in for it) stays: it says where the workflow's own file comes from.
    QList<QJsonObject> all;
    for (const QJsonValue entry : modelList)
        all.append(entry.toObject());
    for (const QJsonValue entry : standInOriginals(modelList))
        all.append(entry.toObject());
    std::stable_sort(all.begin(), all.end(), [](const QJsonObject &a, const QJsonObject &b) { return a.value("hash").toString() < b.value("hash").toString(); });
    modelList = {};
    for (const QJsonObject &entry : all)
        modelList << entry;

    QJsonObject packs;
    const QJsonObject oldPacks = requirements.value("packs").toObject();
    for (auto it = oldPacks.begin(); it != oldPacks.end(); ++it)
        if (packsUsed.contains(it.key()))
            packs.insert(it.key(), it.value());
    // What is installed here: its version, and where to get it when that is known.
    for (const QString &pack : std::as_const(packsUsed)) {
        if (!registry || registry->packVersion(pack).isEmpty())
            continue;
        const QString version = packVersionUsed.value(pack, registry->packVersion(pack));
        QJsonObject entry = packs.value(pack).toObject();
        entry.insert("version", version);
        if (const QString source = registry->packSource(pack, version); !source.isEmpty()) {
            entry.insert("source", source);
            entry.insert("ref", registry->packRef(pack, version)); // the exact one, so an install gets this version
        }
        packs.insert(pack, entry);
    }

    requirements.insert("fugue", appVersion);
    requirements.insert("nodes", nodes);
    if (modelList.isEmpty())
        requirements.remove("models");
    else
        requirements.insert("models", modelList);
    if (packs.isEmpty())
        requirements.remove("packs");
    else
        requirements.insert("packs", packs);
    present.requirements = true;
}

} // namespace fugue
