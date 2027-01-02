#pragma once

// What the desktop is doing to its screens, for a host to tell its viewers
// why the picture stopped: whether the session is locked, and which screens
// are asleep (DPMS off), where a screen draws nothing. Hyprland says both;
// elsewhere logind's LockedHint says what the locker told it. Read every
// second, and each change goes in the log.

#include <QHash>
#include <QObject>
#include <QTimer>

#include "hostparts.h"

class Hyprland;

class DesktopWatch : public QObject {
    Q_OBJECT

public:
    // hyprland may be null, or not running: then only logind is asked.
    explicit DesktopWatch(Hyprland *hyprland, QObject *parent = nullptr);

    void start(int everyMs = 1000);
    DesktopState state(const QString &display) const;

signals:
    // The session locked, or isn't any more, or that can't be told.
    void lockedChanged(bool locked);

private:
    void poll();
    void setLocked(int locked, const char *how);
    void askLogind();
    void readMonitors(const QByteArray &json);

    Hyprland *m_hyprland;
    QTimer m_timer;
    int m_locked = -1;
    QHash<QString, bool> m_screensOn;
    QString m_loginSession;
    bool m_logindFailed = false;
    int m_pending = 0;
};
