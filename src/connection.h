#pragma once

// Watching one display of one host: the offer and answer over HTTP, the
// WebRTC session, a fresh session when the connection drops or no picture
// comes, and what the host says along the way (cursor shapes, the end).

#include <QObject>
#include <QPointer>
#include <QSize>
#include <QTimer>
#include <QUrl>

#include <memory>

#include "rtcsession.h"
#include "screenspec.h"

class QNetworkAccessManager;
class VideoDecoder;

class Connection : public QObject {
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

    Connection(QNetworkAccessManager *network, VideoDecoder *decoder, QObject *parent = nullptr);
    ~Connection() override;

    void start(const QUrl &host, const Options &options);
    // Ends the session and tells the host, so the display is free at once.
    void stop();

    State state() const { return m_state; }
    QString codecName() const;
    RtcSession *session() const { return m_rtc.get(); }

    bool sendInput(const QByteArray &message);
    bool sendHover(const QByteArray &message);
    // The viewer's window changed: the screen made for it follows. One
    // change goes at a time, and the latest one after it.
    void fitScreen(const ScreenSpec &screen);

signals:
    void stateChanged();
    void cursorShapeChanged(const QString &name);
    void cursorEmbeddedChanged(bool embedded);
    // The session ended on its own, and won't come back by itself.
    void ended(const QString &reason);

private:
    void open();
    void retry(const QString &why, bool counts = true);
    void finish(const QString &reason);
    void retire(bool tellHost);
    void setState(State state);
    void hostMessage(const QByteArray &data, bool text);
    void sendScreen();

    QNetworkAccessManager *m_network;
    QPointer<VideoDecoder> m_decoder;
    QUrl m_host;
    Options m_options;
    QString m_clientId;
    std::unique_ptr<RtcSession> m_rtc;
    QString m_sessionId;
    State m_state = State::Idle;
    int m_attempts = 0;
    int m_generation = 0;
    int m_watchdogStrikes = 0;
    bool m_hasPicture = false;
    // The screen last asked for, and whether the host has yet to answer.
    ScreenSpec m_screenAsked;
    bool m_screenPending = false;
    QTimer m_watchdog;
    QTimer m_dropped;
    QTimer m_retry;
};
