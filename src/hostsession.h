#pragma once

// One viewer watching one display: the WebRTC answer to its offer, its video
// sent from a VideoSource, and its keys and pointer handed to an InputSink.
// It ends when the viewer says goodbye, when the connection is gone for good,
// or when the screen can't be copied any more.

#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "hostparts.h"
#include "inputpacer.h"
#include "screenspec.h"

namespace rtc {
class DataChannel;
class PeerConnection;
class Track;
} // namespace rtc

class ClipboardChannel;
class ClipboardShare;

// "H265" and "H264", for each codec the offer's video can take, in its order.
QStringList offeredCodecs(const QString &sdp);
// The codec to send: the one the viewer insists on, else the one it would
// like, else the best one both sides have; empty when there is none.
QString chooseCodec(const QStringList &offered, const QStringList &supported, const QString &codec,
                    const QString &preferred);

class HostSession : public QObject {
    Q_OBJECT

public:
    // Wi-Fi blinks; a viewer gone this long is gone.
    static constexpr int kDropLimitMs = 8000;
    // How often the viewer hears from the host, said in each beat, so it can
    // tell a connection that stalled from a screen that holds still.
    static constexpr int kBeatMs = 500;
    // How often the log hears how the session goes.
    static constexpr int kSummaryMs = 10000;

    HostSession(const QString &id, const QString &clientId, const StreamRequest &request,
                std::unique_ptr<VideoSource> source, std::unique_ptr<InputSink> input, QObject *parent = nullptr);
    ~HostSession() override;

    using Answered = std::function<void(const QString &sdp, const QString &error)>;
    // Answers the viewer's offer, once the answer has every address in it;
    // done runs on this thread. The connection only uses local, the address
    // the viewer reached this host on.
    void answer(const QString &offer, const QHostAddress &local, Answered done);
    // Ends the session for good; ended follows, unless it ended before.
    void end(const QString &why = {});

    QString id() const { return m_id; }
    QString clientId() const { return m_clientId; }
    QString display() const { return m_request.display; }
    VideoCodec codec() const { return m_request.codec; }
    bool hasEnded() const { return m_ended; }

    // The screen made for this viewer, which goes when the session does
    // unless something takes it first; empty when it watches a real one.
    QString screen() const { return m_screen; }
    void setScreen(const QString &display) { m_screen = display; }
    QString takeScreen() { return std::exchange(m_screen, {}); }
    // Tells the viewer its screen has the size it asked for (screenWanted),
    // or why not.
    void screenApplied(const ScreenSpec &spec, const QString &error);
    // Where the desktop has its pointer, and this viewer's screen: tells the
    // viewer when the desktop moved it, so the viewer's own pointer goes
    // along. False when the viewer moved it too lately to say.
    bool pointerSeen(const QPointF &pointer, const QRectF &screen);
    // Whether a window on this viewer's screen has the desktop's keys, for the
    // beats; nothing when that can't be told.
    void setKeysHere(std::optional<bool> here) { m_keysHere = here; }
    // Keeps the viewer's input until goOn(), or a moment, while the desktop
    // gives its screen the keys.
    void waitForKeys();
    void goOn();
    // Whether this host has sound to send, and whether the viewer wants it.
    // Before answer().
    void offerSound(bool has, bool wanted) {
        m_hasSound = has;
        m_soundWanted = wanted;
    }
    bool hearsSound() const;
    // Sends it a packet of the sound, from any thread, for as long as the
    // session is there.
    using SendSound = std::function<void(const std::vector<uint8_t> &payload, uint32_t timestamp)>;
    SendSound soundSender() const;
    // This computer's clipboard, where it shares it. Before answer(); it has to
    // outlive the session.
    void shareClipboard(ClipboardShare *share) { m_share = share; }
    // The computer that watches, by its address.
    QString peer() const { return m_peer; }
    void setPeer(const QString &peer) { m_peer = peer; }
    // Where the beats learn whether the session is locked and the screen asleep.
    void setDesktopState(std::function<DesktopState(const QString &display)> state) {
        m_desktopState = std::move(state);
    }
    // The session's first eight characters, which the viewer's log uses too.
    QString tag() const { return m_id.left(8); }

signals:
    void ended(const QString &why);
    // The viewer's window changed: it wants its screen this size.
    void screenWanted(const ScreenSpec &spec);
    // The viewer pressed a key, which may move the desktop's pointer.
    void keyPressed();
    // The viewer's window has its own desktop's keys.
    void keysWanted();
    // hearsSound() may have changed.
    void soundChanged();
    // Input comes next, a key going down or anything else: the last chance to
    // give this viewer's screen the keys first.
    void inputComes(bool key);

private:
    // Pictures sent, counted on the source's thread.
    struct Sent {
        std::atomic<uint64_t> frames{0};
        std::atomic<uint64_t> keyframes{0};
        std::atomic<uint64_t> bytes{0};
        std::atomic<int64_t> lastUs{0};
        // When a resize was done, until the first picture after it.
        std::atomic<int64_t> resizedUs{0};
        // Packets of sound.
        std::atomic<uint64_t> sound{0};
    };

    void gathered();
    void connectionState(int state);
    void channelArrived(const std::shared_ptr<rtc::DataChannel> &channel);
    void textArrived(const QString &text);
    void openClipboard(const std::shared_ptr<rtc::DataChannel> &channel);
    void inputArrived(const protocol::InputEvent &event, int64_t arrivedUs);
    void hand(const protocol::InputEvent &event, int64_t arrivedUs);
    void videoOpened();
    void sourceFailed(const QString &why);
    void sendText(const QString &text);
    void beat();
    void summarize();
    void say(const QString &line) const;

    QString m_id;
    QString m_clientId;
    QString m_peer;
    StreamRequest m_request;
    QString m_screen;
    std::unique_ptr<VideoSource> m_source;
    std::unique_ptr<PacedInput> m_input;
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::Track> m_video;
    std::shared_ptr<rtc::Track> m_sound;
    std::shared_ptr<rtc::DataChannel> m_inputChannel;
    std::vector<std::shared_ptr<rtc::DataChannel>> m_channels;
    ClipboardShare *m_share = nullptr;
    ClipboardChannel *m_clipboard = nullptr;
    Answered m_answered;
    QTimer m_gatherLimit;
    QTimer m_connectLimit;
    QTimer m_dropLimit;
    QTimer m_beat;
    QTimer m_summary;
    QElapsedTimer m_clock;
    std::shared_ptr<Sent> m_sent;
    std::function<DesktopState(const QString &)> m_desktopState;
    std::optional<bool> m_keysHere;
    // Input that waits for the screen to have the keys, with when it came.
    QList<std::pair<protocol::InputEvent, int64_t>> m_waiting;
    QTimer m_waitLimit;
    qint64 m_beatSeq = 0;
    qint64 m_lastBeatMs = -1;
    qint64 m_lastPingMs = -1;
    // This viewer's screen on the desktop's layout, as it was last seen.
    QRectF m_area;
    // Where the viewer was last told the desktop's pointer is, and where its
    // own was then.
    std::optional<std::pair<QPointF, QPointF>> m_told;
    int m_pointerTold = 0;
    int m_pings = 0;
    int m_keyframeAsks = 0;
    bool m_resizing = false;
    qint64 m_resizeSinceMs = -1;
    qint64 m_lastSummaryMs = 0;
    uint64_t m_summaryFrames = 0;
    uint64_t m_summaryKeyframes = 0;
    uint64_t m_summaryBytes = 0;
    uint64_t m_summarySound = 0;
    bool m_hasSound = false;
    bool m_soundWanted = false;
    bool m_started = false;
    bool m_ended = false;
    // Whether this session still wants the calls its network thread posts.
    std::shared_ptr<std::atomic<bool>> m_alive;
};
