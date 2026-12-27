#pragma once

// Where the desktop has its pointer, and which screen has the keys, for a host
// to tell its viewers when the desktop itself moved them: a shortcut that
// gives another window the keys takes the pointer along. Hyprland says no word
// of the pointer, so this asks: after
// the keys go to another window or the screens change, and after a viewer's
// key, once what it set off is done.

#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QTimer>

class Hyprland;

class PointerWatch : public QObject {
    Q_OBJECT

public:
    explicit PointerWatch(Hyprland *hyprland, QObject *parent = nullptr);

    void start();
    // A viewer pressed a key.
    void keyPressed();
    // Looks again, ms from now.
    void lookAgain(int ms);

signals:
    // The pointer, and each screen's place, on the desktop's layout, and the
    // screen whose window has the keys. One that mirrors another has no place.
    void seen(const QPointF &pointer, const QHash<QString, QRectF> &screens, const QString &focused);

private:
    void eventsArrived();
    void look();

    Hyprland *m_hyprland;
    QLocalSocket m_events;
    QByteArray m_buffer;
    QTimer m_afterKey;
    QTimer m_afterEvent;
    bool m_looking = false;
    bool m_again = false;
};
