#pragma once

// Screens Hyprland makes for viewers: a headless output each, at the size,
// scale and refresh rate a viewer asks for, which Hyprland draws on like any
// monitor and the host copies like any other. While there is one, this
// computer's own monitors mirror the first: whoever sits here sees what the
// viewer does, and the workspaces on those monitors move over to it, showing
// what they showed. They get their own settings back when it goes, showing
// what it showed last. A config reload drops every rule set
// while Hyprland runs, so each one is set again after it.

#include <QJsonObject>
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

    using Made = std::function<void(const QString &output, const QString &error)>;
    // The output's name, once Hyprland has made it and set its mode, or why not.
    void create(const ScreenSpec &spec, Made done);
    void resize(const QString &output, const ScreenSpec &spec, std::function<void(const QString &error)> done);
    void remove(const QString &output);
    void removeAll();
    QStringList outputs() const;

private:
    struct Screen {
        QString output;
        ScreenSpec spec;
    };

    QByteArray rule(const QString &output, const ScreenSpec &spec) const;
    void mirror(const QString &output, const QList<QJsonObject> &monitors, std::function<void()> then);
    // Gives the monitors their own settings back once made, the screen they
    // mirrored as monitors -j had it, is gone; and the one in use what it
    // showed, and the pointer where it was on it.
    void unmirror(const QJsonObject &made, std::optional<QPointF> cursor);
    bool isOwn(const QString &monitor) const;
    void whenIdle(std::function<void()> then);
    void eventsArrived();
    void reapply();

    Hyprland *m_hyprland;
    QString m_drm;
    // Hyprland 0.57 and later take Lua (eval); those before, keywords.
    bool m_lua = true;
    QList<Screen> m_screens;
    // The made screen this computer's monitors mirror, and those monitors
    // as Hyprland described them before, the one in use first.
    QString m_mirrored;
    QList<QJsonObject> m_mirrors;
    QLocalSocket m_events;
    QByteArray m_eventBuffer;
};
