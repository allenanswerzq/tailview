#pragma once

// Watching an Android device over adb: finds the way in, puts scrcpy's server
// on it, which needs nothing installed there, and has it send its screen and
// do the viewer's input.

#include <QHash>
#include <QPointer>

#include "adb.h"
#include "phonefinder.h"
#include "scrcpy.h"
#include "session.h"

class PhoneClipboard;

class PhoneSession : public Session {
    Q_OBJECT

public:
    // The port that worked last for each device is kept in this file.
    PhoneSession(const QString &settingsFile, VideoDecoder *decoder, QObject *parent = nullptr);
    ~PhoneSession() override;

    // For the next start: the code the device shows, to pair with it before,
    // and whether to have it listen on adb's fixed port from then on, which
    // it does on any network until it restarts.
    void introduce(const QString &code, bool keepOpen);

    QString codecName() const override { return QStringLiteral("H.264"); }
    Stats stats() const override;
    QString tag() const override { return m_host.host(); }
    bool sendInput(const QByteArray &message) override;
    // A finger that isn't down has no place.
    bool sendHover(const QByteArray &) override { return m_control != nullptr; }
    void setTyping(bool typing) override;

signals:
    // The device answers and won't let this computer in: its owner has to do
    // something there first. The session ended.
    void setupNeeded(PhoneFinder::Trouble trouble);

protected:
    void open() override;
    void retire(bool tellHost) override;
    bool live() const override { return m_errands != nullptr; }
    void requestKeyframe() override;
    void sendScreen() override;
    void ping() override;

private:
    void find();
    void found(const QString &serial, int port, bool ours);
    void noWayIn(PhoneFinder::Trouble trouble);
    // Has the device listen on adb's fixed port, and goes on from there. With
    // its USB debugging off adb there would stop when Wi-Fi goes, so that is
    // turned on before.
    void openFixedPort();
    void findFixedPort(int triesLeft);
    void pushServer();
    void startServer();
    void serverSaid(const QByteArray &data);
    void openVideo();
    void openControl();
    void openEcho();
    void echoed(const QByteArray &line);

    QString m_settingsFile;
    PhoneFinder m_finder;
    QString m_code;
    bool m_keepOpen = false;
    // Everything one try has going hangs off this, and goes with it.
    QObject *m_errands = nullptr;
    QString m_serial;
    int m_port = -1;
    // Whether adb wasn't connected to it before this session.
    bool m_ours = false;
    quint32 m_serverId = 0;
    QByteArray m_serverLine;
    QString m_serverError;
    QPointer<adb::Stream> m_video;
    QPointer<adb::Stream> m_control;
    QPointer<adb::Stream> m_echo;
    QByteArray m_echoLine;
    scrcpy::VideoReader m_reader;
    scrcpy::Input m_input;
    PhoneClipboard *m_clipboard = nullptr;
    bool m_typing = false;
    QSize m_videoSize;
    struct Ping {
        qint64 sentMs = 0;
        // Asked for the screen's state too, which takes the device a while.
        bool screen = false;
    };
    QHash<qint64, Ping> m_pings;
    qint64 m_pingId = 0;
    qint64 m_screenPingMs = -1;
    // Whether its screen was on, last it said, or -1.
    int m_screenOn = -1;
    // The frames come by the last ping: none since is what a dark screen
    // looks like.
    uint64_t m_framesSeen = 0;
};
