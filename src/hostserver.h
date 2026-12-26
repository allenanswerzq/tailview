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
#include <QMap>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QStringList>
#include <QTcpServer>

#include <functional>
#include <memory>
#include <vector>

#include "hostparts.h"
#include "screenspec.h"

class HostSession;
class QTcpSocket;
class QTimer;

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
        // Empty while the host still finds out: what viewers ask waits.
        QStringList codecs;
        // The largest picture each codec's encoder takes, where it says.
        QMap<QString, QSize> limits;
        std::function<std::unique_ptr<VideoSource>(const StreamRequest &request)> source;
        std::function<std::unique_ptr<InputSink>(const QString &display)> input;
        // A screen of a viewer's own, where the desktop can make one: done
        // gets its display once it is there, or why not. Each done runs on
        // this thread, later or at once.
        using ScreenMade = std::function<void(const QString &display, const QString &error)>;
        using ScreenResized = std::function<void(const QString &error)>;
        std::function<void(const ScreenSpec &spec, ScreenMade done)> makeScreen;
        std::function<void(const QString &display, const ScreenSpec &spec, ScreenResized done)> resizeScreen;
        std::function<void(const QString &display)> removeScreen;
        // Whether the session is locked and a display asleep, where the host can tell.
        std::function<DesktopState(const QString &display)> desktopState;
    };

    HostServer(const Options &options, Hooks hooks, QObject *parent = nullptr);
    ~HostServer() override;

    bool listen(QString *error);
    // The host found out what this computer encodes: answers what waited.
    void setCodecs(const QStringList &codecs, const QMap<QString, QSize> &limits);
    quint16 port() const;
    QString name() const { return m_options.name; }
    int sessionCount() const { return int(m_sessions.size()); }
    // The displays viewers watch, each once.
    QStringList watched() const;
    // Where the desktop has its pointer, and each of its screens. False when
    // it is too early to say whether a viewer has to hear of it.
    bool pointerSeen(const QPointF &pointer, const QHash<QString, QRectF> &screens);
    bool canMakeScreens() const { return m_hooks.makeScreen && m_hooks.resizeScreen && m_hooks.removeScreen; }

signals:
    // A viewer pressed a key.
    void keyPressed();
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
    // The offer's session, on display; screen is the made screen it owns, if any.
    void startSession(QTcpSocket *socket, const QJsonObject &offer, const StreamRequest &request,
                      const QString &codec, const QString &screen, const ScreenSpec &spec);
    void resizeScreen(HostSession *session, const ScreenSpec &wanted);
    // A screen whose viewer dropped out without a goodbye waits a while for
    // it to come back; unpark takes it back, or empty when there's none.
    void park(HostSession *session, const QString &screen);
    QString unpark(const QString &clientId);
    QSize limit(VideoCodec codec) const;
    void respond(QTcpSocket *socket, int code, const QJsonObject &body);
    void respondError(QTcpSocket *socket, int code, const QString &message);
    void removeSession(HostSession *session);

    Options m_options;
    Hooks m_hooks;
    QTcpServer m_server;
    TailnetGuard *m_guard = nullptr;
    QList<HostSession *> m_sessions;
    // What viewers asked before the codecs were known.
    std::vector<std::function<void()>> m_waiting;
    // The latest offer from each viewer, so one overtaken while its screen
    // was being made gives the screen back.
    QHash<QString, int> m_offers;
    // By viewer, with the session that had it: a goodbye for that session
    // can overtake its end, and takes the screen away all the same.
    struct Parked {
        QString screen;
        QString session;
        QTimer *limit = nullptr;
    };
    QHash<QString, Parked> m_parked;
};
