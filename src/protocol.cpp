#include "protocol.h"

#include <QHash>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace protocol {

namespace {

uint16_t position(double value) {
    if (!std::isfinite(value))
        value = 0.5;
    return uint16_t(std::lround(std::clamp(value, 0.0, 1.0) * 65535.0));
}

void putU16(QByteArray &out, int offset, uint16_t value) {
    qToLittleEndian(value, reinterpret_cast<uchar *>(out.data() + offset));
}

void putU32(QByteArray &out, int offset, uint32_t value) {
    qToLittleEndian(value, reinterpret_cast<uchar *>(out.data() + offset));
}

void putF32(QByteArray &out, int offset, float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    putU32(out, offset, bits);
}

double readPosition(const QByteArray &in, int offset) {
    return qFromLittleEndian<uint16_t>(reinterpret_cast<const uchar *>(in.constData() + offset)) / 65535.0;
}

// Nothing for a message that ends before it.
uint32_t readU32(const QByteArray &in, int offset) {
    if (in.size() < offset + 4)
        return 0;
    return qFromLittleEndian<uint32_t>(reinterpret_cast<const uchar *>(in.constData() + offset));
}

float readF32(const QByteArray &in, int offset) {
    const uint32_t bits = qFromLittleEndian<uint32_t>(reinterpret_cast<const uchar *>(in.constData() + offset));
    float value;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

QByteArray withTime(QByteArray out, Time time) {
    if (!time)
        return out;
    const int at = int(out.size());
    out.resize(at + 4);
    putU32(out, at, *time);
    return out;
}

// The time at offset, where the message has one.
Time readTime(const QByteArray &in, int offset) {
    if (in.size() < offset + 4)
        return std::nullopt;
    return qFromLittleEndian<uint32_t>(reinterpret_cast<const uchar *>(in.constData() + offset));
}

const QHash<quint32, QByteArray> &evdevToDom() {
    // Linux key codes and the names browsers give the same keys (KeyboardEvent.code),
    // so a key leaves one keyboard and lands on the other as the same key.
    static const QHash<quint32, QByteArray> codes = [] {
        QHash<quint32, QByteArray> table;
        const int letters[26] = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
                                 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
        for (int i = 0; i < 26; ++i)
            table.insert(quint32(letters[i]), "Key" + QByteArray(1, char('A' + i)));
        for (int i = 1; i <= 9; ++i)
            table.insert(quint32(1 + i), "Digit" + QByteArray::number(i));
        table.insert(11, "Digit0");
        const int numpad[10] = {82, 79, 80, 81, 75, 76, 77, 71, 72, 73};
        for (int i = 0; i < 10; ++i)
            table.insert(quint32(numpad[i]), "Numpad" + QByteArray::number(i));
        const int functions[24] = {59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
                                   183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194};
        for (int i = 0; i < 24; ++i)
            table.insert(quint32(functions[i]), "F" + QByteArray::number(i + 1));
        const std::pair<quint32, const char *> named[] = {
            {1, "Escape"}, {12, "Minus"}, {13, "Equal"}, {14, "Backspace"}, {15, "Tab"},
            {26, "BracketLeft"}, {27, "BracketRight"}, {28, "Enter"}, {29, "ControlLeft"},
            {39, "Semicolon"}, {40, "Quote"}, {41, "Backquote"}, {42, "ShiftLeft"}, {43, "Backslash"},
            {51, "Comma"}, {52, "Period"}, {53, "Slash"}, {54, "ShiftRight"}, {55, "NumpadMultiply"},
            {56, "AltLeft"}, {57, "Space"}, {58, "CapsLock"}, {69, "NumLock"}, {70, "ScrollLock"},
            {74, "NumpadSubtract"}, {78, "NumpadAdd"}, {83, "NumpadDecimal"}, {86, "IntlBackslash"},
            {89, "IntlRo"}, {92, "Convert"}, {93, "KanaMode"}, {94, "NonConvert"}, {96, "NumpadEnter"},
            {97, "ControlRight"}, {98, "NumpadDivide"}, {99, "PrintScreen"}, {100, "AltRight"},
            {102, "Home"}, {103, "ArrowUp"}, {104, "PageUp"}, {105, "ArrowLeft"}, {106, "ArrowRight"},
            {107, "End"}, {108, "ArrowDown"}, {109, "PageDown"}, {110, "Insert"}, {111, "Delete"},
            {113, "AudioVolumeMute"}, {114, "AudioVolumeDown"}, {115, "AudioVolumeUp"},
            {117, "NumpadEqual"}, {119, "Pause"}, {121, "NumpadComma"}, {122, "Lang1"}, {123, "Lang2"},
            {124, "IntlYen"}, {125, "MetaLeft"}, {126, "MetaRight"}, {127, "ContextMenu"},
            {163, "MediaTrackNext"}, {164, "MediaPlayPause"}, {165, "MediaTrackPrevious"}, {166, "MediaStop"},
        };
        for (const auto &[code, name] : named)
            table.insert(code, name);
        return table;
    }();
    return codes;
}

} // namespace

QByteArray pointerMove(double x, double y, uint8_t modifiers, uint32_t sequence, Time time) {
    QByteArray out(10, '\0');
    out[0] = char(0x01);
    out[1] = char(modifiers);
    putU16(out, 2, position(x));
    putU16(out, 4, position(y));
    putU32(out, 6, sequence);
    return withTime(out, time);
}

QByteArray pointerButton(bool down, int button, double x, double y, uint8_t modifiers, uint32_t sequence, Time time) {
    QByteArray out(11, '\0');
    out[0] = char(down ? 0x02 : 0x03);
    out[1] = char(modifiers);
    out[2] = char(button);
    putU16(out, 3, position(x));
    putU16(out, 5, position(y));
    putU32(out, 7, sequence);
    return withTime(out, time);
}

QByteArray wheel(double x, double y, float dx, float dy, uint8_t modifiers, bool notches, Time time) {
    QByteArray out(15, '\0');
    out[0] = char(0x04);
    out[1] = char(modifiers);
    out[2] = char(WheelPixels | WheelHasPosition | (notches ? WheelNotches : 0));
    putU16(out, 3, position(x));
    putU16(out, 5, position(y));
    putF32(out, 7, dx);
    putF32(out, 11, dy);
    return withTime(out, time);
}

QByteArray key(bool down, const QByteArray &code, uint8_t modifiers, bool repeat, Time time) {
    const QByteArray name = code.left(255);
    QByteArray out(4, '\0');
    out[0] = char(down ? 0x05 : 0x06);
    out[1] = char(modifiers);
    out[2] = char(repeat ? 1 : 0);
    out[3] = char(name.size());
    return withTime(out + name, time);
}

std::optional<InputEvent> parse(const QByteArray &message) {
    if (message.isEmpty())
        return std::nullopt;
    InputEvent event;
    const uint8_t type = uint8_t(message[0]);
    switch (type) {
    case 0x01:
        if (message.size() < 6)
            return std::nullopt;
        event.type = InputEvent::Type::Move;
        event.x = readPosition(message, 2);
        event.y = readPosition(message, 4);
        event.sequence = readU32(message, 6);
        event.time = readTime(message, 10);
        return event;
    case 0x02:
    case 0x03:
        if (message.size() < 7)
            return std::nullopt;
        event.type = type == 0x02 ? InputEvent::Type::ButtonDown : InputEvent::Type::ButtonUp;
        event.button = uint8_t(message[2]);
        event.x = readPosition(message, 3);
        event.y = readPosition(message, 5);
        event.sequence = readU32(message, 7);
        event.time = readTime(message, 11);
        return event;
    case 0x04: {
        if (message.size() < 15)
            return std::nullopt;
        const uint8_t flags = uint8_t(message[2]);
        event.type = InputEvent::Type::Wheel;
        event.hasPosition = flags & WheelHasPosition;
        event.notches = flags & WheelNotches;
        event.x = readPosition(message, 3);
        event.y = readPosition(message, 5);
        event.dx = readF32(message, 7);
        event.dy = readF32(message, 11);
        if (!std::isfinite(event.dx) || !std::isfinite(event.dy))
            return std::nullopt;
        event.time = readTime(message, 15);
        return event;
    }
    case 0x05:
    case 0x06: {
        if (message.size() < 4)
            return std::nullopt;
        const int length = uint8_t(message[3]);
        if (message.size() < 4 + length)
            return std::nullopt;
        event.type = type == 0x05 ? InputEvent::Type::KeyDown : InputEvent::Type::KeyUp;
        event.repeat = message[2] != 0;
        event.code = message.mid(4, length);
        event.time = readTime(message, 4 + length);
        return event;
    }
    default:
        return std::nullopt;
    }
}

QByteArray domCode(quint32 evdev) {
    return evdevToDom().value(evdev);
}

QList<quint32> evdevCodes() {
    return evdevToDom().keys();
}

quint32 evdevCode(const QByteArray &code) {
    static const QHash<QByteArray, quint32> codes = [] {
        QHash<QByteArray, quint32> table;
        const QHash<quint32, QByteArray> &forward = evdevToDom();
        for (auto it = forward.begin(); it != forward.end(); ++it)
            table.insert(it.value(), it.key());
        return table;
    }();
    return codes.value(code);
}

uint8_t modifierFor(const QByteArray &code) {
    if (code == "ShiftLeft" || code == "ShiftRight")
        return Shift;
    if (code == "ControlLeft" || code == "ControlRight")
        return Control;
    if (code == "AltLeft" || code == "AltRight")
        return Alt;
    if (code == "MetaLeft" || code == "MetaRight")
        return Meta;
    return 0;
}

int domButton(Qt::MouseButton button) {
    switch (button) {
    case Qt::LeftButton: return 0;
    case Qt::MiddleButton: return 1;
    case Qt::RightButton: return 2;
    case Qt::BackButton: return 3;
    case Qt::ForwardButton: return 4;
    default: return -1;
    }
}

Qt::CursorShape cursorShape(const QString &name) {
    static const QHash<QString, Qt::CursorShape> shapes = {
        {"pointer", Qt::PointingHandCursor}, {"text", Qt::IBeamCursor}, {"vertical-text", Qt::IBeamCursor},
        {"wait", Qt::WaitCursor}, {"progress", Qt::BusyCursor}, {"crosshair", Qt::CrossCursor},
        {"cell", Qt::CrossCursor}, {"move", Qt::SizeAllCursor}, {"all-scroll", Qt::SizeAllCursor},
        {"grab", Qt::OpenHandCursor}, {"grabbing", Qt::ClosedHandCursor}, {"not-allowed", Qt::ForbiddenCursor},
        {"no-drop", Qt::ForbiddenCursor}, {"help", Qt::WhatsThisCursor}, {"copy", Qt::DragCopyCursor},
        {"alias", Qt::DragLinkCursor}, {"none", Qt::BlankCursor},
        {"ew-resize", Qt::SizeHorCursor}, {"col-resize", Qt::SizeHorCursor}, {"e-resize", Qt::SizeHorCursor},
        {"w-resize", Qt::SizeHorCursor}, {"ns-resize", Qt::SizeVerCursor}, {"row-resize", Qt::SizeVerCursor},
        {"n-resize", Qt::SizeVerCursor}, {"s-resize", Qt::SizeVerCursor}, {"nwse-resize", Qt::SizeFDiagCursor},
        {"nw-resize", Qt::SizeFDiagCursor}, {"se-resize", Qt::SizeFDiagCursor}, {"nesw-resize", Qt::SizeBDiagCursor},
        {"ne-resize", Qt::SizeBDiagCursor}, {"sw-resize", Qt::SizeBDiagCursor},
    };
    return shapes.value(name, Qt::ArrowCursor);
}

} // namespace protocol
