#pragma once

// A keyboard the kernel makes for the host to type a viewer's keys on, through
// /dev/uinput. To the system it is one more keyboard plugged in, so a key
// remapper that takes every keyboard, such as Kanata or keyd, maps the
// viewer's keys as it maps the ones typed here. The desktop's virtual keyboard
// protocol hands keys to the compositor, past any remapper.

#include <QString>

#include <cstdint>
#include <memory>

class KernelKeyboard {
public:
    // Nothing, and why in error, where this user can't make one.
    static std::unique_ptr<KernelKeyboard> make(const QString &name, QString *error = nullptr);
    // Whether this user may make one, and why not in error.
    static bool available(QString *error = nullptr);

    ~KernelKeyboard();
    KernelKeyboard(const KernelKeyboard &) = delete;
    KernelKeyboard &operator=(const KernelKeyboard &) = delete;

    // An evdev key code goes down or up; false when the kernel didn't take it.
    bool key(uint32_t code, bool down);

private:
    explicit KernelKeyboard(int fd) : m_fd(fd) {}

    int m_fd;
};
