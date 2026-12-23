#pragma once

// Puts this desktop's pointer somewhere in a window, for a remote desktop
// that moved its own there: the two stay in one place, and the next touch
// goes on from where the pointer is seen. The compositor does it only while
// the pointer is over the window (pointer-warp). Does nothing off Wayland, or
// where the compositor can't.

#include <QPointF>

#include <cstdint>

class QWindow;
struct wl_display;
struct wl_event_queue;
struct wl_pointer;
struct wl_surface;
struct wp_pointer_warp_v1;

class PointerWarp {
public:
    explicit PointerWarp(QWindow *window);
    ~PointerWarp();
    PointerWarp(const PointerWarp &) = delete;
    PointerWarp &operator=(const PointerWarp &) = delete;

    bool isAvailable() const { return m_warp; }
    // at is in the window. False when the compositor can't do it.
    bool warp(const QPointF &at);

private:
    struct Listener;

    QWindow *m_window;
    wl_display *m_display = nullptr;
    wl_event_queue *m_queue = nullptr;
    wl_pointer *m_pointer = nullptr;
    wp_pointer_warp_v1 *m_warp = nullptr;
    // Of the pointer's coming over the window, which the compositor asks for.
    uint32_t m_serial = 0;
};
