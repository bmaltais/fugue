// The small text nodes (spec 14.2): Number to Text, Text to Number, Replace Text, Text Contains and Save Text.
// Nothing converts between a number and a text by itself (2.3), so the two conversions are nodes of their own.

#include <QLocale>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>

#include "engine/node_kernel.h"
#include "nodes/kernels.h"
#include "nodes/save_files.h"

namespace fugue::nodes {

namespace {

// A number as short as it can be that reads back as the same number: whole numbers with no exponent or point.
QString shortest(double value) {
    if (value == 0)
        return QStringLiteral("0"); // not "-0"
    if (std::trunc(value) == value && std::fabs(value) < 1e15)
        return QString::number(value, 'f', 0);
    return QLocale::c().toString(value, 'g', QLocale::FloatingPointShortest);
}

class NumberToTextKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const double value = context.input("value").json().toDouble();
        const int decimals = context.input("decimals").json().toInt(-1);
        return Values{{"text", Value(decimals < 0 ? shortest(value) : QString::number(value, 'f', std::min(decimals, 15)))}};
    }
};

// The number a text says, or an error on `text`: spaces around it are ignored, and "inf" or "nan" are not numbers here.
Result<double> parseNumber(const QString &text) {
    bool ok = false;
    const double value = QLocale::c().toDouble(text.trimmed(), &ok);
    if (!ok || !std::isfinite(value))
        return makeInputError(QStringLiteral("input_invalid"), QStringLiteral("text"),
                              QStringLiteral("\"%1\" is not a number.").arg(text.trimmed().left(60)),
                              QStringLiteral("Write digits with a . for decimals, for example 12, -0.5 or 1e3."));
    return value;
}

class TextToNumberKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Result<double> value = parseNumber(context.input("text").text());
        if (!value)
            return value.errors();
        return Values{{"value", Value(value.value())}};
    }

    // Under validate: a text written in the node must be a number; a linked one is not known yet.
    Errors check(const NodeContext &context) const override {
        if (!context.inputs.contains(QStringLiteral("text")))
            return {};
        const Result<double> value = parseNumber(context.input("text").text());
        return value ? Errors{} : value.errors();
    }
};

Error badPattern(const QRegularExpression &pattern) {
    return makeInputError(QStringLiteral("input_invalid"), QStringLiteral("find"),
                          QStringLiteral("The pattern does not compile: %1 (at character %2).")
                              .arg(pattern.errorString())
                              .arg(pattern.patternErrorOffset()),
                          QStringLiteral("Turn Regex off to look for the text as typed."));
}

class ReplaceTextKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        QString text = context.input("text").text();
        const QString find = context.input("find").text();
        const QString replace = context.input("replace").text();
        if (find.isEmpty())
            return Values{{"text", Value(text)}};
        if (context.input("regex").json().toBool()) {
            const QRegularExpression pattern(find);
            if (!pattern.isValid())
                return Result<Values>(badPattern(pattern));
            text.replace(pattern, replace);
        } else {
            text.replace(find, replace, Qt::CaseSensitive);
        }
        return Values{{"text", Value(text)}};
    }

    // Under validate: a pattern written in the node must compile.
    Errors check(const NodeContext &context) const override {
        if (!context.inputs.contains(QStringLiteral("find")) || !context.input("regex").json().toBool())
            return {};
        const QRegularExpression pattern(context.input("find").text());
        return pattern.isValid() || pattern.pattern().isEmpty() ? Errors{} : Errors{badPattern(pattern)};
    }
};

class TextContainsKernel : public NodeKernel {
public:
    Result<Values> run(const NodeContext &context) override {
        const Qt::CaseSensitivity sensitivity = context.input("case_sensitive").json().toBool(true) ? Qt::CaseSensitive : Qt::CaseInsensitive;
        return Values{{"result", Value(context.input("text").text().contains(context.input("find").text(), sensitivity))}};
    }
};

// Written like Save Image's file: the same name and folder rules, never overwriting, one file per item of a list (2.7).
class SaveTextKernel : public NodeKernel {
public:
    // Under validate: the name and folder written are ones a save can use.
    Errors check(const NodeContext &context) const override { return saveLocationProblems(context, QStringLiteral("txt")); }

    Result<Values> run(const NodeContext &context) override {
        const Result<SaveLocation> where = saveLocation(context, QStringLiteral("txt"));
        if (!where)
            return where.errors();
        const Result<QString> target = saveAsNew(where.value(), QStringLiteral("txt"), context.input("text").text().toUtf8());
        if (!target)
            return target.errors();
        return Values{{"path", Value(target.value())}};
    }
};

} // namespace

void addTextNodeKernels(Kernels &kernels) {
    kernels.add("fugue/number-to-text", std::make_shared<NumberToTextKernel>());
    kernels.add("fugue/text-to-number", std::make_shared<TextToNumberKernel>());
    kernels.add("fugue/replace-text", std::make_shared<ReplaceTextKernel>());
    kernels.add("fugue/text-contains", std::make_shared<TextContainsKernel>());
    kernels.add("fugue/save-text", std::make_shared<SaveTextKernel>());
}

} // namespace fugue::nodes
