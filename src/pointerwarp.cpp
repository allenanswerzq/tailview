#include "pointerwarp.h"

#include <QGuiApplication>
#include <QWindow>
#include <private/qhighdpiscaling_p.h>
#include <qpa/qplatformnativeinterface.h>

#include <wayland-client.h>

#include <cstring>

#include "pointer-warp-v1-client-protocol.h"

struct PointerWarp::Listener {
    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
        auto *self = static_cast<PointerWarp *>(data);
        if (!self->m_warp && std::strcmp(interface, wp_pointer_warp_v1_interface.name) == 0)
            self->m_warp = static_cast<wp_pointer_warp_v1 *>(
                wl_registry_bind(registry, name, &wp_pointer_warp_v1_interface, 1));
    }
    static void globalRemove(void *, wl_registry *, uint32_t) {}

    static void enter(void *data, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t) {
        static_cast<PointerWarp *>(data)->m_serial = serial;
    }
    static void leave(void *data, wl_pointer *, uint32_t, wl_surface *) {
        static_cast<PointerWarp *>(data)->m_serial = 0;
    }
    static void motion(void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {}
    static void button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void axis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
    static void frame(void *, wl_pointer *) {}
    static void axisSource(void *, wl_pointer *, uint32_t) {}
    static void axisStop(void *, wl_pointer *, uint32_t, uint32_t) {}
    static void axisDiscrete(void *, wl_pointer *, uint32_t, int32_t) {}
    static void axisValue120(void *, wl_pointer *, uint32_t, int32_t) {}
    static void axisRelativeDirection(void *, wl_pointer *, uint32_t, uint32_t) {}
#ifdef WL_POINTER_WARP_SINCE_VERSION
    static void warped(void *, wl_pointer *, wl_fixed_t, wl_fixed_t) {}
#endif
};

PointerWarp::PointerWarp(QWindow *window) : m_window(window) {
    auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!wayland || !wayland->display() || !wayland->seat())
        return;
    // A queue of its own, so nothing here dispatches Qt's events out of turn.
    m_display = wayland->display();
    m_queue = wl_display_create_queue(m_display);
    auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(m_display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), m_queue);
    wl_registry *registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener globals = {Listener::global, Listener::globalRemove};
    wl_registry_add_listener(registry, &globals, this);
    wl_display_roundtrip_queue(m_display, m_queue);
    wl_registry_destroy(registry);
    if (!m_warp)
        return;
    auto *seat = static_cast<wl_seat *>(wl_proxy_create_wrapper(wayland->seat()));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(seat), m_queue);
    m_pointer = wl_seat_get_pointer(seat);
    wl_proxy_wrapper_destroy(seat);
    static const wl_pointer_listener listener = [] {
        // By name: how many there are depends on libwayland's version.
        wl_pointer_listener to = {};
        to.enter = Listener::enter;
        to.leave = Listener::leave;
        to.motion = Listener::motion;
        to.button = Listener::button;
        to.axis = Listener::axis;
        to.frame = Listener::frame;
        to.axis_source = Listener::axisSource;
        to.axis_stop = Listener::axisStop;
        to.axis_discrete = Listener::axisDiscrete;
        to.axis_value120 = Listener::axisValue120;
        to.axis_relative_direction = Listener::axisRelativeDirection;
#ifdef WL_POINTER_WARP_SINCE_VERSION
        to.warp = Listener::warped;
#endif
        return to;
    }();
    wl_pointer_add_listener(m_pointer, &listener, this);
    wl_display_flush(m_display);
}

PointerWarp::~PointerWarp() {
    if (m_pointer) {
        if (wl_pointer_get_version(m_pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
            wl_pointer_release(m_pointer);
        else
            wl_pointer_destroy(m_pointer);
    }
    if (m_warp)
        wp_pointer_warp_v1_destroy(m_warp);
    if (m_queue) {
        wl_display_flush(m_display);
        wl_event_queue_destroy(m_queue);
    }
}

bool PointerWarp::warp(const QPointF &at) {
    if (!m_warp || !m_pointer || !m_window)
        return false;
    wl_display_dispatch_queue_pending(m_display, m_queue);
    auto *surface = static_cast<wl_surface *>(
        QGuiApplication::platformNativeInterface()->nativeResourceForWindow("surface", m_window));
    uint32_t serial = m_serial;
    if (serial == 0)
        serial = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>()->lastInputSerial();
    if (!surface || serial == 0)
        return false;
    const QMargins frame = m_window->frameMargins();
    const QPointF on = QHighDpi::toNativeLocalPosition(at + QPointF(frame.left(), frame.top()), m_window);
    wp_pointer_warp_v1_warp_pointer(m_warp, surface, m_pointer, wl_fixed_from_double(on.x()),
                                    wl_fixed_from_double(on.y()), serial);
    wl_display_flush(m_display);
    return true;
}
