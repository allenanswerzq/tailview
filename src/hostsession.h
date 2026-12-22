#pragma once

// One viewer watching one display: the WebRTC answer to its offer, its video
// sent from a VideoSource, and its keys and pointer handed to an InputSink.
// It ends when the viewer says goodbye, when the connection is gone for good,
// or when the screen can't be copied any more.

#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "hostparts.h"
#include "screenspec.h"

namespace rtc {
class DataChannel;
class PeerConnection;
class Track;
} // namespace rtc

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

signals:
    void ended(const QString &why);
    // The viewer's window changed: it wants its screen this size.
    void screenWanted(const ScreenSpec &spec);

private:
    void gathered();
    void connectionState(int state);
    void channelArrived(const std::shared_ptr<rtc::DataChannel> &channel);
    void textArrived(const QString &text);
    void videoOpened();
    void sourceFailed(const QString &why);
    void sendText(const QString &text);

    QString m_id;
    QString m_clientId;
    StreamRequest m_request;
    QString m_screen;
    std::unique_ptr<VideoSource> m_source;
    std::unique_ptr<InputSink> m_input;
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::Track> m_video;
    std::shared_ptr<rtc::DataChannel> m_inputChannel;
    std::vector<std::shared_ptr<rtc::DataChannel>> m_channels;
    Answered m_answered;
    QTimer m_gatherLimit;
    QTimer m_connectLimit;
    QTimer m_dropLimit;
    bool m_started = false;
    bool m_ended = false;
    // Whether this session still wants the calls its network thread posts.
    std::shared_ptr<std::atomic<bool>> m_alive;
};
