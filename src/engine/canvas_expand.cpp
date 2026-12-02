#include "engine/canvas_expand.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace fugue::canvas {

namespace {

Error refused(const QString &message, const QString &hint = {}) { return makeError(QStringLiteral("act_refused"), message, hint); }

// What a percent of a side is: a multiple of 16, at least 16 (the bar's 25% and 50%).
int percentOf(int side, double percent) {
    return std::max(expandMultiple, int(std::lround(double(side) * percent / 100.0 / expandMultiple)) * expandMultiple);
}

// A margin as the person wrote it: whole pixels, or a percent of that axis. 0 grows nothing. Negative would crop.
Result<int> marginOf(const QVariant &value, int side, const QString &name) {
    const QString text = value.toString().trimmed();
    const bool percent = text.endsWith(QLatin1Char('%'));
    bool ok = false;
    const double number = (percent ? text.chopped(1) : text).toDouble(&ok);
    if (!ok)
        return refused(QCoreApplication::translate("CanvasActions", "The %1 margin is not a number: %2.").arg(name, text.left(20)),
                       QStringLiteral("Give pixels (256) or a percent (25%)."));
    if (number < 0)
        return refused(QCoreApplication::translate("CanvasActions", "A negative margin would crop the picture, which Expand does not do."),
                       QStringLiteral("Give 0 or more."));
    if (number == 0)
        return 0;
    return percent ? percentOf(side, number) : int(std::lround(number));
}

// The ratio of a preset as {width, height}: the words are the wide ones (16:9), portrait turns them round (9:16).
std::optional<std::pair<int, int>> ratioOf(const QString &word, bool portrait) {
    if (!expandRatios().contains(word) || word == QLatin1String("original"))
        return std::nullopt;
    const QStringList parts = word.split(QLatin1Char(':'));
    const int wide = parts.value(0).toInt(), tall = parts.value(1).toInt();
    return portrait ? std::pair<int, int>{tall, wide} : std::pair<int, int>{wide, tall};
}

// The growth that gives `total` more pixels along one axis, centred: half before, half after, the odd 16 after.
std::pair<int, int> split(int total) {
    const int units = total / expandMultiple;
    const int before = (units / 2) * expandMultiple;
    return {before, total - before};
}

// Each margin cut into `count` parts, in multiples of 16 where the margin is one, the larger parts first.
QList<Margins> cut(const Margins &total, int count) {
    const auto part = [count](int margin, int i) {
        const int unit = margin % expandMultiple == 0 ? expandMultiple : 1;
        const int units = margin / unit;
        return (units / count + (i < units % count ? 1 : 0)) * unit;
    };
    QList<Margins> rounds;
    for (int i = 0; i < count; ++i)
        rounds.append({part(total.left, i), part(total.top, i), part(total.right, i), part(total.bottom, i)});
    return rounds;
}

bool fits(int width, int height, const QList<Margins> &rounds, double fraction) {
    for (const Margins &round : rounds) {
        // A multiple of 16 of slack: a bar's 50% rounded up to one is still one round.
        if (std::max(round.left, round.right) > std::max(1, int(width * fraction)) + expandMultiple
            || std::max(round.top, round.bottom) > std::max(1, int(height * fraction)) + expandMultiple)
            return false;
        width += round.left + round.right;
        height += round.top + round.bottom;
    }
    return true;
}

} // namespace

QStringList expandRatios() { return {QStringLiteral("original"), QStringLiteral("1:1"), QStringLiteral("5:4"), QStringLiteral("4:3"), QStringLiteral("3:2"), QStringLiteral("16:9")}; }

QStringList expandOrientations() { return {QStringLiteral("landscape"), QStringLiteral("portrait")}; }

Result<Margins> expandMargins(const QVariantMap &expand, int width, int height) {
    const bool bySide = expand.contains(QStringLiteral("side")), byMargins = expand.contains(QStringLiteral("margins")), byRatio = expand.contains(QStringLiteral("ratio"));
    if (int(bySide) + int(byMargins) + int(byRatio) > 1)
        return refused(QCoreApplication::translate("CanvasActions", "Give one way to say how far to grow: a side, margins or a ratio."),
                       QStringLiteral("Use --expand, --margins or --ratio."));
    Margins margins;
    if (byRatio) {
        const QString word = expand.value(QStringLiteral("ratio")).toString();
        const QString orientation = expand.value(QStringLiteral("orientation"), QStringLiteral("landscape")).toString();
        if (!expandRatios().contains(word))
            return refused(QCoreApplication::translate("CanvasActions", "%1 is not a ratio Expand offers.").arg(word.left(20)),
                           QStringLiteral("Choose %1.").arg(expandRatios().join(QStringLiteral(", "))));
        if (!expandOrientations().contains(orientation))
            return refused(QCoreApplication::translate("CanvasActions", "%1 is not an orientation.").arg(orientation.left(20)), QStringLiteral("Choose landscape or portrait."));
        const bool portrait = orientation == QLatin1String("portrait");
        // The smallest canvas of the ratio that holds the picture: the axis that is too short grows.
        int rw = width, rh = height;
        if (const auto preset = ratioOf(word, portrait)) {
            rw = preset->first;
            rh = preset->second;
        }
        const qint64 across = qint64(width) * rh, down = qint64(height) * rw; // width / height against rw / rh, without a division
        if (across < down) {
            const int total = int(std::lround((double(height) * rw / rh - width) / expandMultiple)) * expandMultiple;
            std::tie(margins.left, margins.right) = split(total);
        } else if (across > down) {
            const int total = int(std::lround((double(width) * rh / rw - height) / expandMultiple)) * expandMultiple;
            std::tie(margins.top, margins.bottom) = split(total);
        }
        // The picture already has the ratio (or is within 8 px of it): every side grows by 25%, so a preset always adds something.
        if (!margins.any())
            margins = {percentOf(width, 25), percentOf(height, 25), percentOf(width, 25), percentOf(height, 25)};
    } else if (byMargins) {
        const QVariantMap given = expand.value(QStringLiteral("margins")).toMap();
        const struct {
            const char *key;
            int side;
            int *to;
        } sides[] = {{"left", width, &margins.left}, {"top", height, &margins.top}, {"right", width, &margins.right}, {"bottom", height, &margins.bottom}};
        for (const auto &side : sides) {
            const Result<int> grown = marginOf(given.value(QLatin1String(side.key), 0), side.side, QLatin1String(side.key));
            if (!grown)
                return grown.errors();
            *side.to = grown.value();
        }
    } else {
        const QString side = expand.value(QStringLiteral("side")).toString();
        const bool horizontal = side == QLatin1String("left") || side == QLatin1String("right");
        if (!horizontal && side != QLatin1String("top") && side != QLatin1String("bottom"))
            return refused(QCoreApplication::translate("CanvasActions", "Pick the side to grow: left, right, top or bottom."),
                           QStringLiteral("Give --expand left|right|top|bottom, --margins or --ratio."));
        int grow = expand.value(QStringLiteral("pixels")).toInt();
        if (grow <= 0)
            grow = percentOf(horizontal ? width : height, expand.value(QStringLiteral("percent"), 25).toDouble());
        (side == QLatin1String("left") ? margins.left : side == QLatin1String("right") ? margins.right : side == QLatin1String("top") ? margins.top : margins.bottom) = grow;
    }
    if (!margins.any())
        return refused(QCoreApplication::translate("CanvasActions", "There is nothing to grow: every margin is 0."), QStringLiteral("Give at least one margin above 0."));
    return margins;
}

QList<Margins> expandRounds(const Margins &total, int width, int height, double maxFraction, int maxRounds) {
    if (!total.any())
        return {};
    QList<Margins> rounds;
    for (int count = 1; count <= std::max(1, maxRounds); ++count) {
        rounds = cut(total, count);
        if (fits(width, height, rounds, maxFraction))
            break;
    }
    rounds.removeIf([](const Margins &round) { return !round.any(); });
    return rounds;
}

RouteRect grownBounds(const Margins &margins, int width, int height) {
    return {-margins.left, -margins.top, width + margins.left + margins.right, height + margins.top + margins.bottom};
}

} // namespace fugue::canvas
