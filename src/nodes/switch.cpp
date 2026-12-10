// If/Else Switch, Route and Pick from List (spec 14.1, 14.2). The Switch passes on the value of one of two inputs, chosen by a
// boolean. Both are lazy (3.2, 9.9), so only what feeds the chosen one runs.

#include <cmath>

#include "engine/node_kernel.h"
#include "nodes/kernels.h"

namespace fugue::nodes {

namespace {

class SwitchKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const QString side = chosen(context.input("condition"));
        const Value value = context.input(side);
        if (value.isEmpty())
            return Result<Values>(makeInputError(
                QStringLiteral("switch_empty"), side,
                QStringLiteral("The condition is %1, so the value comes from %2, which has no value.")
                    .arg(side == QLatin1String("on_true") ? QStringLiteral("true") : QStringLiteral("false"), side),
                QStringLiteral("Link something to %1, or flip the condition.").arg(side)));
        return Values{{"value", value}};
    }

    // Only the chosen side is needed. The condition is a required input, so it is there once the node is asked.
    QStringList lazyInputs(const NodeType &, const Values &ready) const override { return {chosen(ready.value("condition"))}; }

private:
    static QString chosen(const Value &condition) {
        return condition.kind() == Value::Kind::Json && condition.json().toBool() ? QStringLiteral("on_true")
                                                                                   : QStringLiteral("on_false");
    }
};

// Route (spec 14.1): the inverse. The value goes out on the output the condition names; the other output is left out, which
// the scheduler stores as empty, so a node whose required input is linked to it is skipped as upstream_empty (3.3). `value` is
// lazy only so that the node is never mapped over a list of conditions (list_not_mapped, 2.7); it is always asked for.
class RouteKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const bool yes = context.input("condition").kind() == Value::Kind::Json && context.input("condition").json().toBool();
        return Values{{yes ? "if_true" : "if_false", context.input("value")}};
    }

    QStringList lazyInputs(const NodeType &, const Values &) const override { return {QStringLiteral("value")}; }
};

// Pick from List (spec 14.2): item `index` of the list, 0 the first, a negative index from the end. `list` takes the whole list
// (`takes_list`), so a list of indexes is what maps the node (2.7), one pick each. A single value is a list of one (2.7).
class PickFromListKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Value list = context.input("list");
        const QList<Value> items = list.isList() ? list.items() : QList<Value>{list};
        const int count = int(items.size());
        const long long index = std::llround(context.input("index").number());
        const long long place = index < 0 ? index + count : index;
        if (place < 0 || place >= count)
            return Result<Values>(makeInputError(
                QStringLiteral("value_out_of_range"), QStringLiteral("index"),
                QStringLiteral("The index %1 is outside the list, which has %2 %3.")
                    .arg(index).arg(count).arg(count == 1 ? QStringLiteral("item") : QStringLiteral("items")),
                QStringLiteral("Use 0 to %1, or -1 to -%2 to count from the end.").arg(count - 1).arg(count)));
        return Values{{"item", items.at(int(place))}};
    }
};

// Each item (spec 14.2, 2.7): passes the list on as it is. What it does is the mark on its output (`each_item`): the node it is
// linked to runs once per item, even into an input that takes a whole list. The mark is the link's, not the value's, so it does
// not go past that node.
class EachItemKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override { return Values{{"items", context.input("list")}}; }
};

} // namespace

void addSwitchKernels(Kernels &kernels) {
    kernels.add("fugue/switch", std::make_shared<SwitchKernel>());
    kernels.add("fugue/route", std::make_shared<RouteKernel>());
    kernels.add("fugue/pick-from-list", std::make_shared<PickFromListKernel>());
    kernels.add("fugue/each-item", std::make_shared<EachItemKernel>());
}

} // namespace fugue::nodes
