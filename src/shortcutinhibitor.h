#pragma once

// Asks Hyprland to hand every key to the window, Super chords included,
// while the remote screen has the keyboard: the keyboard-shortcuts-inhibit
// Wayland protocol. Does nothing off Wayland or where the compositor lacks it.

class QWindow;
struct wl_event_queue;
struct zwp_keyboard_shortcuts_inhibit_manager_v1;
struct zwp_keyboard_shortcuts_inhibitor_v1;

class ShortcutInhibitor {
public:
    explicit ShortcutInhibitor(QWindow *window);
    ~ShortcutInhibitor();
    ShortcutInhibitor(const ShortcutInhibitor &) = delete;
    ShortcutInhibitor &operator=(const ShortcutInhibitor &) = delete;

    void setActive(bool active);
    bool active() const { return m_inhibitor != nullptr; }

private:
    bool bind();

    QWindow *m_window;
    bool m_tried = false;
    wl_event_queue *m_queue = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1 *m_manager = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1 *m_inhibitor = nullptr;
};
