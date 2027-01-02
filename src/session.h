#pragma once

// Watching one screen, however its pictures come: a computer's over WebRTC
// (Connection) or an Android device's over adb (PhoneSession). This is what
// the two share: how far the session got, starting over when it drops or no
// picture comes, how the link is doing, and what the log hears of it.

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QSize>
#include <QTimer>
#include <QUrl>

#include <utility>

#include "linkwatch.h"
#include "rtcsession.h"
#include "screenspec.h"
#include "videoreceiver.h"

class ClipboardShare;
class VideoDecoder;

class Session : public QObject {
    Q_OBJECT

public:
    enum class State { Idle, Starting, Streaming, Reconnecting };
    Q_ENUM(State)

    struct Options {
        // A display of the host's, or, when screen is valid, a screen the
        // host makes for this viewer in that shape.
        QString display;
        ScreenSpec screen;
        CodecChoice codec = CodecChoice::Auto;
        bool hostHasH265 = true;
        int fps = 60;
        QSize maxSize;
    };
    struct Stats {
        VideoReceiver::Stats video;
        SoundReceiver::Stats sound;
        int roundTripMs = -1;
    };

    explicit Session(VideoDecoder *decoder, QObject *parent = nullptr);

    void start(const QUrl &host, const Options &options);
    // Ends the session and tells the host, so the display is free at once.
    void stop();

    State state() const { return m_state; }
    virtual QString codecName() const = 0;
    virtual Stats stats() const = 0;
    // How the link is doing while the picture comes; Fine before and after.
    LinkWatch::Status link() const;
    // How long no word came from the host, while stalled.
    int stalledSeconds() const;
    const LinkWatch &watch() const { return m_watch; }
    // Keyframes asked for since the last call.
    int takeKeyframeAsks() { return std::exchange(m_keyframeAsks, 0); }
    // What the log calls this session.
    virtual QString tag() const = 0;
    void say(const QString &line) const;

    // The viewer's input, as protocol.h has it.
    virtual bool sendInput(const QByteArray &message) = 0;
    // A pointer move with no button held, which may be lost.
    virtual bool sendHover(const QByteArray &message) = 0;
    // The viewer's window changed: the screen made for it follows.
    void fitScreen(const ScreenSpec &screen);
    // The viewer's window has its desktop's keys: what is typed now is for the
    // screen it shows, whichever screen there had the keys before.
    virtual void sendKeysHere() {}
    // Whether the host has sound to send at all, and whether it plays here
    // while it does, or there.
    virtual bool hasSound() const { return false; }
    virtual bool soundHere() const { return false; }
    virtual void setSoundHere(bool) {}
    // What is copied here or there can be pasted on both, while it lasts.
    // Before start(); it has to outlive the session.
    void shareClipboard(ClipboardShare *share) { m_share = share; }
    // Whether the viewer's window is the active one, as LinkWatch::setTyping says.
    virtual void setTyping(bool typing);

signals:
    void stateChanged();
    void cursorShapeChanged(const QString &name);
    void cursorEmbeddedChanged(bool embedded);
    // The host's desktop moved its pointer to this place on the picture,
    // after this viewer's move or click numbered after.
    void pointerMoved(double x, double y, quint32 after);
    // The session ended on its own, and won't come back by itself.
    void ended(const QString &reason);
    void linkChanged();
    void soundChanged();

protected:
    // Starts one try at the session; the one before is gone by then.
    virtual void open() = 0;
    // Lets go of what open() made. Starting over, the host isn't told.
    virtual void retire(bool tellHost) = 0;
    // Whether there is a session a picture can come from.
    virtual bool live() const = 0;
    virtual void requestKeyframe() = 0;
    virtual void firstPicture() {}
    // Has the made screen take the shape in m_options.
    virtual void sendScreen() = 0;
    virtual void ping() = 0;

    void retry(const QString &why, bool counts = true);
    void finish(const QString &reason);
    void setState(State state);
    void watchLink();
    void askForKeyframe(const QString &why);
    // The next picture is due this soon; twice too late, the session starts over.
    void expectPicture(int withinMs);
    qint64 now() const { return m_clock.elapsed(); }
    static QString sizeText(const QSize &size);
    // How often ping() is called while the picture comes.
    static constexpr int kPingMs = 1000;

    QPointer<VideoDecoder> m_decoder;
    ClipboardShare *m_share = nullptr;
    QUrl m_host;
    Options m_options;
    // Goes up with every try, so an answer to an earlier one is known.
    int m_generation = 0;
    int m_attempts = 0;
    // When a session that showed pictures broke off, or -1.
    qint64 m_brokeMs = -1;
    bool m_hasPicture = false;
    qint64 m_openedMs = 0;
    // The screen last asked for, and when.
    ScreenSpec m_screenAsked;
    qint64 m_screenAskedMs = -1;
    // Whether the host has yet to answer that.
    bool m_screenPending = false;
    LinkWatch m_watch;
    LinkWatch::Status m_link = LinkWatch::Status::Fine;
    // Pings sent before this came back across a stall.
    qint64 m_stallEndedMs = -1;
    qint64 m_lastKeyframeAskMs = -1;
    QTimer m_watchdog;

private:
    void openAgain();

    State m_state = State::Idle;
    QTimer m_retry;
    int m_watchdogStrikes = 0;
    QSize m_pictureSize;
    QElapsedTimer m_clock;
    QTimer m_linkTimer;
    QTimer m_pingTimer;
    qint64 m_linkSinceMs = 0;
    // Pictures shown so far, and since when the host's haven't shown.
    quint64 m_shown = 0;
    qint64 m_lostSinceMs = -1;
    int m_stalledSeconds = 0;
    int m_keyframeAsks = 0;
};
