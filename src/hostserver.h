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
#include <QTimer>

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "hostparts.h"
#include "screenspec.h"

class ClipboardShare;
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
        // Empty while the host still finds out: what viewers ask waits.
        QStringList codecs;
        // The largest picture each codec's encoder takes, where it says.
        QMap<QString, QSize> limits;
        std::function<std::unique_ptr<VideoSource>(const StreamRequest &request)> source;
        std::function<std::unique_ptr<InputSink>(const QString &display)> input;
        // What the computer plays, where it has any sound to send.
        std::function<std::unique_ptr<SoundSource>()> sound;
        // Its clipboard, where it shares it; outlives the server.
        ClipboardShare *clipboard = nullptr;
        // A screen of a viewer's own, where the desktop can make one: done
        // gets its display once it is there, or why not. Each done runs on
        // this thread, later or at once.
        using ScreenMade = std::function<void(const QString &display, const QString &error)>;
        using ScreenResized = std::function<void(const QString &error)>;
        std::function<void(const ScreenSpec &spec, ScreenMade done)> makeScreen;
        std::function<void(const QString &display, const ScreenSpec &spec, ScreenResized done)> resizeScreen;
        // done, if there is one, runs once the screen has gone.
        std::function<void(const QString &display, std::function<void()> done)> removeScreen;
        // Whether the session is locked and a display asleep, where the host can tell.
        std::function<DesktopState(const QString &display)> desktopState;
        // Gives a display's window in use the desktop's keys, where the host
        // can; done runs once it has them.
        std::function<void(const QString &display, std::function<void()> done)> focusDisplay;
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
    // Where the desktop has its pointer, and each of its screens, and which of
    // them has the keys. False when it is too early to say whether a viewer
    // has to hear of the pointer.
    bool pointerSeen(const QPointF &pointer, const QHash<QString, QRectF> &screens, const QString &focused = {});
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
    // A desktop has one keyboard focus, and what a viewer types goes there,
    // not to the screen it watches. So the screen gets the focus as the
    // viewer's window gets its own desktop's keys, and with a viewer's first
    // key after anything from another viewer. In between, a shortcut that
    // takes the keys to another screen meant to, and the viewer hears of it.
    void giveKeys(HostSession *session);
    // Takes a screen away. The desktop puts another in use then, which would
    // take the keys from a viewer that types on a screen that stays.
    void removeScreen(const QString &screen);
    // A screen whose viewer dropped out without a goodbye waits a while for
    // it to come back; unpark takes it back, or empty when there's none.
    void park(HostSession *session, const QString &screen);
    QString unpark(const QString &clientId);
    QSize limit(VideoCodec codec) const;
    void respond(QTcpSocket *socket, int code, const QJsonObject &body);
    void respondError(QTcpSocket *socket, int code, const QString &message);
    void removeSession(HostSession *session);
    // Has the computer's sound go to whoever wants it, each computer once,
    // however many windows it has open, and back to its speakers after them.
    void updateSound();
    void soundFailed(const QString &why);

    Options m_options;
    Hooks m_hooks;
    QTcpServer m_server;
    TailnetGuard *m_guard = nullptr;
    QList<HostSession *> m_sessions;
    // The one whose screen got the keys, or null when another viewer or the
    // desktop may have moved them since.
    HostSession *m_keysWith = nullptr;
    // The one whose screen had the keys when no screen was going, and how many
    // are going.
    HostSession *m_typed = nullptr;
    int m_removing = 0;
    // The desktop's screens and the one with the keys, as last seen.
    QHash<QString, QRectF> m_places;
    QString m_focused;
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
    // Who the sound goes to, for its own thread.
    struct Listeners {
        std::mutex mutex;
        std::vector<std::function<void(const std::vector<uint8_t> &payload, uint32_t timestamp)>> all;
    };
    std::shared_ptr<Listeners> m_listeners = std::make_shared<Listeners>();
    std::unique_ptr<SoundSource> m_sound;
    // A viewer that starts over is back in a moment, and the speakers here
    // stay quiet that long; and a sound that failed is tried again later.
    QTimer m_soundRest;
    QTimer m_soundAgain;
};
