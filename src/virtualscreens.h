#pragma once

// Screens Hyprland makes for viewers: a headless output each, at the size,
// scale and refresh rate a viewer asks for, which Hyprland draws on like any
// monitor and the host copies like any other. While there is one, this
// computer's own monitors mirror the first: whoever sits here sees what the
// viewer does, and the workspaces on those monitors move over to it, the
// window last in use in front. On a computer with no monitor of its own,
// Hyprland lets its stand-in output go for the first screen, which takes its
// workspaces the same way. The monitors get their own settings back when it
// goes, before it does, and the window last in use on it comes to front. A
// config reload drops every rule set while Hyprland runs, so each one is set
// again after it.

#include <QJsonObject>
#include <QJsonArray>
#include <QList>
#include <QLocalSocket>
#include <QObject>
#include <QPointF>
#include <QStringList>

#include <functional>
#include <optional>

#include "screenspec.h"

class Hyprland;

class VirtualScreens : public QObject {
    Q_OBJECT

public:
    // drm is where the kernel lists its connectors: a monitor is one of this
    // computer's own when a connector there has its name.
    explicit VirtualScreens(Hyprland *hyprland, const QString &drm = QStringLiteral("/sys/class/drm"),
                            QObject *parent = nullptr);
    ~VirtualScreens() override;

    // Whether an output is one of the screens made for viewers.
    static bool isMade(const QString &output);

    // Finds out how this Hyprland takes rules, and takes away what a host
    // before this one left behind. done runs once Hyprland has done it; the
    // error is empty unless Hyprland can't be reached.
    void start(std::function<void(const QString &error)> done);

    // Whether this Hyprland takes Lua (0.57 and later), known once started.
    bool takesLua() const { return m_lua; }

    using Made = std::function<void(const QString &output, const QString &error)>;
    // The output's name, once Hyprland has made it and set its mode, or why
    // not. One at a time, and none while another goes: which name is free, and
    // what this computer's monitors mirror, is known only once that is done.
    void create(const ScreenSpec &spec, Made done);
    void resize(const QString &output, const ScreenSpec &spec, std::function<void(const QString &error)> done);
    // then runs once it has gone.
    void remove(const QString &output, std::function<void()> then = {});
    // done runs once every screen is gone, those going already too, and
    // Hyprland has done all that goes with them.
    void removeAll(std::function<void()> done = {});
    QStringList outputs() const;

private:
    struct Screen {
        QString output;
        ScreenSpec spec;
    };
    // A monitor whose place a screen made may take, and the window last in
    // use on what it showed; empty when that was empty.
    struct Front {
        QString monitor;
        QString window;
    };

    struct Wanted {
        ScreenSpec spec;
        Made done;
    };

    void makeNext();
    void make(const ScreenSpec &spec, Made done);
    QByteArray rule(const QString &output, const ScreenSpec &spec) const;
    // Has monitors, as monitors -j had them, mirror output.
    void mirror(const QString &output, const QList<QJsonObject> &monitors);
    // Once the monitors named in mirroring mirror output, puts it in use, in
    // place of the first of fronts that mirrors it or is gone, and brings that
    // one's window to front on it. With none, the screen keeps the new
    // workspace Hyprland gave it.
    void takeFront(const QString &output, const QList<Front> &fronts, const QStringList &mirroring,
                   std::function<void()> then);
    // Gives the monitors their own settings back, then takes output away:
    // the pointer where it was on it, as made, monitors -j, had it, and
    // window, the one last in use there, in front.
    void unmirror(const QString &output, const QJsonObject &made, const QString &window,
                  std::optional<QPointF> cursor, std::function<void()> done);
    bool isOwn(const QString &monitor) const;
    void whenIdle(std::function<void()> then);
    // Then, with what monitors -j all says once ready says so of it, or once
    // it has been asked looks times; empty when Hyprland can't be asked.
    void whenMonitors(std::function<bool(const QJsonArray &monitors)> ready,
                      std::function<void(const QJsonArray &monitors)> then, int looks);
    void eventsArrived();
    void reapply();

    Hyprland *m_hyprland;
    QString m_drm;
    // Hyprland 0.57 and later take Lua (eval); those before, keywords.
    bool m_lua = true;
    QList<Screen> m_screens;
    // The screens to make next, and whether one is being made.
    QList<Wanted> m_wanted;
    bool m_making = false;
    // How many screens are going, and what waits for them to.
    int m_removing = 0;
    QList<std::function<void()>> m_whenRemoved;
    // The made screen this computer's monitors mirror, and those monitors
    // as Hyprland described them before, the one in use first.
    QString m_mirrored;
    QList<QJsonObject> m_mirrors;
    QLocalSocket m_events;
    QByteArray m_eventBuffer;
};
