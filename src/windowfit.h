#pragma once

#include <QObject>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QWindow>

class Hyprland;

// Gives a floating window the remote picture's shape, so no black bars frame
// the picture. Hyprland decides a window's size, so it is asked: whether the
// window floats, on which monitor, and how much of that monitor is free; and
// then to resize the window, kept centered where it was and within the free
// part of its monitor. A tiled, full screen or maximized window keeps its
// size, and so does every window when Hyprland doesn't answer.
class WindowFit : public QObject {
    Q_OBJECT

public:
    // Tests pass a Hyprland of their own.
    explicit WindowFit(QObject *parent = nullptr, Hyprland *hyprland = nullptr);
    ~WindowFit() override;

    // The size for a window showing a picture: its width kept and its height
    // fitted to the picture, or smaller when that won't fit in room.
    static QSize fitted(QSize window, QSize picture, QSize room);
    // Where a window goes when it takes size: centered where it was, and
    // inside room as far as it can be.
    static QPoint placed(QRect window, QSize size, QRect room);

    Q_INVOKABLE void fit(QWindow *window, QSize picture);

private:
    void ask();
    void answered();

    Hyprland *m_hyprland;
    QPointer<QWindow> m_window;
    QSize m_picture;
    bool m_asking = false;
    bool m_again = false;
    // Hyprland 0.57 and later dispatch from Lua; those before, by name.
    bool m_lua = true;
};
