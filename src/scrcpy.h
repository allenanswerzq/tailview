#pragma once

// What scrcpy's server on an Android device says and takes, byte for byte:
// the arguments it starts with, its video stream turned back into whole
// frames, and the viewer's input as the messages it does for it. The server
// is the unchanged one of the scrcpy release named by kVersion, which refuses
// a client of any other.

#include <QByteArray>
#include <QList>
#include <QSize>
#include <QString>

#include <cstdint>
#include <functional>

#include "protocol.h"
#include "screenspec.h"
#include "videoreceiver.h"

namespace scrcpy {

inline constexpr char kVersion[] = SCRCPY_VERSION;

struct ServerOptions {
    // Tells this run from any other on the device: under 2^31.
    quint32 id = 0;
    int fps = 0;
    // The most pixels on the picture's longer side, or 0 for all it has.
    int maxSize = 0;
    // A display of its own in this shape, when valid.
    ScreenSpec screen;
    // Whether it says what is copied there.
    bool clipboard = false;
};

// Where the server's file goes on the device, which it deletes itself.
QByteArray serverPath(quint32 id);
// The abstract socket it listens on.
QByteArray socketName(quint32 id);
// The command that runs it there.
QByteArray serverCommand(const ServerOptions &options);

// The video socket's bytes, in pieces of any size.
class VideoReader {
public:
    void read(const QByteArray &data, int64_t nowUs);

    std::function<void(EncodedFrame &&)> onFrame;
    // The pictures from here on are this big.
    std::function<void(const QSize &)> onSize;

    // The device's encoder gave up, or this isn't its stream.
    bool failed() const { return m_failed; }
    const VideoReceiver::Stats &stats() const { return m_stats; }

private:
    QByteArray m_buffer;
    bool m_headerRead = false;
    bool m_failed = false;
    // The decoder's setup, which the server sends as a packet of its own.
    std::vector<uint8_t> m_config;
    VideoReceiver::Stats m_stats;
};

// What the server says on the control socket, in pieces of any size.
class DeviceReader {
public:
    void read(const QByteArray &data);

    // Text was copied there.
    std::function<void(const QByteArray &text)> onCopied;

private:
    QByteArray m_buffer;
    // It said something this doesn't know, and where that ends neither.
    bool m_lost = false;
};

// Turns the viewer's input into the server's. The left button is a finger,
// the right one goes back, the middle one goes home and the forward one shows
// the apps in use; a wheel scrolls. With Control held the finger has a second
// one opposite it, to zoom. Keys come from a keyboard this plugs into the
// device, so its own layouts and input methods apply.
class Input {
public:
    // To send first: plugs the keyboard in.
    QByteArray start() const;
    // Empty when there's nothing to say. video is how big the pictures are.
    QByteArray translate(const protocol::InputEvent &event, const QSize &video);

private:
    QByteArray touch(int action, const protocol::InputEvent &event, const QSize &video) const;
    QByteArray typed(const protocol::InputEvent &event);

    bool m_touching = false;
    bool m_pinching = false;
    uint8_t m_modifiers = 0;
    QList<uint8_t> m_pressed;
};

// Wakes the device's screen.
QByteArray wake();
// Has the encoder start over, with a keyframe.
QByteArray resetVideo();
// Has the display made for the viewer take this shape.
QByteArray resizeDisplay(const QSize &size);

// Puts text on the clipboard there, which may be this long.
inline constexpr qsizetype kLongestText = (1 << 18) - 14;
QByteArray setClipboard(const QByteArray &text);

// The usage of a key on a USB keyboard for its DOM code, 0 for one it hasn't.
uint8_t keyUsage(const QByteArray &domCode);

} // namespace scrcpy
