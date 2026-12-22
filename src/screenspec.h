#pragma once

// A screen a host makes for one viewer in the viewer's own shape: as many
// pixels as the viewer has to show the picture on, at the viewer's scale, so
// text and windows come out the size they are on the viewer's own desktop,
// and at the viewer's refresh rate. Both sides speak of it in JSON.

#include <QJsonObject>
#include <QSize>

struct ScreenSpec {
    QSize pixels;
    // As Wayland's fractional scale has it: a whole number of 120ths.
    double scale = 1;
    // In Hz; 0 when the viewer can't tell.
    double refreshRate = 0;

    bool isValid() const { return !pixels.isEmpty() && scale > 0; }
    // In the screen's own (logical) pixels.
    QSize logicalSize() const;
    QJsonObject toJson() const;
    // Invalid when the JSON doesn't describe a screen.
    static ScreenSpec fromJson(const QJsonObject &json);

    // The screen nearest to wanted, and no larger, that a compositor can make
    // and an encoder can take: its scale a whole number of 120ths, its
    // logical size whole at that scale, its pixels even (YUV 4:2:0), and
    // within limit, the encoder's largest picture. When the limit is what's
    // short the scale gives, so the screen keeps its logical size and its
    // layout. Invalid when there's nothing to make.
    static ScreenSpec fitted(const ScreenSpec &wanted, QSize limit = {});

    bool operator==(const ScreenSpec &other) const {
        return pixels == other.pixels && scale == other.scale && refreshRate == other.refreshRate;
    }
    bool operator!=(const ScreenSpec &other) const { return !(*this == other); }
};
