#pragma once

// Hyprland's request socket, the one hyprctl speaks to: one request a
// connection, the answer read until Hyprland hangs up. Requests go out one at
// a time in the order they were made, so one that builds on another (a
// monitor's rule, then the monitor) finds it done.

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

#include <functional>

class QLocalSocket;

class Hyprland : public QObject {
    Q_OBJECT

public:
    // folder holds the instance's sockets; the tests pass one of their own.
    explicit Hyprland(const QString &folder = instanceFolder(), QObject *parent = nullptr);
    ~Hyprland() override;

    // The folder of the Hyprland whose Wayland display is this program's
    // ($XDG_RUNTIME_DIR/hypr/<signature>), or empty when none is.
    static QString instanceFolder();
    // text as a Lua string literal.
    static QByteArray lua(const QString &text);
    // The request that gives a monitor the keys: lua from 0.57 on.
    static QByteArray focusMonitor(bool lua, const QString &monitor);

    bool isAvailable() const;
    const QString &folder() const { return m_folder; }
    // Where Hyprland tells what happens, line by line (socket2).
    QString eventsSocket() const;

    // ok is false when Hyprland couldn't be asked or didn't answer; else the
    // reply is what Hyprland said ("ok", JSON, or why not).
    using Done = std::function<void(bool ok, const QByteArray &reply)>;
    void request(const QByteArray &command, Done done = {});
    bool isIdle() const { return m_queue.isEmpty(); }
    // Runs the event loop until every request has its answer, or ms pass.
    bool waitForIdle(int ms);

signals:
    void idle();

private:
    struct Pending {
        QByteArray command;
        Done done;
    };
    void next();
    void finish(bool ok);

    QString m_folder;
    QList<Pending> m_queue;
    QLocalSocket *m_socket = nullptr;
    QByteArray m_reply;
    QTimer m_limit;
    bool m_answering = false;
};
