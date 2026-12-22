#pragma once

// One WebRTC session with a TailRemote host, as its browser viewer would
// open it: receive-only video (and audio, when asked), an ordered "input"
// channel, and an unordered "mouse" channel for pointer moves. The video's
// RTP goes through this viewer's own VideoReceiver rather than a browser's.

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "transportfeedback.h"
#include "videoreceiver.h"

namespace rtc {
class DataChannel;
class PeerConnection;
class Track;
struct Message;
} // namespace rtc

// What the host's answer settled on.
struct Negotiated {
    bool ok = false;
    VideoCodec codec = VideoCodec::H264;
    int videoPayloadType = -1;
    int rtxPayloadType = -1;
    int audioPayloadType = -1;
    int transportCcId = 0;
};
Negotiated readAnswer(const QString &sdp);

enum class CodecChoice { Auto, H264, H265 };

class RtcSession : public QObject {
    Q_OBJECT

public:
    enum class State { New, Connecting, Connected, Disconnected, Failed, Closed };
    Q_ENUM(State)

    struct Stats {
        VideoReceiver::Stats video;
        uint64_t audioPackets = 0;
        int roundTripMs = -1;
    };

    explicit RtcSession(QObject *parent = nullptr);
    ~RtcSession() override;

    // The offer to post to the host, or empty when WebRTC can't start.
    QString createOffer(CodecChoice codec, bool audio, QString *error);
    bool acceptAnswer(const QString &sdp, QString *error);
    void close();

    bool sendInput(const QByteArray &message);
    // A pointer move with no button held: the unordered channel, when it is
    // open and idle, so a late move never holds up a newer one.
    bool sendHover(const QByteArray &message);
    bool sendText(const QString &text);
    void requestKeyframe();

    Negotiated negotiated() const;
    Stats stats() const;

    // Both run on the network thread, and must return quickly.
    std::function<void(EncodedFrame &&)> onFrame;
    std::function<void(const uint8_t *data, size_t size, uint16_t sequence, uint32_t timestamp)> onAudio;

signals:
    void stateChanged(RtcSession::State state);
    void inputOpened();
    void hostMessage(const QByteArray &data, bool text);

private:
    class Handler;
    friend class Handler;

    void incoming(std::vector<std::shared_ptr<rtc::Message>> &messages,
                  const std::function<void(std::shared_ptr<rtc::Message>)> &send);
    void sendRtcp(std::vector<uint8_t> &&packet);
    void tick();
    // Runs on the GUI thread unless the session closed meanwhile.
    void post(std::function<void()> call);

    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::Track> m_video;
    std::shared_ptr<rtc::Track> m_audio;
    std::shared_ptr<rtc::DataChannel> m_input;
    std::shared_ptr<rtc::DataChannel> m_mouse;

    // Guards everything the network thread and the timer share.
    mutable std::mutex m_mutex;
    Negotiated m_negotiated;
    std::unique_ptr<VideoReceiver> m_receiver;
    TransportFeedback m_feedback;
    std::function<void(std::shared_ptr<rtc::Message>)> m_send;
    uint32_t m_localSsrc = 0;
    uint64_t m_audioPackets = 0;
    int m_roundTripMs = -1;

    std::thread m_timer;
    std::condition_variable m_wake;
    bool m_stopping = false;
    std::shared_ptr<std::atomic<bool>> m_alive;
};
