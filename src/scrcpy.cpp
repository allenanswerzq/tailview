#include "scrcpy.h"

#include <QHash>
#include <QtEndian>

#include <algorithm>
#include <cmath>

namespace scrcpy {

namespace {

// Before the first packet: a byte that says the socket works, the device's
// name and the codec.
constexpr qsizetype kNameSize = 64;
constexpr qsizetype kStreamHeader = 1 + kNameSize + 4;
constexpr qsizetype kPacketHeader = 12;
constexpr uint32_t kH264 = 0x68323634; // "h264"
constexpr uint64_t kSessionFlag = 1ull << 63;
constexpr uint64_t kConfigFlag = 1ull << 62;
constexpr uint64_t kKeyframeFlag = 1ull << 61;
constexpr uint64_t kPtsMask = kKeyframeFlag - 1;
// Far more than any frame: a length past it means the stream is out of step.
constexpr uint32_t kLargestPacket = 64u << 20;

enum MessageType : uint8_t {
    InjectKeycode = 0,
    InjectTouch = 2,
    InjectScroll = 3,
    BackOrScreenOn = 4,
    SetClipboard = 9,
    UhidCreate = 12,
    UhidInput = 13,
    ResetVideo = 17,
    ResizeDisplay = 21,
};

// What the server says itself.
enum DeviceMessageType : uint8_t {
    CopiedThere = 0,
    ClipboardSet = 1,
    KeyboardLights = 2,
};
// The longest of those.
constexpr qsizetype kLongestMessage = 1 << 18;

// Android's MotionEvent and KeyEvent numbers.
constexpr int kDown = 0;
constexpr int kUp = 1;
constexpr int kMove = 2;
constexpr int kKeyHome = 3;
constexpr int kKeyAppSwitch = 187;
constexpr int kKeyWakeUp = 224;
constexpr qint64 kFinger = -2;
constexpr qint64 kSecondFinger = -3;

// The DOM's numbers for the buttons.
enum Button { Left = 0, Middle = 1, Right = 2, Back = 3, Forward = 4 };

// A wheel's notch in the viewer's pixels, which Android counts as one.
constexpr double kNotchPixels = 50;
// The most the server takes at once, and what a 16-bit number spans.
constexpr double kMostNotches = 16;

constexpr quint16 kKeyboardId = 1;
constexpr int kKeysAtOnce = 6;
// Set in a report where more keys are down than it holds.
constexpr uint8_t kRollOver = 0x01;
constexpr uint8_t kFirstModifier = 0xe0;

// A keyboard as every computer knows one: eight modifiers, a spare byte and
// six keys. Its usages go to 0xff, past the usual 0x65, for the volume, media
// and Asian layouts' keys.
constexpr uint8_t kKeyboard[] = {
    0x05, 0x01,       // Usage page: generic desktop
    0x09, 0x06,       // Usage: keyboard
    0xa1, 0x01,       // Collection: application
    0x05, 0x07,       //   Usage page: keys
    0x19, 0xe0,       //   From left Control
    0x29, 0xe7,       //   to right Meta,
    0x15, 0x00,       //   each up
    0x25, 0x01,       //   or down:
    0x75, 0x01,       //   one bit,
    0x95, 0x08,       //   eight times
    0x81, 0x02,       //   Input: variable
    0x75, 0x08,       //   A byte
    0x95, 0x01,       //   to spare
    0x81, 0x01,       //   Input: constant
    0x19, 0x00,       //   Keys from none
    0x2a, 0xff, 0x00, //   to 0xff,
    0x15, 0x00,       //   numbered from 0
    0x26, 0xff, 0x00, //   to 0xff:
    0x75, 0x08,       //   a byte,
    0x95, 0x06,       //   six times
    0x81, 0x00,       //   Input: array
    0xc0,             // End
};

// Big-endian, as Java writes and reads.
template<typename Number>
void put(QByteArray &out, Number value) {
    char bytes[sizeof value];
    qToBigEndian(value, bytes);
    out.append(bytes, sizeof value);
}

template<typename Number>
Number get(const QByteArray &in, qsizetype offset) {
    return qFromBigEndian<Number>(in.constData() + offset);
}

void putPlace(QByteArray &out, const protocol::InputEvent &event, const QSize &video) {
    const auto along = [](double part, int size) { return qint32(std::clamp(int(part * size), 0, size - 1)); };
    put(out, along(event.x, video.width()));
    put(out, along(event.y, video.height()));
    // A place on a picture of another size, as while the device turns, is
    // dropped there.
    put(out, quint16(video.width()));
    put(out, quint16(video.height()));
}

QByteArray keyPress(int keycode, int action) {
    QByteArray out(1, char(InjectKeycode));
    put(out, uint8_t(action));
    put(out, qint32(keycode));
    put(out, qint32(0));
    put(out, qint32(0));
    return out;
}

QByteArray scroll(const protocol::InputEvent &event, const QSize &video) {
    const auto notches = [](double pixels) {
        const double part = std::clamp(pixels / kNotchPixels / kMostNotches, -1.0, 1.0);
        return qint16(std::clamp(std::lround(part * 32768), -32768l, 32767l));
    };
    QByteArray out(1, char(InjectScroll));
    putPlace(out, event, video);
    put(out, notches(event.dx));
    // Android counts up as more, and the viewer down.
    put(out, notches(-event.dy));
    put(out, qint32(0));
    return out;
}

} // namespace

QByteArray serverPath(quint32 id) {
    return "/data/local/tmp/tailview-" + QByteArray::number(id, 16).rightJustified(8, '0') + ".jar";
}

QByteArray socketName(quint32 id) {
    return "scrcpy_" + QByteArray::number(id, 16).rightJustified(8, '0');
}

QByteArray serverCommand(const ServerOptions &options) {
    QList<QByteArray> words{
        "CLASSPATH=" + serverPath(options.id),
        "app_process / com.genymobile.scrcpy.Server",
        kVersion,
        "scid=" + QByteArray::number(options.id, 16).rightJustified(8, '0'),
        "log_level=info",
        // This end connects, over adb; the device needs no way back here.
        "tunnel_forward=true",
        "audio=false",
        options.clipboard ? "clipboard_autosync=true" : "clipboard_autosync=false",
        // Watching counts as using it, or its screen would go dark.
        "keep_active=true",
    };
    if (options.fps > 0)
        words << "max_fps=" + QByteArray::number(options.fps);
    if (options.maxSize > 0)
        words << "max_size=" + QByteArray::number(options.maxSize);
    if (options.screen.isValid()) {
        // Android's sizes are in 160ths of an inch, one to a pixel at scale 1.
        words << "new_display=" + QByteArray::number(options.screen.pixels.width()) + "x"
                     + QByteArray::number(options.screen.pixels.height()) + "/"
                     + QByteArray::number(std::lround(160 * options.screen.scale));
        words << "flex_display=true"
              << "vd_name=Tailview"
              // Its apps go to the device's own screen when it closes.
              << "vd_destroy_content=false";
    }
    return words.join(' ');
}

void VideoReader::read(const QByteArray &data, int64_t nowUs) {
    if (m_failed)
        return;
    m_stats.bytes += uint64_t(data.size());
    m_buffer += data;
    qsizetype at = 0;
    if (!m_headerRead) {
        if (m_buffer.size() < kStreamHeader)
            return;
        // A number that is no codec says the device can't.
        if (get<quint32>(m_buffer, 1 + kNameSize) != kH264) {
            m_failed = true;
            return;
        }
        m_headerRead = true;
        at = kStreamHeader;
    }
    while (m_buffer.size() - at >= kPacketHeader) {
        const quint64 head = get<quint64>(m_buffer, at);
        const quint32 last = get<quint32>(m_buffer, at + 8);
        if (head & kSessionFlag) {
            at += kPacketHeader;
            if (onSize)
                onSize(QSize(int(head & 0xffffffff), int(last)));
            continue;
        }
        if (last > kLargestPacket) {
            m_failed = true;
            return;
        }
        if (m_buffer.size() - at < kPacketHeader + qsizetype(last))
            break;
        const auto *bytes = reinterpret_cast<const uint8_t *>(m_buffer.constData()) + at + kPacketHeader;
        at += kPacketHeader + qsizetype(last);
        ++m_stats.packets;
        if (head & kConfigFlag) {
            m_config.assign(bytes, bytes + last);
            continue;
        }
        EncodedFrame frame;
        frame.data = std::exchange(m_config, {});
        frame.data.insert(frame.data.end(), bytes, bytes + last);
        frame.keyframe = head & kKeyframeFlag;
        // From microseconds to the 90 kHz video counts in.
        frame.timestamp = uint32_t((head & kPtsMask) * 9 / 100);
        frame.codec = VideoCodec::H264;
        frame.receivedUs = nowUs;
        ++m_stats.frames;
        m_stats.keyframes += frame.keyframe;
        if (onFrame)
            onFrame(std::move(frame));
    }
    m_buffer.remove(0, at);
}

void DeviceReader::read(const QByteArray &data) {
    if (m_lost)
        return;
    m_buffer += data;
    qsizetype at = 0;
    while (at < m_buffer.size()) {
        const qsizetype left = m_buffer.size() - at;
        qsizetype size = 0;
        switch (m_buffer[at]) {
        case CopiedThere:
            size = left < 5 ? 0 : 5 + qsizetype(get<quint32>(m_buffer, at + 1));
            if (size > kLongestMessage) {
                m_lost = true;
                m_buffer.clear();
                return;
            }
            if (size > 5 && size <= left && onCopied)
                onCopied(m_buffer.mid(at + 5, size - 5));
            break;
        case ClipboardSet:
            size = 9;
            break;
        case KeyboardLights:
            size = left < 5 ? 0 : 5 + get<quint16>(m_buffer, at + 3);
            break;
        default:
            m_lost = true;
            m_buffer.clear();
            return;
        }
        if (size == 0 || size > left)
            break;
        at += size;
    }
    m_buffer.remove(0, at);
}

QByteArray Input::start() const {
    const QByteArray name = "Tailview";
    QByteArray out(1, char(UhidCreate));
    put(out, kKeyboardId);
    // No maker and no product.
    put(out, quint16(0));
    put(out, quint16(0));
    put(out, uint8_t(name.size()));
    out += name;
    put(out, quint16(sizeof kKeyboard));
    out.append(reinterpret_cast<const char *>(kKeyboard), sizeof kKeyboard);
    return out;
}

QByteArray Input::touch(int action, const protocol::InputEvent &event, const QSize &video) const {
    const auto finger = [&](qint64 id, const protocol::InputEvent &at) {
        QByteArray out(1, char(InjectTouch));
        put(out, uint8_t(action));
        put(out, id);
        putPlace(out, at, video);
        // Pressed all the way, or not at all.
        put(out, quint16(action == kUp ? 0 : 0xffff));
        put(out, qint32(0));
        put(out, qint32(0));
        return out;
    };
    QByteArray out = finger(kFinger, event);
    if (m_pinching) {
        protocol::InputEvent opposite = event;
        opposite.x = 1 - event.x;
        opposite.y = 1 - event.y;
        out += finger(kSecondFinger, opposite);
    }
    return out;
}

QByteArray Input::translate(const protocol::InputEvent &event, const QSize &video) {
    using Type = protocol::InputEvent::Type;
    if (event.type == Type::KeyDown || event.type == Type::KeyUp)
        return typed(event);
    if (video.isEmpty())
        return {};
    const bool down = event.type == Type::ButtonDown;
    switch (event.type) {
    case Type::Move:
        return m_touching ? touch(kMove, event, video) : QByteArray();
    case Type::Wheel:
        return scroll(event, video);
    case Type::ButtonDown:
    case Type::ButtonUp:
        switch (event.button) {
        case Left: {
            if (down == m_touching)
                return {};
            constexpr uint8_t kControls = 1 << 0 | 1 << 4;
            if (down)
                m_pinching = m_modifiers & kControls;
            m_touching = down;
            const QByteArray out = touch(down ? kDown : kUp, event, video);
            m_pinching = m_pinching && down;
            return out;
        }
        case Right:
        case Back: {
            QByteArray out(1, char(BackOrScreenOn));
            put(out, uint8_t(down ? kDown : kUp));
            return out;
        }
        case Middle:
            return keyPress(kKeyHome, down ? kDown : kUp);
        case Forward:
            return keyPress(kKeyAppSwitch, down ? kDown : kUp);
        }
        return {};
    default:
        return {};
    }
}

QByteArray Input::typed(const protocol::InputEvent &event) {
    const uint8_t usage = keyUsage(event.code);
    // Android repeats a held key itself.
    if (!usage || event.repeat)
        return {};
    const bool down = event.type == protocol::InputEvent::Type::KeyDown;
    if (usage >= kFirstModifier && usage < kFirstModifier + 8) {
        const uint8_t bit = uint8_t(1 << (usage - kFirstModifier));
        m_modifiers = down ? m_modifiers | bit : m_modifiers & ~bit;
    } else if (down) {
        if (!m_pressed.contains(usage))
            m_pressed << usage;
    } else {
        m_pressed.removeAll(usage);
    }
    QByteArray report(2 + kKeysAtOnce, '\0');
    report[0] = char(m_modifiers);
    for (int i = 0; i < kKeysAtOnce; ++i)
        if (m_pressed.size() > kKeysAtOnce)
            report[2 + i] = char(kRollOver);
        else if (i < m_pressed.size())
            report[2 + i] = char(m_pressed[i]);
    QByteArray out(1, char(UhidInput));
    put(out, kKeyboardId);
    put(out, quint16(report.size()));
    return out + report;
}

QByteArray wake() {
    return keyPress(kKeyWakeUp, kDown) + keyPress(kKeyWakeUp, kUp);
}

QByteArray resetVideo() {
    return QByteArray(1, char(ResetVideo));
}

QByteArray setClipboard(const QByteArray &text) {
    QByteArray out(1, char(SetClipboard));
    // It needn't say when it did, nor press Paste after.
    put(out, quint64(0));
    put(out, uint8_t(0));
    put(out, quint32(text.size()));
    return out + text;
}

QByteArray resizeDisplay(const QSize &size) {
    QByteArray out(1, char(ResizeDisplay));
    put(out, quint16(size.width()));
    put(out, quint16(size.height()));
    return out;
}

uint8_t keyUsage(const QByteArray &domCode) {
    // The USB HID usage tables' keyboard page.
    static const QHash<QByteArray, uint8_t> usages = [] {
        QHash<QByteArray, uint8_t> table;
        for (int i = 0; i < 26; ++i)
            table.insert("Key" + QByteArray(1, char('A' + i)), uint8_t(0x04 + i));
        for (int i = 0; i < 10; ++i) {
            table.insert("Digit" + QByteArray::number((i + 1) % 10), uint8_t(0x1e + i));
            table.insert("Numpad" + QByteArray::number((i + 1) % 10), uint8_t(0x59 + i));
        }
        for (int i = 0; i < 12; ++i) {
            table.insert("F" + QByteArray::number(1 + i), uint8_t(0x3a + i));
            table.insert("F" + QByteArray::number(13 + i), uint8_t(0x68 + i));
        }
        const std::pair<const char *, uint8_t> named[] = {
            {"Enter", 0x28}, {"Escape", 0x29}, {"Backspace", 0x2a}, {"Tab", 0x2b}, {"Space", 0x2c},
            {"Minus", 0x2d}, {"Equal", 0x2e}, {"BracketLeft", 0x2f}, {"BracketRight", 0x30}, {"Backslash", 0x31},
            {"Semicolon", 0x33}, {"Quote", 0x34}, {"Backquote", 0x35}, {"Comma", 0x36}, {"Period", 0x37},
            {"Slash", 0x38}, {"CapsLock", 0x39}, {"PrintScreen", 0x46}, {"ScrollLock", 0x47}, {"Pause", 0x48},
            {"Insert", 0x49}, {"Home", 0x4a}, {"PageUp", 0x4b}, {"Delete", 0x4c}, {"End", 0x4d},
            {"PageDown", 0x4e}, {"ArrowRight", 0x4f}, {"ArrowLeft", 0x50}, {"ArrowDown", 0x51}, {"ArrowUp", 0x52},
            {"NumLock", 0x53}, {"NumpadDivide", 0x54}, {"NumpadMultiply", 0x55}, {"NumpadSubtract", 0x56},
            {"NumpadAdd", 0x57}, {"NumpadEnter", 0x58}, {"NumpadDecimal", 0x63}, {"IntlBackslash", 0x64},
            {"ContextMenu", 0x65}, {"NumpadEqual", 0x67}, {"AudioVolumeMute", 0x7f}, {"AudioVolumeUp", 0x80},
            {"AudioVolumeDown", 0x81}, {"NumpadComma", 0x85}, {"IntlRo", 0x87}, {"KanaMode", 0x88},
            {"IntlYen", 0x89}, {"Convert", 0x8a}, {"NonConvert", 0x8b}, {"Lang1", 0x90}, {"Lang2", 0x91},
            {"ControlLeft", 0xe0}, {"ShiftLeft", 0xe1}, {"AltLeft", 0xe2}, {"MetaLeft", 0xe3},
            {"ControlRight", 0xe4}, {"ShiftRight", 0xe5}, {"AltRight", 0xe6}, {"MetaRight", 0xe7},
            // Linux's own places for these, which Android runs on.
            {"MediaPlayPause", 0xe8}, {"MediaStop", 0xe9}, {"MediaTrackPrevious", 0xea}, {"MediaTrackNext", 0xeb},
        };
        for (const auto &[code, usage] : named)
            table.insert(code, usage);
        return table;
    }();
    return usages.value(domCode);
}

} // namespace scrcpy
