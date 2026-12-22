#include "shortcutinhibitor.h"

#include <QGuiApplication>
#include <QWindow>
#include <qpa/qplatformnativeinterface.h>

#include <wayland-client.h>

#include <cstring>

#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"

namespace {

void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
    auto **manager = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 **>(data);
    if (!*manager && std::strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0)
        *manager = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 *>(
            wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
}

void globalRemove(void *, wl_registry *, uint32_t) {}

const wl_registry_listener registryListener = {global, globalRemove};

} // namespace

ShortcutInhibitor::ShortcutInhibitor(QWindow *window) : m_window(window) {}

ShortcutInhibitor::~ShortcutInhibitor() {
    setActive(false);
    if (m_manager)
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(m_manager);
    if (m_queue)
        wl_event_queue_destroy(m_queue);
}

bool ShortcutInhibitor::bind() {
    if (m_tried)
        return m_manager;
    m_tried = true;
    auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!wayland || !wayland->display())
        return false;
    // A queue of its own, so the round trip here never dispatches Qt's
    // events out of turn.
    wl_display *display = wayland->display();
    m_queue = wl_display_create_queue(display);
    auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), m_queue);
    wl_registry *registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    wl_registry_add_listener(registry, &registryListener, &m_manager);
    wl_display_roundtrip_queue(display, m_queue);
    wl_registry_destroy(registry);
    return m_manager;
}

void ShortcutInhibitor::setActive(bool active) {
    if (active == (m_inhibitor != nullptr))
        return;
    auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!active) {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(m_inhibitor);
        m_inhibitor = nullptr;
        if (wayland)
            wl_display_flush(wayland->display());
        return;
    }
    if (!m_window || !bind() || !wayland || !wayland->seat())
        return;
    auto *surface = static_cast<wl_surface *>(
        QGuiApplication::platformNativeInterface()->nativeResourceForWindow("surface", m_window));
    if (!surface)
        return;
    m_inhibitor = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(m_manager, surface, wayland->seat());
    wl_display_flush(wayland->display());
}
