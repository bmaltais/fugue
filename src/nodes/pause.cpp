// Pause and Choose Images (#784, spec 14.1): the run ends at the node until a person has looked, and Continue runs it again with the
// answer stored in the node. One mechanism, two nodes (and Video Frame picking by hand, which approves its video through `approval`).
// The kernel decides from four things: the value it holds, the stored answer (`approved`: the content hash of the value; `picks`: the
// content hashes of the pictures picked), `mode`, and `resume`, which a run sets and the document never holds ("" waits, "stored" is
// Continue, "continue" passes everything, "fail" is the command line).
// Not passing is the error `waiting_for_you`, which the scheduler turns into a waiting node (9.2), or `needs_person` for "fail".
// The hashes of what the node holds go in the error's `valid`, so the canvas can write a pick by hash.

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include "engine/canonical.h"
#include "engine/node_kernel.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

QString hashOf(const Value &value) { return canonicalHash(value.identity()); }

QList<Value> itemsOf(const Value &value) { return value.isList() ? value.items() : QList<Value>{value}; }

// The answer the run asks for, as the node's `resume` input says.
enum class Ask { Wait, Stored, All, Fail };

Ask askOf(const NodeContext &context) {
    const QString resume = context.input("resume").text();
    if (resume == QLatin1String("stored"))
        return Ask::Stored;
    if (resume == QLatin1String("continue"))
        return Ask::All;
    if (resume == QLatin1String("fail"))
        return Ask::Fail;
    return Ask::Wait;
}

// The node has no answer: it waits for a person (the hint names its `button`), or (the command line) fails.
Error noAnswer(const NodeContext &context, Ask ask, const QString &what, const QString &button, const QJsonArray &held) {
    Error error;
    if (ask == Ask::Fail) {
        error = makeError(QStringLiteral("needs_person"),
                          QStringLiteral("%1 needs a person to %2, and a command line has no one to ask.")
                              .arg(context.type ? context.type->name : QStringLiteral("This node"), what),
                          QStringLiteral("Run it in the window, or add --continue-pauses to pass everything on."));
    } else {
        error = makeError(QStringLiteral("waiting_for_you"), QStringLiteral("The run is waiting for you at this node."),
                          QStringLiteral("Press %1 on the node.").arg(button));
    }
    error.valid = held;
    return error;
}

class PauseKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Value value = context.input("value");
        const QString mode = context.input("mode").text();
        if (mode == QLatin1String("Never pause"))
            return Values{{"value", value}};
        const bool keeps = mode == QLatin1String("Keep last approval");
        if (const auto waits = approval(context, value, keeps, QStringLiteral("look at its value and press Continue"), QStringLiteral("Continue")))
            return Result<Values>(*waits);
        return Values{{"value", value}};
    }
};

class ChooseImagesKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QList<Value> items = itemsOf(context.input("images"));
        const Ask ask = askOf(context);
        QJsonArray hashes;
        for (const Value &item : items)
            hashes.append(hashOf(item));
        QSet<QString> picks;
        for (const QJsonValue &pick : QJsonDocument::fromJson(context.input("picks").text().toUtf8()).array())
            picks.insert(pick.toString());
        // The picks that are among the pictures held, in the pictures' order: a pick of a picture that is gone (an edit upstream)
        // is stale and counts for nothing.
        QList<Value> picked;
        for (qsizetype i = 0; i < items.size(); ++i)
            if (picks.contains(hashes.at(int(i)).toString()))
                picked.append(items.at(i));
        const bool keeps = context.input("mode").text() == QLatin1String("Keep last pick");
        if (ask == Ask::All)
            return Values{{"images", items.size() == 1 ? items.first() : Value::list(items)}};
        if ((ask == Ask::Stored || keeps) && !picked.isEmpty())
            return Values{{"images", picked.size() == 1 ? picked.first() : Value::list(picked)}};
        return Result<Values>(noAnswer(context, ask, QStringLiteral("look at its pictures and press Continue"), QStringLiteral("Continue"), hashes));
    }
};

} // namespace

std::optional<Error> approval(const NodeContext &context, const Value &value, bool keeps, const QString &what, const QString &button) {
    const QString hash = hashOf(value);
    const Ask ask = askOf(context);
    const QString approved = context.input("approved").text();
    const bool stored = !approved.isEmpty() && approved == hash;
    if (ask == Ask::All || ((ask == Ask::Stored || keeps) && stored))
        return std::nullopt;
    return noAnswer(context, ask, what, button, QJsonArray{hash});
}

void addPauseKernels(Kernels &kernels) {
    kernels.add("fugue/pause", std::make_shared<PauseKernel>());
    kernels.add("fugue/choose-images", std::make_shared<ChooseImagesKernel>());
}

} // namespace fugue::nodes
