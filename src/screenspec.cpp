#include "screenspec.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace {

// Wayland's fractional scale counts in 120ths.
constexpr long kScaleDenominator = 120;

} // namespace

QSize ScreenSpec::logicalSize() const {
    if (!isValid())
        return {};
    return {int(std::lround(pixels.width() / scale)), int(std::lround(pixels.height() / scale))};
}

QJsonObject ScreenSpec::toJson() const {
    QJsonObject json{{"width", pixels.width()}, {"height", pixels.height()}, {"scale", scale}};
    if (refreshRate > 0)
        json["refreshRate"] = refreshRate;
    return json;
}

ScreenSpec ScreenSpec::fromJson(const QJsonObject &json) {
    ScreenSpec spec;
    spec.pixels = QSize(json.value("width").toInt(), json.value("height").toInt());
    spec.scale = json.value("scale").toDouble(1);
    spec.refreshRate = std::max(0.0, json.value("refreshRate").toDouble());
    if (!spec.isValid() || !std::isfinite(spec.scale) || !std::isfinite(spec.refreshRate))
        return {};
    return spec;
}

ScreenSpec ScreenSpec::fitted(const ScreenSpec &wanted, QSize limit) {
    if (!wanted.isValid())
        return {};
    long numerator = std::max(1L, std::lround(wanted.scale * kScaleDenominator));
    long width = wanted.pixels.width();
    long height = wanted.pixels.height();
    if (limit.width() > 0 && limit.height() > 0) {
        const double shrink = std::min({1.0, double(limit.width()) / width, double(limit.height()) / height});
        if (shrink < 1) {
            numerator = std::max(1L, long(std::floor(numerator * shrink)));
            width = long(std::floor(width * shrink));
            height = long(std::floor(height * shrink));
        }
    }
    // The logical sizes whole at this scale come in steps; so do the pixels,
    // which must be even as well.
    long step = kScaleDenominator / std::gcd(numerator, kScaleDenominator);
    long pixelStep = step * numerator / kScaleDenominator;
    if (pixelStep % 2) {
        step *= 2;
        pixelStep *= 2;
    }
    const long logicalWidth = width * kScaleDenominator / (numerator * step) * step;
    const long logicalHeight = height * kScaleDenominator / (numerator * step) * step;
    if (logicalWidth <= 0 || logicalHeight <= 0)
        return {};
    ScreenSpec spec;
    spec.pixels = QSize(int(logicalWidth * numerator / kScaleDenominator),
                        int(logicalHeight * numerator / kScaleDenominator));
    spec.scale = double(numerator) / kScaleDenominator;
    spec.refreshRate = wanted.refreshRate;
    return spec;
}
