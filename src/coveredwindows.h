#pragma once

// Windows the desktop keeps out of screen captures, shown to a viewer. A rule
// (no_screen_share) has Hyprland paint a password manager black in every
// copy of the screen, and a viewer's picture is one: whoever watches would
// use the computer without ever seeing that window. Hyprland has no way to
// let one program see it, so while someone watches a screen, the windows on
// it have that rule lifted, and get it back as soon as they leave the screen
// or no one watches it. Until then any other program that copies the screen
// sees them too.
//
// Lifting goes on top of the rule, which stays as it is underneath. What is
// lifted is written down in the Hyprland instance's folder, so a host that
// dies leaves it to the next one to put back.

#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>

#include <functional>

class Hyprland;

class CoveredWindows : public QObject {
    Q_OBJECT

public:
    explicit CoveredWindows(Hyprland *hyprland, QObject *parent = nullptr);

    // Covers what a host before this one left uncovered, then follows the
    // desktop. lua is how this Hyprland takes commands (VirtualScreens).
    void start(bool lua);
    // The screens someone watches; none covers every window again.
    void show(const QStringList &screens);

signals:
    // A line for the log.
    void note(const QString &line);

private:
    // What hid the window before: a rule, which hides it again by itself, or
    // a property set on the window, which has to be set again.
    enum class Hidden { ByRule, ByHand };

    void eventsArrived();
    void look();
    void uncover(const QStringList &windows, std::function<void()> then);
    void cover(const QStringList &windows);
    void looked();
    QByteArray set(const QString &window, const char *value) const;
    QByteArray ask(const QString &window) const;
    QString recordPath() const;
    void record() const;

    Hyprland *m_hyprland;
    bool m_lua = true;
    QStringList m_screens;
    // The windows on them when last looked, by address, with their class.
    QHash<QString, QString> m_here;
    QHash<QString, Hidden> m_uncovered;
    QLocalSocket m_events;
    QByteArray m_buffer;
    QTimer m_afterEvent;
    // What the events since the last look call for: all of it, or only the
    // windows whose titles changed.
    bool m_all = false;
    QSet<QString> m_titled;
    bool m_looking = false;
};
