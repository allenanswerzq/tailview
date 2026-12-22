#pragma once

#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QSize>
#include <QTimer>
#include <QWindow>

// Gives a floating window the remote picture's shape, so no black bars frame
// the picture. Hyprland resizes a client's floating window only to keep it
// within the size limits the client sets, so the limits are pinned to the
// new size until it lands, then let go. Hyprland is asked first whether the
// window floats: a tiled, full screen, or maximized window keeps the size it
// has, and so does every window when Hyprland doesn't answer.
class WindowFit : public QObject {
    Q_OBJECT

public:
    // Tests pass a fake hyprctl.
    explicit WindowFit(QObject *parent = nullptr, const QString &hyprctl = {});
    ~WindowFit() override;

    // The size for a window showing a picture: its width kept and its height
    // fitted to the picture, or narrower when that won't fit in room.
    static QSize fitted(QSize window, QSize picture, QSize room);

    Q_INVOKABLE void fit(QWindow *window, QSize picture);

private:
    void answered();
    void release();

    QString m_hyprctl;
    QProcess m_query;
    QTimer m_queryTimeout;
    QTimer m_release;
    QPointer<QWindow> m_window;
    QSize m_picture;
    bool m_pinned = false;
    QSize m_minimum;
    QSize m_maximum;
};
