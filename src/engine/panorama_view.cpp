#include "engine/panorama_view.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace fugue::panorama {

namespace {
double radians(double degrees) { return degrees * kPi / 180.0; }
double halfSensor() { return kSensorLongSide / 2; }
} // namespace

const QStringList &aspectChoices() {
    static const QStringList choices{QStringLiteral("1:1"),  QStringLiteral("16:9"), QStringLiteral("9:16"), QStringLiteral("3:2"),
                                     QStringLiteral("2:3"),  QStringLiteral("4:3"),  QStringLiteral("3:4"),  QStringLiteral("5:4"),
                                     QStringLiteral("4:5"),  QStringLiteral("6:5"),  QStringLiteral("5:6"),  QStringLiteral("21:9"),
                                     QStringLiteral("9:21")};
    return choices;
}

double fieldOfView(double focal) { return 2 * std::atan(halfSensor() / focal) * 180.0 / kPi; }

std::optional<std::array<int, 2>> parseAspect(const QString &aspect) {
    const QStringList sides = aspect.split(QLatin1Char(':'));
    if (sides.size() != 2)
        return std::nullopt;
    bool across = false, down = false;
    const int a = sides.at(0).toInt(&across), d = sides.at(1).toInt(&down);
    if (!across || !down || a <= 0 || d <= 0)
        return std::nullopt;
    return std::array<int, 2>{a, d};
}

std::optional<std::array<int, 2>> frameSize(const QString &aspect, int longSide) {
    const auto ratio = parseAspect(aspect);
    if (!ratio || longSide < 1)
        return std::nullopt;
    const int a = (*ratio)[0], d = (*ratio)[1];
    const auto shorter = [&](int least, int most) { return std::max(1, int(std::lround(double(longSide) * least / most))); };
    return a >= d ? std::array<int, 2>{longSide, shorter(d, a)} : std::array<int, 2>{shorter(a, d), longSide};
}

Mat3 rotation(const Camera &camera) {
    const double y = radians(camera.yaw), p = radians(camera.pitch), r = radians(camera.roll);
    const double cy = std::cos(y), sy = std::sin(y), cp = std::cos(p), sp = std::sin(p), cr = std::cos(r), sr = std::sin(r);
    const Mat3 yaw{{{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}}};
    const Mat3 pitch{{{1, 0, 0}, {0, cp, sp}, {0, -sp, cp}}};
    const Mat3 roll{{{cr, sr, 0}, {-sr, cr, 0}, {0, 0, 1}}};
    const auto times = [](const Mat3 &a, const Mat3 &b) {
        Mat3 out{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                for (int k = 0; k < 3; ++k)
                    out[i][j] += a[i][k] * b[k][j];
        return out;
    };
    return times(yaw, times(pitch, roll));
}

Vec3 direction(const Mat3 &m, double tx, double ty) {
    const Vec3 v{m[0][0] * tx + m[0][1] * ty + m[0][2], m[1][0] * tx + m[1][1] * ty + m[1][2], m[2][0] * tx + m[2][1] * ty + m[2][2]};
    const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    return {v[0] / length, v[1] / length, v[2] / length};
}

std::array<double, 2> rayOf(double focal, int width, int height, double px, double py) {
    const double half = std::max(width, height) / 2.0, scale = halfSensor() / focal;
    return {(px + 0.5 - width / 2.0) / half * scale, -(py + 0.5 - height / 2.0) / half * scale};
}

std::array<double, 2> longitudeLatitude(const Vec3 &d) { return {std::atan2(d[0], d[2]), std::asin(std::clamp(d[1], -1.0, 1.0))}; }

QList<View> viewsFromText(const QString &text, QString *problem) {
    const auto fail = [&](const QString &why) {
        if (problem)
            *problem = why;
        return QList<View>();
    };
    QJsonParseError parse;
    const QJsonDocument document = QJsonDocument::fromJson(text.toUtf8(), &parse);
    if (parse.error != QJsonParseError::NoError || !document.isArray())
        return fail(QStringLiteral("Views must be a JSON list of {yaw, pitch, roll, focal, aspect}."));
    const QJsonArray list = document.array();
    if (list.isEmpty())
        return fail(QStringLiteral("There is no view: add at least one."));
    if (list.size() > kMaxViews)
        return fail(QStringLiteral("%1 views is over the limit of %2.").arg(list.size()).arg(kMaxViews));
    QList<View> views;
    for (qsizetype i = 0; i < list.size(); ++i) {
        const QString which = QStringLiteral("View %1").arg(i + 1);
        if (!list.at(i).isObject())
            return fail(QStringLiteral("%1 is not an object {yaw, pitch, roll, focal, aspect}.").arg(which));
        const QJsonObject o = list.at(i).toObject();
        View view;
        // A key that is there must be a number (a text such as "90" is no number); one that is not there keeps its default.
        QString wrong;
        const auto number = [&](const char *name, double fallback) {
            const QJsonValue value = o.value(QLatin1String(name));
            if (value.isUndefined())
                return fallback;
            if (!value.isDouble() && wrong.isEmpty())
                wrong = QStringLiteral("%1: %2 must be a number.").arg(which, QLatin1String(name));
            return value.toDouble(fallback);
        };
        view.camera = {number("yaw", 0), number("pitch", 0), number("roll", 0), number("focal", kDefaultFocal)};
        if (const QJsonValue aspect = o.value(QLatin1String("aspect")); !aspect.isUndefined()) {
            if (!aspect.isString() && wrong.isEmpty())
                wrong = QStringLiteral("%1: aspect must be a text such as \"3:2\".").arg(which);
            else if (aspect.isString())
                view.aspect = aspect.toString();
        }
        if (!wrong.isEmpty())
            return fail(wrong);
        if (!std::isfinite(view.camera.yaw) || !std::isfinite(view.camera.pitch) || !std::isfinite(view.camera.roll) || !std::isfinite(view.camera.focal))
            return fail(QStringLiteral("%1 has a number that is not finite.").arg(which));
        if (view.camera.pitch < -90 || view.camera.pitch > 90)
            return fail(QStringLiteral("%1: pitch %2 is outside -90 to 90.").arg(which).arg(view.camera.pitch));
        if (view.camera.focal < kMinFocal || view.camera.focal > kMaxFocal)
            return fail(QStringLiteral("%1: focal length %2 mm is outside %3 to %4.").arg(which).arg(view.camera.focal).arg(kMinFocal).arg(kMaxFocal));
        if (!aspectChoices().contains(view.aspect))
            return fail(QStringLiteral("%1: aspect \"%2\" is not one of %3.").arg(which, view.aspect, aspectChoices().join(QStringLiteral(", "))));
        views.append(view);
    }
    return views;
}

QString viewsToText(const QList<View> &views) {
    QJsonArray list;
    for (const View &view : views)
        list.append(QJsonObject{{"yaw", view.camera.yaw}, {"pitch", view.camera.pitch}, {"roll", view.camera.roll},
                                {"focal", view.camera.focal}, {"aspect", view.aspect}});
    return QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact));
}

} // namespace fugue::panorama
