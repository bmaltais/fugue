#pragma once

// What a paid service charges for a model (#403, spec 8.12), read once where a model list is read: the four tables in
// share/providers/*-models.json and a provider module's describe (a model's optional `price`). The title people see ("$0.04/image")
// is made from it, never kept beside it. A model with no price has none (std::nullopt): its cost is unknown, never zero.
//
// A price is a few terms added together. A term is one charge: `per` what it is for, `amount_usd`, and, when a vendor needs more
// than one number, `first` (what the first unit costs) or `tiers` (one amount per output size). Money is held as whole
// nano-dollars (1e-9 USD) in a qint64: a vendor's amounts reach fractions of a thousandth of a dollar, and a double sum of them
// drifts (0.1 + 0.2), an integer sum never does. A nano-dollar is below any amount a vendor can bill, a $1000 price per unit still
// leaves 9 digits of headroom in 64 bits, and a JSON number with more than 9 decimals is refused rather than rounded.
//
//   {"terms": [{"per": "output_mp", "amount_usd": 0.002, "first": 0.015, "round": "unknown"},
//              {"per": "input_mp", "amount_usd": 0.002, "round": "unknown"}],
//    "approximate": false, "checked": "2026-12-01", "source": "https://developers.cloudflare.com/workers-ai/platform/pricing/"}
//
// `per`: image (one output picture; with `tiers`, by the picture's longer side), step (each step of the job, whatever the size),
// output_mp (each megapixel of the output), input_mp (each megapixel of each input picture) or step_mp (each output megapixel for
// each step). A
// megapixel is 1024 x 1024 pixels, as Fugue's Image Size counts it and Cloudflare's own tiles do: fal.ai, whose prices are per megapixel,
// states none (1024 x 1024 or 1,000,000: read 2026-12-01), so its per-megapixel prices are `approximate`. `round` says how a megapixel count
// is billed: up (a whole megapixel at a time, per picture), none, or unknown (the vendor does not say: taken as up). `approximate`:
// not confirmed on a vendor's page, so an estimate made from it says "about". `input_unpriced`: the vendor bills input pictures
// but the terms do not say how much, so a node that sends one costs "at least" what they add up to. `prompt_unpriced`: the vendor
// bills the prompt's tokens (and, for a model that thinks, its thinking tokens) beside the terms, and the terms do not count them, so
// every node of the model costs "at least". `unset_size`, `input_max_side`, `output_sides` and `output_megapixels` say what the
// vendor does with the size and the pictures a node sends (UnsetSize and Price's fields): the cost is that of what is sent.

#include <QDate>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QSize>
#include <QString>

#include <optional>
#include <utility>

#include "engine/result.h"

namespace fugue {

using NanoUsd = qint64;
constexpr NanoUsd kNanoPerUsd = 1000000000;
// A megapixel as the vendors and Image Size count it.
constexpr qint64 kPriceMegapixel = 1024 * 1024;

struct PriceTier {
    QString size;    // an imageSize label: "512", "1K", "2K", "4K"
    NanoUsd amount = 0;
};

struct PriceTerm {
    enum class Per { Image, Step, OutputMp, InputMp, StepMp };
    enum class Round { Unknown, Up, None };

    Per per = Per::Image;
    NanoUsd amount = 0;               // unused when `tiers` is not empty
    std::optional<NanoUsd> first;     // output_mp and input_mp: what the first megapixel costs
    QList<PriceTier> tiers;           // image only: by the output's longer side, the nearest tier as Gemini picks its imageSize
    Round round = Round::Unknown;
};

// The size a vendor makes when the node sends none, where the vendor's own page names it (`unset_size`: width, height and the page).
// Gemini's "1K" is a longer side of 1024; a model whose page does not name one has none: its cost with no size is unknown.
struct UnsetSize {
    QSize size;
    QString source;
};

struct Price {
    QList<PriceTerm> terms;
    bool approximate = false;
    bool inputUnpriced = false;
    // The vendor bills the prompt's tokens (and thinking tokens) beside the terms: the terms are a floor (Gemini).
    bool promptUnpriced = false;
    std::optional<UnsetSize> unsetSize;
    // The longest side of an input picture as the provider sends it (`input_max_side`: Cloudflare takes none of 512 or more, so the
    // provider sends each within 511 x 511, aspect kept, never enlarged): input pictures are priced at that size. None: sent as they are.
    std::optional<int> inputMaxSide;
    // The range each side of the output is held to by the provider (`output_sides`: {"min", "max"}; Cloudflare clamps a width and a
    // height to 256..1920): the megapixels billed are those of the picture made, not of the size asked for.
    std::optional<std::pair<int, int>> outputSides;
    // The output megapixels the provider sends (`output_megapixels`, Replicate's klein): the one nearest to the size asked for, on a log
    // scale, with no input picture (a picture sets the shape, and the vendor's own default size applies: not known). The megapixels billed are
    // that value's.
    QList<double> outputMegapixels;
    QDate checked;                    // when the terms were read from the vendor; null when not said
    QString source;                   // where

    // "$0.04/image", "~$0.0012/MP", "$0.0336/1K, $0.0504/2K, $0.113/4K image": the terms as a model's title shows them.
    QString text() const;
    // The form parsePrice reads.
    QJsonObject toJson() const;
};

// Reads a model's `price`. A price that is not one object of well-formed terms is an error in words naming `where` ("fal.ai
// fal-ai/flux/dev"); the caller offers the model with no price. Nothing is repaired or guessed.
Result<Price> parsePrice(const QJsonValue &value, const QString &where);

// The price of a row of a table or a describe reply, as parsePrice reads it: none when the row has none, and also when it is refused,
// with the words for it in `refused`.
struct PriceField {
    std::optional<Price> price;
    QString refused;
};
PriceField priceOfRow(const QJsonObject &row, const QString &where);

// The size of a picture sent within `side` x `side`: the aspect kept, a smaller one not enlarged, the shorter side rounded to the
// nearest pixel and at least one (libvips' thumbnail with size down, as the Cloudflare provider asks for it).
QSize withinSide(const QSize &picture, int side);

// What an image term charges for a picture of this size: its amount, or the amount of the tier nearest the picture's longer side
// (on a log scale, as Gemini picks its imageSize). A term with one tier needs no size; nothing when there are several and the size
// is not known.
std::optional<NanoUsd> imageAmount(const PriceTerm &term, const std::optional<QSize> &size);

// Nano-dollars as the dollars a JSON figure holds (`..._usd`): divided once, never summed as doubles.
double usdOf(NanoUsd nano);

// An amount as a person reads it: "$0.04", "$0.0006", "$12.50"; nano-dollars to the digit, never through a double.
QString amountText(NanoUsd amount);

} // namespace fugue
