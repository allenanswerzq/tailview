#pragma once

// Watching one display of one computer: the offer and answer over HTTP, the
// WebRTC session, and what the host says along the way (its beats, cursor
// shapes, the end).

#include <QHash>

#include <memory>

#include "session.h"
#include "soundplayer.h"

class ClipboardChannel;
class QNetworkAccessManager;

class Connection : public Session {
    Q_OBJECT

public:
    Connection(QNetworkAccessManager *network, VideoDecoder *decoder, QObject *parent = nullptr);
    ~Connection() override;

    QString codecName() const override;
    Stats stats() const override;
    RtcSession *session() const { return m_rtc.get(); }
    // The session's first eight characters, as the host's log has them.
    QString tag() const override;

    bool hasSound() const override { return m_hasSound; }
    bool soundHere() const override { return m_soundHere; }
    void setSoundHere(bool here) override;
    // Has the sound go elsewhere than to this computer's speakers.
    using MakeOutput = std::function<std::unique_ptr<SoundOutput>(SoundOutput::Read read, std::string *error)>;
    void setOutput(MakeOutput make) { m_makeOutput = std::move(make); }

    bool sendInput(const QByteArray &message) override;
    void sendKeysHere() override;
    bool sendHover(const QByteArray &message) override;

protected:
    void open() override;
    void retire(bool tellHost) override;
    bool live() const override { return m_rtc != nullptr; }
    void requestKeyframe() override;
    void firstPicture() override;
    // One change goes at a time, and the latest one after it.
    void sendScreen() override;
    void ping() override;

private:
    void hostMessage(const QByteArray &data, bool text);
    void openClipboard();
    // Before the first picture: opens the session should the screen there
    // sleep, and asks for a keyframe should the host's pictures not show.
    void awaitPicture(const LinkWatch::Beat &beat);
    // There is something to hear: plays it, until there is no more.
    void playSound();
    void watchSound();

    QNetworkAccessManager *m_network;
    QString m_clientId;
    std::unique_ptr<RtcSession> m_rtc;
    QString m_sessionId;
    QTimer m_dropped;
    QHash<qint64, qint64> m_pings;
    qint64 m_pingId = 0;
    qint64 m_firstBeatMs = -1;
    MakeOutput m_makeOutput;
    std::unique_ptr<SoundOutput> m_output;
    QTimer m_soundWatch;
    ClipboardChannel *m_clipboard = nullptr;
    bool m_hasClipboard = false;
    bool m_hasSound = false;
    bool m_soundHere = true;
    int m_soundFailures = 0;
};
