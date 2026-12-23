#pragma once

// The input messages a viewer sends a host, byte for byte, and the key and
// cursor names they speak: DOM key codes for keys, CSS cursor names for the
// pointer's shape.

#include <QByteArray>
#include <QList>
#include <QString>
#include <Qt>

#include <optional>

namespace protocol {

enum Modifier : uint8_t { Shift = 1, Control = 2, Alt = 4, Meta = 8 };
// A wheel message's flags. Notches come from a mouse wheel, 50 pixels each;
// without the flag the pixels come from a touchpad.
enum WheelFlag : uint8_t { WheelPixels = 1, WheelHasPosition = 2, WheelNotches = 4 };

// When the viewer's desktop says the input happened, in its own milliseconds
// (any clock, wrapping): the host measures how late input comes with it. It
// goes at a message's end, where a host before it reads nothing.
using Time = std::optional<uint32_t>;

// Positions are fractions of the remote display, 0 to 1 on each axis.
QByteArray pointerMove(double x, double y, uint8_t modifiers, uint32_t sequence, Time time = {});
// Buttons count as the DOM does: 0 left, 1 middle, 2 right, 3 back, 4 forward.
QByteArray pointerButton(bool down, int button, double x, double y, uint8_t modifiers, uint32_t sequence,
                         Time time = {});
// Deltas in pixels, positive scrolling down and right.
QByteArray wheel(double x, double y, float dx, float dy, uint8_t modifiers, bool notches = false, Time time = {});
QByteArray key(bool down, const QByteArray &code, uint8_t modifiers, bool repeat = false, Time time = {});

// One message as the host reads it.
struct InputEvent {
    enum class Type { Move, ButtonDown, ButtonUp, Wheel, KeyDown, KeyUp };
    Type type = Type::Move;
    double x = 0.5;
    double y = 0.5;
    bool hasPosition = true;
    // Which of the viewer's moves and clicks this is.
    uint32_t sequence = 0;
    int button = 0;
    float dx = 0;
    float dy = 0;
    bool notches = false;
    QByteArray code;
    bool repeat = false;
    Time time;
};
// Nothing for a message that is cut short or of a kind the host doesn't know.
std::optional<InputEvent> parse(const QByteArray &message);

// The DOM KeyboardEvent.code for a Linux evdev key code, or empty for a key
// the host has no use for; and back, 0 for a code it doesn't know.
QByteArray domCode(quint32 evdevCode);
quint32 evdevCode(const QByteArray &domCode);
// Every evdev key code the protocol has a name for.
QList<quint32> evdevCodes();
// The modifier a key code holds down, or 0.
uint8_t modifierFor(const QByteArray &code);
int domButton(Qt::MouseButton button);

// The pointer shape for a CSS cursor name the host sends.
Qt::CursorShape cursorShape(const QString &name);

} // namespace protocol
