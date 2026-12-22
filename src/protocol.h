#pragma once

// TailRemote's input messages, byte for byte as its browser viewer sends them
// (web/input-sender.js), and the key and cursor names it speaks: DOM key
// codes one way, CSS cursor names the other.

#include <QByteArray>
#include <QString>
#include <Qt>

namespace protocol {

enum Modifier : uint8_t { Shift = 1, Control = 2, Alt = 4, Meta = 8 };

// Positions are fractions of the remote display, 0 to 1 on each axis.
QByteArray pointerMove(double x, double y, uint8_t modifiers, uint32_t sequence);
// Buttons count as the DOM does: 0 left, 1 middle, 2 right, 3 back, 4 forward.
QByteArray pointerButton(bool down, int button, double x, double y, uint8_t modifiers, uint32_t sequence);
// Deltas in pixels, positive scrolling down and right.
QByteArray wheel(double x, double y, float dx, float dy, uint8_t modifiers);
QByteArray key(bool down, const QByteArray &code, uint8_t modifiers, bool repeat = false);

// The DOM KeyboardEvent.code for a Linux evdev key code, or empty for a key
// the host has no use for.
QByteArray domCode(quint32 evdevCode);
// The modifier a key code holds down, or 0.
uint8_t modifierFor(const QByteArray &code);
int domButton(Qt::MouseButton button);

// The pointer shape for a CSS cursor name the host sends.
Qt::CursorShape cursorShape(const QString &name);

} // namespace protocol
