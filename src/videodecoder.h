#pragma once

// Decodes the host's H.264 or H.265 frames as they arrive, on its own thread,
// with VA-API when the GPU has it and in software otherwise, and hands each
// picture to the window. A remote screen can't wait for a frame queue, so
// this links libavcodec directly rather than going through the ffmpeg tool:
// one frame in, one picture out, no buffering.

#include <QObject>
#include <QPointer>
#include <QSize>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "picture.h"
#include "videoreceiver.h"

class RemotePicture;
struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;

class VideoDecoder : public QObject {
    Q_OBJECT

public:
    struct Stats {
        uint64_t decoded = 0;
        uint64_t failed = 0;
        uint64_t dropped = 0;
        double decodeMs = 0;
        bool hardware = false;
        QSize size;
    };

    // An empty picture as the desktop's GPU leaves those it decodes, or none
    // when it doesn't decode both codecs a host sends. Opens the GPU to see.
    static PicturePointer gpuPicture();

    explicit VideoDecoder(QObject *parent = nullptr);
    ~VideoDecoder() override;

    // From any thread.
    void push(EncodedFrame &&frame);
    // What shows every new picture, on the GUI thread.
    void setScreen(RemotePicture *screen);
    // The newest picture, for a snapshot.
    PicturePointer lastPicture() const;
    Stats stats() const;
    // Drops what is queued and waits for the next keyframe, as a new session
    // starts.
    void reset();
    // Lets go of the codec and the last picture, and the GPU's memory with
    // them, until a new session starts.
    void rest();

signals:
    // The decoder couldn't make sense of a frame, so the pictures after it
    // would be garbage until a keyframe.
    void keyframeNeeded();
    void picture(const QSize &size);

private:
    void run();
    bool open(VideoCodec codec, bool hardware);
    void closeCodec();
    void present(AVFrame *frame);

    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<EncodedFrame> m_queue;
    bool m_stopping = false;
    bool m_reset = false;
    bool m_resting = false;

    // Decoder thread only.
    AVCodecContext *m_context = nullptr;
    AVBufferRef *m_device = nullptr;
    VideoCodec m_codec = VideoCodec::H264;
    bool m_hardwareFailed = false;
    bool m_waitForKeyframe = true;
    std::chrono::steady_clock::time_point m_askedForKeyframe;

    QPointer<RemotePicture> m_screen;
    PicturePointer m_latest;
    std::atomic<bool> m_posted{false};
    // Set until the first picture after a reset is announced.
    std::atomic<bool> m_announce{true};
    Stats m_stats;
};
