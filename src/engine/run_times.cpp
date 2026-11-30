#include "engine/run_times.h"

#include <QCoreApplication>
#include <QFileInfo>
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

RunTimes::RunTimes(QString path) : m_path(std::move(path)) {}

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

void RunTimes::record(const QString &key, double seconds) {
    if (key.isEmpty() || !(seconds >= 0) || !std::isfinite(seconds))
        return;
    const QMutexLocker lock(&m_mutex);
    m_readSize = -2; // read it again: another process may have written since
    QJsonObject root = read();
    QJsonObject keys = root.value(QStringLiteral("keys")).toObject();
    QJsonArray times = keys.value(key).toObject().value(QStringLiteral("seconds")).toArray();
    times.append(seconds);
    while (times.size() > kKept)
        times.removeFirst();
    // A counter orders the keys by their last record, so the oldest go first when there are too many.
    const qint64 order = root.value(QStringLiteral("next")).toInteger() + 1;
    keys.insert(key, QJsonObject{{"seconds", times}, {"order", order}});
    while (keys.size() > kKeys) {
        auto oldest = std::min_element(keys.begin(), keys.end(), [](const QJsonValueRef &a, const QJsonValueRef &b) {
            return a.toObject().value(QStringLiteral("order")).toInteger() < b.toObject().value(QStringLiteral("order")).toInteger();
        });
        keys.erase(oldest);
    }
    root.insert(QStringLiteral("format"), 1);
    root.insert(QStringLiteral("next"), order);
    root.insert(QStringLiteral("keys"), keys);
    makeFolder(QFileInfo(m_path).absolutePath());
    writeJsonFile(m_path, root);
    m_readSize = -2; // what was written is read back at the next lookup
}

std::optional<double> RunTimes::expected(const QString &key) const {
    const QMutexLocker lock(&m_mutex);
    const QJsonArray found = read().value(QStringLiteral("keys")).toObject().value(key).toObject().value(QStringLiteral("seconds")).toArray();
    QList<double> times;
    for (const QJsonValue &value : found)
        if (value.isDouble() && value.toDouble() >= 0)
            times << value.toDouble();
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
                       writtenNumber(node, QStringLiteral("steps"))}
        .join(QLatin1Char('|'));
}

QJsonObject RunTimeEstimate::toJson() const {
    return QJsonObject{{"seconds", seconds}, {"nodes", nodes}, {"known", known}, {"at_least", atLeast()}, {"unknown", QJsonArray::fromStringList(unknown)}};
}

QString RunTimeEstimate::line() const {
    if (nodes == 0)
        return QStringLiteral("nothing to run: every node is cached");
    const QString time = seconds < 1 ? QStringLiteral("under 1 s") : QStringLiteral("about ") + roughDuration(seconds);
    // (the command line is English; the window's readout is translated: CanvasRuns::runTimeView)
    return atLeast() ? QStringLiteral("at least %1 (%2 of %3 nodes have run before)").arg(time).arg(known).arg(nodes) : time;
}

RunTimeEstimate estimateRunTime(const CompiledGraph &graph, const GraphCheck &check, const Registry &registry, const RunTimes &times) {
    RunTimeEstimate estimate;
    for (const QString &path : graph.order()) {
        if (check.states.value(path) != NodeState::Stale)
            continue;
        ++estimate.nodes;
        const std::optional<double> expected = times.expected(runTimeKey(graph, path, registry, check.routes.value(path).instance));
        if (expected) {
            ++estimate.known;
            estimate.seconds += *expected;
        } else {
            estimate.unknown << path;
        }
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
