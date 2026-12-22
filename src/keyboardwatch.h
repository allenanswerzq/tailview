#pragma once

// What the compositor says about this window's keyboard focus, heard on a
// keyboard of its own. Qt follows the window's activated state, which stays on
// while a layer the desktop opens over the window (a switcher, a launcher,
// the lock screen) has the keys, so a key let go of there never reaches the
// window. Leaving says the window lost the keys; entering lists the keys held
// as it gets them back. Does nothing off Wayland.

#include <QSet>

#include <functional>

class QWindow;
struct wl_display;
struct wl_event_queue;
struct wl_keyboard;

class KeyboardWatch {
public:
    struct Handlers {
        std::function<void()> left;
        // The evdev codes of the keys held down as the window got the keys.
        std::function<void(const QSet<quint32> &held)> entered;
    };

    KeyboardWatch(QWindow *window, Handlers handlers);
    ~KeyboardWatch();
    KeyboardWatch(const KeyboardWatch &) = delete;
    KeyboardWatch &operator=(const KeyboardWatch &) = delete;

    // Hands on what the compositor said since the last call.
    void poll();

private:
    static void keymap(void *data, wl_keyboard *keyboard, uint32_t format, int32_t fd, uint32_t size);
    static void enter(void *data, wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface,
                      struct wl_array *keys);
    static void leave(void *data, wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface);
    static void key(void *data, wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state);
    static void modifiers(void *data, wl_keyboard *keyboard, uint32_t serial, uint32_t depressed, uint32_t latched,
                          uint32_t locked, uint32_t group);
    static void repeatInfo(void *data, wl_keyboard *keyboard, int32_t rate, int32_t delay);

    bool isWindow(struct wl_surface *surface) const;

    QWindow *m_window;
    Handlers m_handlers;
    wl_display *m_display = nullptr;
    wl_event_queue *m_queue = nullptr;
    wl_keyboard *m_keyboard = nullptr;
};
