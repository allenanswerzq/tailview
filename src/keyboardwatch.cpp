#include "keyboardwatch.h"

#include <QGuiApplication>
#include <QWindow>
#include <qpa/qplatformnativeinterface.h>

#include <unistd.h>
#include <wayland-client.h>

KeyboardWatch::KeyboardWatch(QWindow *window, Handlers handlers) : m_window(window), m_handlers(std::move(handlers)) {
    auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!wayland || !wayland->display() || !wayland->seat() || !wayland->keyboard())
        return;
    // A queue of its own, emptied in poll(), so Qt's dispatching never runs
    // these handlers out of turn.
    m_display = wayland->display();
    m_queue = wl_display_create_queue(m_display);
    auto *seat = static_cast<wl_seat *>(wl_proxy_create_wrapper(wayland->seat()));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(seat), m_queue);
    m_keyboard = wl_seat_get_keyboard(seat);
    wl_proxy_wrapper_destroy(seat);
    static const wl_keyboard_listener listener = {keymap, enter, leave, key, modifiers, repeatInfo};
    wl_keyboard_add_listener(m_keyboard, &listener, this);
    wl_display_flush(m_display);
}

KeyboardWatch::~KeyboardWatch() {
    if (m_keyboard) {
        if (wl_keyboard_get_version(m_keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(m_keyboard);
        else
            wl_keyboard_destroy(m_keyboard);
        wl_display_flush(m_display);
    }
    if (m_queue)
        wl_event_queue_destroy(m_queue);
}

void KeyboardWatch::poll() {
    if (m_queue)
        wl_display_dispatch_queue_pending(m_display, m_queue);
}

bool KeyboardWatch::isWindow(struct wl_surface *surface) const {
    return surface && m_window &&
           surface == QGuiApplication::platformNativeInterface()->nativeResourceForWindow("surface", m_window);
}

void KeyboardWatch::keymap(void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t) {
    ::close(fd);
}

void KeyboardWatch::enter(void *data, wl_keyboard *, uint32_t, struct wl_surface *surface, struct wl_array *keys) {
    auto *self = static_cast<KeyboardWatch *>(data);
    if (!self->isWindow(surface) || !self->m_handlers.entered)
        return;
    QSet<quint32> held;
    const auto *codes = static_cast<const uint32_t *>(keys->data);
    for (size_t i = 0; i < keys->size / sizeof(uint32_t); ++i)
        held.insert(codes[i]);
    self->m_handlers.entered(held);
}

void KeyboardWatch::leave(void *data, wl_keyboard *, uint32_t, struct wl_surface *surface) {
    auto *self = static_cast<KeyboardWatch *>(data);
    if (self->isWindow(surface) && self->m_handlers.left)
        self->m_handlers.left();
}

void KeyboardWatch::key(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {}

void KeyboardWatch::modifiers(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}

void KeyboardWatch::repeatInfo(void *, wl_keyboard *, int32_t, int32_t) {}
