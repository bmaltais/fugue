#include "price.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <cmath>

namespace fugue {

namespace {

constexpr double kMostUsd = 1000.0; // a price above this per unit is a typo, not a price
constexpr int kMostTerms = 8;
constexpr int kMostTiers = 8;
constexpr int kMostSide = 65536; // a side of a picture above this is a typo
constexpr double kMostMegapixels = 4096; // a picture of kMostSide x kMostSide

struct PerName {
    PriceTerm::Per per;
    const char *name;
};
constexpr PerName kPers[] = {{PriceTerm::Per::Image, "image"},
                             {PriceTerm::Per::Step, "step"},
                             {PriceTerm::Per::OutputMp, "output_mp"},
                             {PriceTerm::Per::InputMp, "input_mp"},
                             {PriceTerm::Per::StepMp, "step_mp"}};

QString perName(PriceTerm::Per per) {
    for (const PerName &entry : kPers)
        if (entry.per == per)
            return QLatin1String(entry.name);
    return {};
}

const char *roundName(PriceTerm::Round round) {
    switch (round) {
    case PriceTerm::Round::Up:
        return "up";
    case PriceTerm::Round::None:
        return "none";
    case PriceTerm::Round::Unknown:
        break;
    }
    return "unknown";
}

// A tier label's longer side in pixels: "512" is 512, "1K" 1024, "2K" 2048, "4K" 4096 (Gemini's imageSize). 0: not a size.
double tierSide(const QString &label) {
    bool ok = false;
    const bool thousands = label.endsWith(QLatin1Char('K'));
    const double number = (thousands ? label.chopped(1) : label).toDouble(&ok);
    return ok && number > 0 && std::isfinite(number) ? (thousands ? number * 1024 : number) : 0;
}

Error invalid(const QString &where, const QString &what) {
    return makeError(QStringLiteral("price_invalid"), QStringLiteral("The price of %1 is not usable: %2.").arg(where, what),
                     QStringLiteral("Give a price as {\"terms\": [{\"per\": \"image\", \"amount_usd\": 0.04}]}, or none."));
}

// A JSON number of dollars as whole nano-dollars, or the words for what is wrong with it.
std::optional<NanoUsd> nanoOf(const QJsonValue &value, QString *why) {
    if (!value.isDouble()) {
        *why = QStringLiteral("it is not a number");
        return std::nullopt;
    }
    const double usd = value.toDouble();
    if (!std::isfinite(usd) || usd < 0 || usd > kMostUsd) {
        *why = QStringLiteral("it is not between 0 and %1 dollars").arg(int(kMostUsd));
        return std::nullopt;
    }
    const double scaled = usd * double(kNanoPerUsd);
    const NanoUsd nano = qRound64(scaled);
    // Doubles carry about 15 digits, so a nano-dollar of a $1000 amount is still told apart; a digit beyond the ninth decimal is not kept.
    if (std::abs(scaled - double(nano)) > 1e-6 + double(nano) * 1e-12) {
        *why = QStringLiteral("it has more than 9 decimals");
        return std::nullopt;
    }
    return nano;
}

QString tierWords(const QList<QString> &labels) {
    if (labels.size() == 1)
        return labels.first();
    return labels.mid(0, labels.size() - 1).join(QStringLiteral(", ")) + QStringLiteral(" or ") + labels.last();
}

QString termText(const PriceTerm &term) {
    switch (term.per) {
    case PriceTerm::Per::Image: {
        if (term.tiers.isEmpty())
            return QStringLiteral("%1/image").arg(amountText(term.amount));
        // Tiers of one amount in a row read as one: "$0.134/1K or 2K, $0.24/4K image".
        QStringList parts;
        for (int i = 0; i < term.tiers.size();) {
            QList<QString> labels;
            int j = i;
            while (j < term.tiers.size() && term.tiers.at(j).amount == term.tiers.at(i).amount)
                labels.append(term.tiers.at(j++).size);
            parts << QStringLiteral("%1/%2").arg(amountText(term.tiers.at(i).amount), tierWords(labels));
            i = j;
        }
        return parts.join(QStringLiteral(", ")) + QStringLiteral(" image");
    }
    case PriceTerm::Per::OutputMp:
    case PriceTerm::Per::InputMp: {
        const QString noun = term.per == PriceTerm::Per::OutputMp ? QStringLiteral("MP") : QStringLiteral("input MP");
        if (!term.first)
            return QStringLiteral("%1/%2").arg(amountText(term.amount), noun);
        return QStringLiteral("%1 first %2, %3/%2 after").arg(amountText(*term.first), noun, amountText(term.amount));
    }
    case PriceTerm::Per::StepMp:
        return QStringLiteral("%1/MP/step").arg(amountText(term.amount));
    case PriceTerm::Per::Step:
        return QStringLiteral("%1/step").arg(amountText(term.amount));
    }
    return {};
}

} // namespace

double usdOf(NanoUsd nano) { return double(nano) / double(kNanoPerUsd); }

QString amountText(NanoUsd amount) {
    const bool negative = amount < 0;
    const NanoUsd whole = (negative ? -amount : amount) / kNanoPerUsd;
    QString fraction = QStringLiteral("%1").arg((negative ? -amount : amount) % kNanoPerUsd, 9, 10, QLatin1Char('0'));
    while (fraction.size() > 2 && fraction.endsWith(QLatin1Char('0')))
        fraction.chop(1);
    return QStringLiteral("%1$%2.%3").arg(negative ? QStringLiteral("-") : QString()).arg(whole).arg(fraction);
}

QString Price::text() const {
    QStringList parts;
    for (const PriceTerm &term : terms)
        parts << termText(term);
    return (approximate ? QStringLiteral("~") : QString()) + parts.join(QStringLiteral(", "));
}

QJsonObject Price::toJson() const {
    QJsonArray array;
    for (const PriceTerm &term : terms) {
        QJsonObject object{{"per", perName(term.per)}};
        if (term.tiers.isEmpty()) {
            object.insert("amount_usd", usdOf(term.amount));
        } else {
            QJsonArray tiers;
            for (const PriceTier &tier : term.tiers)
                tiers.append(QJsonObject{{"size", tier.size}, {"amount_usd", usdOf(tier.amount)}});
            object.insert("tiers", tiers);
        }
        if (term.first)
            object.insert("first", usdOf(*term.first));
        if (term.per == PriceTerm::Per::OutputMp || term.per == PriceTerm::Per::InputMp || term.per == PriceTerm::Per::StepMp)
            object.insert("round", QLatin1String(roundName(term.round)));
        array.append(object);
    }
    QJsonObject object{{"terms", array}, {"approximate", approximate}};
    if (inputUnpriced)
        object.insert("input_unpriced", true);
    if (promptUnpriced)
        object.insert("prompt_unpriced", true);
    if (checked.isValid())
        object.insert("checked", checked.toString(Qt::ISODate));
    if (!source.isEmpty())
        object.insert("source", source);
    if (unsetSize)
        object.insert("unset_size", QJsonObject{{"width", unsetSize->size.width()}, {"height", unsetSize->size.height()}, {"source", unsetSize->source}});
    if (inputMaxSide)
        object.insert("input_max_side", *inputMaxSide);
    if (outputSides)
        object.insert("output_sides", QJsonObject{{"min", outputSides->first}, {"max", outputSides->second}});
    if (!outputMegapixels.isEmpty()) {
        QJsonArray values;
        for (const double value : outputMegapixels)
            values.append(value);
        object.insert("output_megapixels", values);
    }
    return object;
}

std::optional<NanoUsd> imageAmount(const PriceTerm &term, const std::optional<QSize> &size) {
    if (term.tiers.isEmpty())
        return term.amount;
    if (term.tiers.size() == 1)
        return term.tiers.first().amount;
    if (!size || size->isEmpty())
        return std::nullopt;
    const double side = std::max(size->width(), size->height());
    const PriceTier *best = nullptr;
    double distance = 1e9;
    for (const PriceTier &tier : term.tiers) {
        const double d = std::abs(std::log(tierSide(tier.size) / side));
        if (d < distance) {
            distance = d;
            best = &tier;
        }
    }
    return best ? std::optional<NanoUsd>(best->amount) : std::nullopt;
}

Result<Price> parsePrice(const QJsonValue &value, const QString &where) {
    if (!value.isObject())
        return invalid(where, QStringLiteral("it is not an object"));
    const QJsonObject object = value.toObject();
    for (auto it = object.begin(); it != object.end(); ++it)
        if (!QSet<QString>{"terms", "approximate", "input_unpriced", "checked", "source", "unset_size", "input_max_side", "output_sides", "prompt_unpriced", "output_megapixels"}.contains(it.key()))
            return invalid(where, QStringLiteral("\"%1\" is not a field of a price").arg(it.key()));
    Price price;
    if (!object.value("terms").isArray() || object.value("terms").toArray().isEmpty())
        return invalid(where, QStringLiteral("it has no terms"));
    const QJsonArray terms = object.value("terms").toArray();
    if (terms.size() > kMostTerms)
        return invalid(where, QStringLiteral("it has more than %1 terms").arg(kMostTerms));
    for (int index = 0; index < terms.size(); ++index) {
        const QString at = QStringLiteral("term %1").arg(index + 1);
        if (!terms.at(index).isObject())
            return invalid(where, QStringLiteral("%1 is not an object").arg(at));
        const QJsonObject row = terms.at(index).toObject();
        for (auto it = row.begin(); it != row.end(); ++it)
            if (!QSet<QString>{"per", "amount_usd", "first", "tiers", "round"}.contains(it.key()))
                return invalid(where, QStringLiteral("%1 has no field \"%2\"").arg(at, it.key()));
        PriceTerm term;
        bool known = false;
        for (const PerName &entry : kPers)
            if (row.value("per").toString() == QLatin1String(entry.name)) {
                term.per = entry.per;
                known = true;
            }
        if (!known)
            return invalid(where, QStringLiteral("%1 is per \"%2\", which is none of image, step, output_mp, input_mp, step_mp")
                                      .arg(at, row.value("per").isString() ? row.value("per").toString() : QStringLiteral("?")));
        const bool megapixels = term.per == PriceTerm::Per::OutputMp || term.per == PriceTerm::Per::InputMp;
        QString why;
        if (row.contains("tiers")) {
            if (term.per != PriceTerm::Per::Image)
                return invalid(where, QStringLiteral("%1 has tiers, which only an image term takes").arg(at));
            if (row.contains("amount_usd"))
                return invalid(where, QStringLiteral("%1 has both an amount and tiers").arg(at));
            const QJsonArray tiers = row.value("tiers").toArray();
            if (!row.value("tiers").isArray() || tiers.isEmpty() || tiers.size() > kMostTiers)
                return invalid(where, QStringLiteral("%1 has no usable tiers").arg(at));
            QSet<double> sides;
            for (const QJsonValue &entry : tiers) {
                const QJsonObject tier = entry.toObject();
                for (auto it = tier.begin(); it != tier.end(); ++it)
                    if (it.key() != QLatin1String("size") && it.key() != QLatin1String("amount_usd"))
                        return invalid(where, QStringLiteral("a tier of %1 has no field \"%2\"").arg(at, it.key()));
                const QString size = tier.value("size").toString();
                const double side = tierSide(size);
                if (side <= 0 || sides.contains(side))
                    return invalid(where, QStringLiteral("a tier of %1 is of size \"%2\", which is not a size or is repeated").arg(at, size));
                sides.insert(side);
                const std::optional<NanoUsd> amount = nanoOf(tier.value("amount_usd"), &why);
                if (!amount)
                    return invalid(where, QStringLiteral("the amount of tier %1 of %2: %3").arg(size, at, why));
                term.tiers.append(PriceTier{size, *amount});
            }
        } else {
            const std::optional<NanoUsd> amount = nanoOf(row.value("amount_usd"), &why);
            if (!amount)
                return invalid(where, QStringLiteral("the amount of %1: %2").arg(at, row.contains("amount_usd") ? why : QStringLiteral("it is missing")));
            term.amount = *amount;
        }
        if (row.contains("first")) {
            if (!megapixels)
                return invalid(where, QStringLiteral("%1 has a first amount, which only an output_mp or input_mp term takes").arg(at));
            term.first = nanoOf(row.value("first"), &why);
            if (!term.first)
                return invalid(where, QStringLiteral("the first amount of %1: %2").arg(at, why));
        }
        if (row.contains("round")) {
            if (!megapixels && term.per != PriceTerm::Per::StepMp)
                return invalid(where, QStringLiteral("%1 has a rounding, which only a megapixel term takes").arg(at));
            const QString round = row.value("round").toString();
            if (round == QLatin1String("up"))
                term.round = PriceTerm::Round::Up;
            else if (round == QLatin1String("none"))
                term.round = PriceTerm::Round::None;
            else if (round == QLatin1String("unknown"))
                term.round = PriceTerm::Round::Unknown;
            else
                return invalid(where, QStringLiteral("the rounding of %1 is \"%2\", which is none of up, none, unknown").arg(at, round));
        }
        price.terms.append(term);
    }
    for (const char *flag : {"approximate", "input_unpriced", "prompt_unpriced"})
        if (object.contains(QLatin1String(flag)) && !object.value(QLatin1String(flag)).isBool())
            return invalid(where, QStringLiteral("\"%1\" is not true or false").arg(QLatin1String(flag)));
    price.approximate = object.value("approximate").toBool(false);
    price.inputUnpriced = object.value("input_unpriced").toBool(false);
    price.promptUnpriced = object.value("prompt_unpriced").toBool(false);
    if (object.contains("checked")) {
        price.checked = QDate::fromString(object.value("checked").toString(), Qt::ISODate);
        if (!price.checked.isValid())
            return invalid(where, QStringLiteral("\"checked\" is not a date as 2026-12-01"));
    }
    if (object.contains("source")) {
        if (!object.value("source").isString())
            return invalid(where, QStringLiteral("\"source\" is not text"));
        price.source = object.value("source").toString();
    }
    if (object.contains("unset_size")) {
        const QJsonObject unset = object.value("unset_size").toObject();
        for (auto it = unset.begin(); it != unset.end(); ++it)
            if (it.key() != QLatin1String("width") && it.key() != QLatin1String("height") && it.key() != QLatin1String("source"))
                return invalid(where, QStringLiteral("\"unset_size\" has no field \"%1\"").arg(it.key()));
        const int width = unset.value("width").toInt(), height = unset.value("height").toInt();
        if (!object.value("unset_size").isObject() || !unset.value("width").isDouble() || !unset.value("height").isDouble() || width < 1 || height < 1 ||
            width > kMostSide || height > kMostSide || unset.value("source").toString().isEmpty())
            return invalid(where, QStringLiteral("\"unset_size\" is not a width and a height of 1 to %1 and the page that names them as \"source\"").arg(kMostSide));
        price.unsetSize = UnsetSize{QSize(width, height), unset.value("source").toString()};
    }
    if (object.contains("input_max_side")) {
        const QJsonValue side = object.value("input_max_side");
        if (!side.isDouble() || side.toDouble() != std::floor(side.toDouble()) || side.toInt() < 1 || side.toInt() > kMostSide)
            return invalid(where, QStringLiteral("\"input_max_side\" is not a whole number of pixels from 1 to %1").arg(kMostSide));
        price.inputMaxSide = side.toInt();
    }
    if (object.contains("output_sides")) {
        const QJsonObject sides = object.value("output_sides").toObject();
        const int least = sides.value("min").toInt(), most = sides.value("max").toInt();
        if (!object.value("output_sides").isObject() || sides.size() != 2 || !sides.value("min").isDouble() || !sides.value("max").isDouble() || least < 1 ||
            most < least || most > kMostSide)
            return invalid(where, QStringLiteral("\"output_sides\" is not {\"min\": a, \"max\": b} with 1 <= a <= b <= %1").arg(kMostSide));
        price.outputSides = std::pair<int, int>(least, most);
    }
    if (object.contains("output_megapixels")) {
        const QJsonArray values = object.value("output_megapixels").toArray();
        if (!object.value("output_megapixels").isArray() || values.isEmpty() || values.size() > kMostTiers)
            return invalid(where, QStringLiteral("\"output_megapixels\" is not a list of 1 to %1 numbers").arg(kMostTiers));
        for (const QJsonValue &value : values) {
            if (!value.isDouble() || !std::isfinite(value.toDouble()) || value.toDouble() <= 0 || value.toDouble() > kMostMegapixels)
                return invalid(where, QStringLiteral("\"output_megapixels\" has a value that is not a number above 0 and up to %1").arg(kMostMegapixels));
            price.outputMegapixels.append(value.toDouble());
        }
    }
    return price;
}

QSize withinSide(const QSize &picture, int side) {
    const qint64 longer = std::max(picture.width(), picture.height());
    if (longer <= side || picture.isEmpty())
        return picture;
    const auto shrunk = [&](int length) { return int(std::max<qint64>(1, (qint64(length) * side * 2 + longer) / (longer * 2))); };
    return picture.width() >= picture.height() ? QSize(side, shrunk(picture.height())) : QSize(shrunk(picture.width()), side);
}

PriceField priceOfRow(const QJsonObject &row, const QString &where) {
    PriceField field;
    if (!row.contains("price"))
        return field;
    Result<Price> parsed = parsePrice(row.value("price"), where);
    if (parsed)
        field.price = parsed.value();
    else
        field.refused = parsed.error().message;
    return field;
}

} // namespace fugue
