#pragma once

// The remote screen on a surface of its own, over the window's. The desktop
// shows each picture from where the GPU decoded it, so nothing is drawn or
// copied for it here, and the window keeps no buffers its size on the GPU.
// The surface takes no input: keys, clicks and the pointer stay the window's.
//
// Under it the window has to be black all over. What else goes over the
// picture is in windows of its own (Above, in Main.qml).

#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QRectF>
#include <QTimer>

#include <memory>
#include <vector>

#include "picture.h"

struct AVBufferRef;
struct wl_subsurface;
struct wl_surface;
struct wp_color_representation_surface_v1;
struct wp_viewport;

class PictureSurface : public QObject {
    Q_OBJECT

public:
    // Whether this desktop shows pictures as the GPU decodes them, in their
    // own colors, and the GPU decodes what a host sends. Asked once.
    static bool possible();

    explicit PictureSurface(QQuickWindow *window);
    ~PictureSurface() override;

    // Shows the picture there in the window from now on. False when the
    // desktop doesn't take this one.
    bool show(const PicturePointer &picture, const QRectF &where);
    void hide();

    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Desktop;
    struct Buffer;
    struct Trial;

    static Desktop &desktop();
    static bool takes(const PicturePointer &picture);
    wl_surface *windowSurface() const;
    Buffer *bufferOf(const PicturePointer &picture);
    bool create();
    void destroy();
    void place(const QRectF &where);
    void giveBackBlack();

    QPointer<QQuickWindow> m_window;
    // The window hasn't been drawn for a moment.
    QTimer m_drawn;
    std::unique_ptr<Trial> m_trial;
    wl_surface *m_surface = nullptr;
    wl_subsurface *m_role = nullptr;
    wp_viewport *m_viewport = nullptr;
    wp_color_representation_surface_v1 *m_colors = nullptr;

    // What the desktop made of the decoder's buffers, which come round again.
    std::vector<std::unique_ptr<Buffer>> m_buffers;
    AVBufferRef *m_pool = nullptr;
    PicturePointer m_picture;
    QRect m_place;
    QRectF m_crop;
    int m_space = -1;
};
