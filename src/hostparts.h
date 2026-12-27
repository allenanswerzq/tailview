#pragma once

// What a host is made of, as its server sees it: the displays it offers,
// where a viewer's video comes from, and where its keys and pointer go. The
// real ones copy and type on this desktop (ScreenSource, Desktop); the tests
// put in their own.

#include <QSize>
#include <QString>

#include <cstdint>
#include <functional>
#include <vector>

#include "protocol.h"
#include "videoreceiver.h"

struct DisplayInfo {
    // The connector, like eDP-1, which a viewer asks for.
    QString id;
    // What the monitor calls itself.
    QString name;
    int pixelWidth = 0;
    int pixelHeight = 0;
    double refreshRate = 0;
    bool primary = false;
};

struct StreamRequest {
    QString display;
    VideoCodec codec = VideoCodec::H265;
    int fps = 60;
    // The largest picture the viewer can show; the display's own size when empty.
    QSize maxSize;
};

// Encoded video, one access unit (Annex B) per picture.
class VideoSource {
public:
    struct Sink {
        // Both run on the source's own thread.
        std::function<void(const uint8_t *data, size_t size, bool keyframe)> frame;
        std::function<void(const QString &why)> failed;
    };
    virtual ~VideoSource() = default;
    // The first picture is a keyframe.
    virtual bool start(Sink sink, QString *error) = 0;
    // From any thread.
    virtual void requestKeyframe() = 0;
    // Waits for the source's thread to end; no sink call comes after it.
    virtual void stop() = 0;
};

// What the computer plays, for the viewers. While it is there the desktop's
// sound goes to them, and not to the computer's own speakers.
class SoundSource {
public:
    struct Sink {
        // Both run on the source's own thread. A packet is as SoundEncoder
        // makes it.
        std::function<void(const std::vector<uint8_t> &payload, uint32_t timestamp)> packet;
        std::function<void(const QString &why)> failed;
    };
    virtual ~SoundSource() = default;
    virtual bool start(Sink sink, QString *error) = 0;
    // Waits for the source's thread to end; no sink call comes after it.
    virtual void stop() = 0;
};

// Where a viewer's keys and pointer go, on the main thread.
class InputSink {
public:
    virtual ~InputSink() = default;
    virtual void handle(const protocol::InputEvent &event) = 0;
    // Lets go of every key and button still held down.
    virtual void releaseAll() = 0;
    // How many keys the desktop wouldn't take since the last call.
    virtual int takeFailures() { return 0; }
};

// What the desktop is doing to a display, as far as the host can tell: -1
// where it can't, else 0 or 1.
struct DesktopState {
    int locked = -1;
    int screenOn = -1;
};
