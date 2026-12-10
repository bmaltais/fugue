#include "engine/run_times.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QLockFile>
#include <QMutexLocker>
#include <QSet>
#include <QSize>

#include <algorithm>
#include <cmath>

#include "engine/atomic_file.h"
#include "engine/compiler.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/scheduler.h"

namespace fugue {

QString RunTimes::defaultPath() { return stateDir() + QStringLiteral("/run_times.json"); }

RunTimes::RunTimes(QString path, int keys) : m_path(std::move(path)), m_keys(std::max(1, keys)) {}

const QJsonObject &RunTimes::read() const {
    const QFileInfo info(m_path);
    const QDateTime time = info.exists() ? info.lastModified() : QDateTime();
    const qint64 size = info.exists() ? info.size() : -1;
    if (time != m_readTime || size != m_readSize) {
        const Result<QJsonObject> json = readJsonObject(m_path);
        m_read = json ? json.value() : QJsonObject();
        m_readTime = time;
        m_readSize = size;
    }
    return m_read;
}

void RunTimes::recordAll(const QList<QPair<QString, double>> &samples) {
    QList<QPair<QString, double>> good;
    for (const auto &sample : samples)
        if (!sample.first.isEmpty() && sample.second >= 0 && std::isfinite(sample.second))
            good.append(sample);
    if (good.isEmpty())
        return;
    const QMutexLocker lock(&m_mutex);
    makeFolder(QFileInfo(m_path).absolutePath());
    // Another process may write at the same time: its times and ours are merged under the file's lock (a stale lock of a dead one is broken).
    QLockFile file(m_path + QStringLiteral(".lock"));
    file.setStaleLockTime(10000);
    if (!file.tryLock(3000))
        return; // the times of one run are not worth waiting longer for
    m_readSize = -2; // inside the lock, what is on disk now: another process may have written since we looked
    QJsonObject root = read();
    QJsonObject keys = root.value(QStringLiteral("keys")).toObject();
    qint64 order = root.value(QStringLiteral("next")).toInteger();
    for (const auto &sample : good) {
        QJsonArray times = keys.value(sample.first).toObject().value(QStringLiteral("seconds")).toArray();
        times.append(sample.second);
        while (times.size() > kKept)
            times.removeFirst();
        // A counter orders the keys by their last record, so the oldest go first when there are too many.
        keys.insert(sample.first, QJsonObject{{"seconds", times}, {"order", ++order}});
    }
    while (keys.size() > m_keys) {
        auto oldest = std::min_element(keys.begin(), keys.end(), [](const QJsonValueRef &a, const QJsonValueRef &b) {
            return a.toObject().value(QStringLiteral("order")).toInteger() < b.toObject().value(QStringLiteral("order")).toInteger();
        });
        keys.erase(oldest);
    }
    root.insert(QStringLiteral("format"), 1);
    root.insert(QStringLiteral("next"), order);
    root.insert(QStringLiteral("keys"), keys);
    if (hasErrors(writeJsonFile(m_path, root)))
        return; // the file is as it was: what is held stays what was read
    // What was written is what is held: no read of it again at the next lookup.
    const QFileInfo info(m_path);
    m_read = root;
    m_readTime = info.exists() ? info.lastModified() : QDateTime();
    m_readSize = info.exists() ? info.size() : -1;
}

QList<double> RunTimes::kept(const QString &key) const {
    const QMutexLocker lock(&m_mutex);
    const QJsonArray found = read().value(QStringLiteral("keys")).toObject().value(key).toObject().value(QStringLiteral("seconds")).toArray();
    QList<double> times;
    for (const QJsonValue &value : found)
        if (value.isDouble() && value.toDouble() >= 0)
            times << value.toDouble();
    return times;
}

std::optional<double> RunTimes::expected(const QString &key) const {
    QList<double> times = kept(key);
    if (times.isEmpty())
        return std::nullopt;
    std::sort(times.begin(), times.end());
    const int middle = int(times.size() / 2);
    return times.size() % 2 ? times.at(middle) : (times.at(middle - 1) + times.at(middle)) / 2;
}

namespace {

void handlesIn(const InputValue &value, QStringList &out) {
    if (value.kind() == InputValue::Kind::Resource) {
        const QJsonObject handle = value.handle();
        const QString resource = handle.value(QStringLiteral("resource")).toString();
        if (!resource.isEmpty() && resource != QLatin1String("fugue/tokenizer"))
            out << resource + QLatin1Char(':') + handle.value(QStringLiteral("name")).toString();
    } else if (value.kind() == InputValue::Kind::List) {
        for (const InputValue &item : value.items())
            handlesIn(item, out);
    }
}

// A number written on a node ("steps", "frames"); "?" when it comes by a link (not known before the run); empty when absent.
QString writtenNumber(const CompiledNode &node, const QString &input) {
    const auto found = node.inputs.constFind(input);
    if (found == node.inputs.cend())
        return {};
    if (found->kind() == InputValue::Kind::Literal && found->literal().isDouble())
        return QString::number(found->literal().toDouble());
    return QStringLiteral("?");
}

// The size of the latent or picture a node works at: the width and height written on it, else on the nearest node up its
// `latent` or `image` links.
QString sizeOf(const CompiledGraph &graph, const QString &path, int depth) {
    const auto node = graph.nodes.constFind(path);
    if (node == graph.nodes.cend() || depth > 16)
        return {};
    const InputValue width = node->inputs.value(QStringLiteral("width")), height = node->inputs.value(QStringLiteral("height"));
    if (width.kind() == InputValue::Kind::Literal && height.kind() == InputValue::Kind::Literal && width.literal().toInt() > 0 &&
        height.literal().toInt() > 0)
        return QStringLiteral("%1x%2").arg(width.literal().toInt()).arg(height.literal().toInt());
    for (const QString &input : {QStringLiteral("latent"), QStringLiteral("image")}) {
        const InputValue link = node->inputs.value(input);
        if (link.kind() == InputValue::Kind::Link)
            if (const QString size = sizeOf(graph, link.from().node, depth + 1); !size.isEmpty())
                return size;
    }
    return {};
}

QString framesOf(const CompiledGraph &graph, const QString &path, int depth) {
    const auto node = graph.nodes.constFind(path);
    if (node == graph.nodes.cend() || depth > 16)
        return {};
    const InputValue frames = node->inputs.value(QStringLiteral("frames"));
    if (frames.kind() == InputValue::Kind::Literal && frames.literal().isDouble())
        return QString::number(frames.literal().toInt());
    const InputValue latent = node->inputs.value(QStringLiteral("latent"));
    return latent.kind() == InputValue::Kind::Link ? framesOf(graph, latent.from().node, depth + 1) : QString();
}

} // namespace

QString runTimeKey(const CompiledGraph &graph, const QString &path, const Registry &registry, const QString &place) {
    const auto found = graph.nodes.constFind(path);
    if (found == graph.nodes.cend())
        return {};
    const CompiledNode &node = *found;
    // The model files: the handles on the node and on every node up the links that carry a model, a latent or conditioning
    // (which name the model they were made with), or anything (a Switch).
    QStringList files;
    for (auto it = node.inputs.cbegin(); it != node.inputs.cend(); ++it)
        handlesIn(it.value(), files);
    QSet<QString> seen{path};
    QStringList above;
    const auto follow = [&](const CompiledNode &from) {
        const NodeType *fromType = registry.nodeType(from.type);
        for (const CompiledLink &link : from.links()) {
            const InputSpec *spec = fromType ? fromType->input(link.input) : nullptr;
            const QString id = spec ? spec->type.type.id : QString();
            if (spec && (spec->type.type.isAny() || id == QLatin1String("fugue/model") || id == QLatin1String("fugue/latent") ||
                         id == QLatin1String("fugue/conditioning")))
                above << link.from.node;
        }
    };
    follow(node);
    while (!above.isEmpty()) {
        const QString up = above.takeFirst();
        const auto upper = graph.nodes.constFind(up);
        if (seen.contains(up) || upper == graph.nodes.cend())
            continue;
        seen.insert(up);
        for (auto it = upper->inputs.cbegin(); it != upper->inputs.cend(); ++it)
            handlesIn(it.value(), files);
        follow(*upper);
    }
    files.removeDuplicates();
    files.sort();
    return QStringList{node.type, place, files.join(QLatin1Char(',')), sizeOf(graph, path, 0), framesOf(graph, path, 0),
                       writtenNumber(node, QStringLiteral("steps")), writtenNumber(node, QStringLiteral("denoise")),
                       writtenNumber(node, QStringLiteral("duration")), writtenNumber(node, QStringLiteral("fps"))}
        .join(QLatin1Char('|'));
}

namespace {

// `|` parts a key's fields: one in a name is escaped (and so is the escape), so `p|q`, `m` and `p`, `q|m` are two keys.
QString escaped(QString name) { return name.replace(QLatin1Char('\\'), QLatin1String("\\\\")).replace(QLatin1Char('|'), QLatin1String("\\|")); }

// A name comes from a server, as long as it likes.
QString textKey(const QStringList &fields) {
    const QString key = fields.join(QLatin1Char('|'));
    return key.toUtf8().size() > 1024 ? QString() : key;
}

} // namespace

QString textRateKey(const QString &place, const QString &model) { return textKey({QStringLiteral("text.rate"), escaped(place), escaped(model)}); }
QString textThinkingKey(const QString &place, const QString &model, bool thinking) {
    return textKey({QStringLiteral("text.thinking"), escaped(place), escaped(model), thinking ? QStringLiteral("on") : QStringLiteral("off")});
}
QString textTokensKey(const QString &type) { return textKey({QStringLiteral("text.tokens"), type}); }

namespace {

// What one item of a node is expected to take: the median of its own times, else, for a text node, what its type writes at its model's speed.
std::optional<double> expectedOf(const CompiledGraph &graph, const QString &path, const Registry &registry, const NodeRoute &route, const RunTimes &times) {
    if (const std::optional<double> took = times.expected(runTimeKey(graph, path, registry, route.instance)))
        return took;
    const auto node = graph.nodes.constFind(path);
    const NodeType *type = node == graph.nodes.cend() ? nullptr : registry.nodeType(node->type);
    if (!type || route.model.isEmpty() || !type->capabilities.toArray().contains(QStringLiteral("text.generate")))
        return std::nullopt;
    const std::optional<double> rate = times.expected(textRateKey(route.instance, route.model));
    std::optional<double> tokens = times.expected(textTokensKey(node->type));
    if (!rate || *rate <= 0 || !tokens)
        return std::nullopt;
    const InputValue longest = node->inputs.value(QStringLiteral("max_tokens"));
    if (longest.kind() == InputValue::Kind::Literal && longest.literal().toDouble() > 0)
        tokens = std::min(*tokens, longest.literal().toDouble());
    return *tokens / *rate;
}

} // namespace

QJsonObject RunTimeEstimate::toJson() const {
    QJsonObject each;
    for (auto it = perNode.cbegin(); it != perNode.cend(); ++it)
        each.insert(it.key(), it.value());
    return QJsonObject{{"seconds", seconds}, {"nodes", nodes}, {"known", known}, {"at_least", atLeast()}, {"unknown", QJsonArray::fromStringList(unknown)},
                       {"uncounted", QJsonArray::fromStringList(uncounted)}, {"node_seconds", each}};
}

QString RunTimeEstimate::line() const {
    if (nodes == 0)
        return QStringLiteral("nothing to run: every node is cached");
    if (atLeast())
        return QStringLiteral("at least %1").arg(seconds < 1 ? QStringLiteral("1 s") : roughDuration(seconds));
    return seconds < 1 ? QStringLiteral("under 1 s") : QStringLiteral("about ") + roughDuration(seconds);
}

namespace {

// How many items the output an Each item link reads gives: what its `follows` inputs are linked to, each a single value (a mapped node's
// result has as many items as the node has) or nothing when that is a list whose length only a run knows. `total` holds the nodes before it.
std::optional<int> itemsGivenTo(const CompiledGraph &graph, const PortRef &from, const Registry &registry,
                                const QMap<QString, std::optional<int>> &total) {
    const auto node = graph.nodes.constFind(from.node);
    const NodeType *type = node == graph.nodes.cend() ? nullptr : registry.nodeType(node->type);
    const OutputSpec *output = type ? type->output(from.port) : nullptr;
    if (!output)
        return std::nullopt;
    int items = 0;
    int linked = 0;
    for (const CompiledLink &link : node->links()) {
        if (!output->follows.contains(link.input))
            continue;
        const auto above = graph.nodes.constFind(link.from.node);
        const NodeType *aboveType = above == graph.nodes.cend() ? nullptr : registry.nodeType(above->type);
        const OutputSpec *source = aboveType ? aboveType->output(link.from.port) : nullptr;
        const std::optional<int> count = total.value(link.from.node, 1);
        if (!source || source->type.list || !count)
            return std::nullopt;
        items += link.item >= 0 ? 1 : *count;
        ++linked;
    }
    // Something written on the input that is not a link (a literal list) is not counted here.
    return linked > 0 ? std::optional<int>(items) : std::nullopt;
}

// How many items a node has in all (a list it maps over, times its Count), from the graph, when the check did not plan its items:
// nothing when that is not known before the run. `total` holds the nodes before it. A Count is the written one (a randomized seed does
// not change it); a node fed a mapped node's result (an output that is not a list, from a node of several items) maps over those items,
// and one fed a list whose length only a run knows, or a Count that comes by a link, is not counted.
std::optional<int> itemsIn(const CompiledGraph &graph, const QString &path, const Registry &registry, const QMap<QString, std::optional<int>> &total) {
    const auto found = graph.nodes.constFind(path);
    const NodeType *type = found == graph.nodes.cend() ? nullptr : registry.nodeType(found->type);
    if (!type)
        return 1;
    int count = 1;
    QString counted;
    for (const InputSpec &spec : type->inputs) {
        if (spec.countOf.isEmpty())
            continue;
        counted = spec.name;
        const auto written = found->inputs.constFind(spec.name);
        if (written == found->inputs.cend())
            count = std::max(1, spec.defaultValue.toInt(1));
        else if (written->kind() == InputValue::Kind::Literal && written->literal().isDouble())
            count = std::max(1, written->literal().toInt());
        else
            return std::nullopt;
    }
    int lists = 1;
    for (const CompiledLink &link : found->links()) {
        const InputSpec *spec = type->input(link.input);
        const auto from = graph.nodes.constFind(link.from.node);
        const NodeType *fromType = from == graph.nodes.cend() ? nullptr : registry.nodeType(from->type);
        const OutputSpec *output = fromType ? fromType->output(link.from.port) : nullptr;
        if (spec && mapsWholeList(output, *spec)) { // Each item: one run per item of what it was given, when that is known
            const std::optional<int> given = itemsGivenTo(graph, link.from, registry, total);
            if (!given)
                return std::nullopt;
            lists = std::max(lists, *given);
            continue;
        }
        if (!spec || spec->type.list || spec->type.takesList || spec->lazy || spec->name == counted || link.item >= 0)
            continue;
        const std::optional<int> above = total.value(link.from.node, 1);
        if (!above)
            return std::nullopt; // what feeds it has an unknown number of items
        if (output && output->type.list)
            return std::nullopt; // a list whose length only a run knows
        lists = std::max(lists, *above);
    }
    return count * lists;
}

} // namespace

ItemCounts countItems(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry) {
    ItemCounts counts;
    QMap<QString, std::optional<int>> &total = counts.total; // each node's items in all, down the graph
    QMap<QString, std::optional<int>> &toRun = counts.toRun; // and how many of them would run: at most what the stale mapped nodes before it make
    for (const QString &path : graph.order()) {
        if (const auto planned = check.itemTotals.constFind(path); planned != check.itemTotals.cend())
            total.insert(path, std::max(1, *planned));
        else
            total.insert(path, itemsIn(graph, path, registry, total));
        // A node the check could not plan runs at most as many items as the stale mapped node it reads (the others were cached).
        std::optional<int> limit = total.value(path);
        if (const auto planned = check.items.constFind(path); planned != check.items.cend()) {
            limit = std::max(1, *planned);
        } else if (limit) {
            const auto node = graph.nodes.constFind(path);
            for (const CompiledLink &link : node->links()) {
                const auto feeder = toRun.constFind(link.from.node);
                if (link.item < 0 && check.items.contains(link.from.node) && feeder != toRun.cend() && *feeder &&
                    total.value(link.from.node).value_or(1) > 1)
                    limit = std::min(*limit, **feeder);
            }
        }
        toRun.insert(path, limit);
    }
    return counts;
}

RunTimeEstimate estimateRunTime(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const RunTimes &times) {
    RunTimeEstimate estimate;
    const ItemCounts counts = countItems(graph, check, registry);
    for (const QString &path : graph.order()) {
        const NodeState state = check.states.value(path);
        if (state == NodeState::Cached) {
            ++estimate.cached;
            // What its result took to make, by the runs of the same work: its footer says it in a new session too (#758).
            if (const std::optional<double> took = times.expected(runTimeKey(graph, path, registry, check.routes.value(path).instance)))
                estimate.perNode.insert(path, *took * counts.total.value(path).value_or(1)); // per item, times its items, as a stale node's
        }
        if (state != NodeState::Stale)
            continue;
        ++estimate.nodes;
        const std::optional<double> expected = expectedOf(graph, path, registry, check.routes.value(path), times);
        if (!expected) {
            estimate.unknown << path;
            continue;
        }
        ++estimate.known;
        // The items that would run: the check's plan (the cached ones are not counted), else all of them.
        const std::optional<int> items = counts.toRun.value(path);
        if (!items)
            estimate.uncounted << path;
        estimate.seconds += *expected * items.value_or(1);
        estimate.perNode.insert(path, *expected * items.value_or(1));
    }
    return estimate;
}

QString roughDuration(double seconds) {
    if (seconds < 1)
        return QCoreApplication::translate("RunTimes", "under 1 s");
    // As far as the estimate is good: whole seconds under 10, fives under a minute, whole minutes to 10, fives after.
    if (seconds < 10)
        return QCoreApplication::translate("RunTimes", "%1 s").arg(qRound(seconds));
    if (seconds < 57)
        return QCoreApplication::translate("RunTimes", "%1 s").arg(qRound(seconds / 5) * 5);
    const int minutes = qRound(seconds / 60);
    if (minutes < 10)
        return QCoreApplication::translate("RunTimes", "%1 min").arg(minutes);
    const int five = qRound(seconds / 300) * 5;
    if (five < 60)
        return QCoreApplication::translate("RunTimes", "%1 min").arg(five);
    return five % 60 == 0 ? QCoreApplication::translate("RunTimes", "%1 h").arg(five / 60)
                          : QCoreApplication::translate("RunTimes", "%1 h %2 min").arg(five / 60).arg(five % 60);
}

} // namespace fugue
