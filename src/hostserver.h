#pragma once

// A host's side of the conversation with viewers: a small HTTP API on the
// tailnet (its status and displays, the WebRTC offer, a session's end), and a
// HostSession for each viewer watching. Tailscale's WireGuard already
// encrypts every byte, so there is no TLS and no token: what decides is who
// is asking. TailnetGuard asks tailscaled whose device each address is, and
// only this computer's own Tailscale account gets an answer.

#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QStringList>
#include <QTcpServer>

#include <functional>
#include <memory>

#include "hostparts.h"

class HostSession;
class QTcpSocket;

class TailnetGuard : public QObject {
    Q_OBJECT

public:
    // tailscale is the CLI to ask; allowLocal lets this computer's own
    // loopback in too, which only the tests want.
    TailnetGuard(const QString &tailscale, bool allowLocal, QObject *parent = nullptr);

    // Whether the peer belongs to this computer's Tailscale account. done runs
    // on this thread: at once when the answer is known, else once tailscaled
    // has said.
    void check(const QHostAddress &peer, std::function<void(bool allowed)> done);

    // The tailscale CLI on PATH, or where the usual packages put it.
    static QString findTailscale();
    // An IPv4 address that came in over IPv6 (::ffff:100.x.y.z) as plain IPv4.
    static QHostAddress plain(const QHostAddress &address);

private:
    void lookUp(const QString &address);
    void settle(const QString &address, bool allowed, qint64 forMs);
    void run(const QStringList &arguments, std::function<void(bool ok, const QByteArray &output)> done);

    struct Verdict {
        bool allowed = false;
        qint64 until = 0;
    };
    QString m_tailscale;
    bool m_allowLocal = false;
    qint64 m_self = 0;
    QElapsedTimer m_clock;
    QHash<QString, Verdict> m_verdicts;
    QHash<QString, QList<std::function<void(bool)>>> m_waiting;
};

class HostServer : public QObject {
    Q_OBJECT

public:
    struct Options {
        quint16 port = 7450;
        QHostAddress address = QHostAddress::Any;
        // What viewers call this computer; its host name when empty.
        QString name;
        // The tailscale CLI; found on its own when empty.
        QString tailscale;
        bool allowLocal = false;
        // Viewers at once; a new one past this ends the oldest.
        int maxSessions = 4;
    };
    // What the server is serving: the displays, the codecs this computer
    // encodes, and what makes a viewer's video and takes its input.
    struct Hooks {
        std::function<QList<DisplayInfo>()> displays;
        QStringList codecs;
        std::function<std::unique_ptr<VideoSource>(const StreamRequest &request)> source;
        std::function<std::unique_ptr<InputSink>(const QString &display)> input;
    };

    HostServer(const Options &options, Hooks hooks, QObject *parent = nullptr);
    ~HostServer() override;

    bool listen(QString *error);
    quint16 port() const;
    QString name() const { return m_options.name; }
    int sessionCount() const { return int(m_sessions.size()); }

signals:
    void sessionsChanged(int count);
    // A line for the log: a session starting or ending, a viewer turned away.
    void note(const QString &line);

private:
    struct Request {
        QByteArray method;
        QString path;
        QByteArray body;
    };
    void incoming();
    void readRequest(QTcpSocket *socket);
    void route(QTcpSocket *socket, const Request &request);
    void status(QTcpSocket *socket);
    void offer(QTcpSocket *socket, const QByteArray &body);
    void respond(QTcpSocket *socket, int code, const QJsonObject &body);
    void respondError(QTcpSocket *socket, int code, const QString &message);
    void removeSession(HostSession *session);

    Options m_options;
    Hooks m_hooks;
    QTcpServer m_server;
    TailnetGuard *m_guard = nullptr;
    QList<HostSession *> m_sessions;
};
