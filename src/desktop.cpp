#include "desktop.h"

#include <QAbstractEventDispatcher>
#include <QSocketNotifier>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "kernelkeyboard.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

namespace {

// A position is a fraction of the display, in steps this fine.
constexpr uint32_t kExtent = 65536;
// A mouse wheel's notch, in the viewer's pixels and in Wayland's units.
constexpr double kPixelsPerNotch = 50;
constexpr double kAxisPerNotch = 15;

uint32_t nowMs() {
    return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

// DOM buttons (0 left, 1 middle, 2 right, 3 back, 4 forward) as evdev's.
uint32_t evdevButton(int button) {
    switch (button) {
    case 0: return 0x110; // BTN_LEFT
    case 1: return 0x112; // BTN_MIDDLE
    case 2: return 0x111; // BTN_RIGHT
    case 3: return 0x113; // BTN_SIDE
    case 4: return 0x114; // BTN_EXTRA
    default: return 0;
    }
}

} // namespace

struct Desktop::Private {
    struct Output {
        Private *owner = nullptr;
        uint32_t global = 0;
        wl_output *output = nullptr;
        QString connector;
        QString description;
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        int refreshMilliHz = 0;
        int transform = 0;
        bool ready = false;
    };

    Desktop *q = nullptr;
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_seat *seat = nullptr;
    uint32_t seatCapabilities = 0;
    wl_keyboard *keyboard = nullptr;
    zwlr_virtual_pointer_manager_v1 *pointers = nullptr;
    uint32_t pointersVersion = 0;
    zwp_virtual_keyboard_manager_v1 *keyboards = nullptr;
    std::vector<std::unique_ptr<Output>> outputs;
    // The desktop's keymap as XKB text, for each viewer's keyboard.
    std::string keymap;
    xkb_context *xkb = nullptr;
    QSocketNotifier *notifier = nullptr;
    QMetaObject::Connection beforeSleep;
    bool started = false;

    // Registry.
    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
        auto *self = static_cast<Private *>(data);
        const std::string_view kind(interface);
        if (kind == wl_output_interface.name && version >= 4) {
            auto output = std::make_unique<Output>();
            output->owner = self;
            output->global = name;
            output->output = static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 4));
            wl_output_add_listener(output->output, &outputListener, output.get());
            self->outputs.push_back(std::move(output));
        } else if (kind == wl_seat_interface.name && !self->seat) {
            self->seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u)));
            wl_seat_add_listener(self->seat, &seatListener, self);
        } else if (kind == zwlr_virtual_pointer_manager_v1_interface.name) {
            self->pointersVersion = std::min(version, 2u);
            self->pointers = static_cast<zwlr_virtual_pointer_manager_v1 *>(
                wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, self->pointersVersion));
        } else if (kind == zwp_virtual_keyboard_manager_v1_interface.name) {
            self->keyboards = static_cast<zwp_virtual_keyboard_manager_v1 *>(
                wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
        }
    }
    static void globalRemove(void *data, wl_registry *, uint32_t name) {
        auto *self = static_cast<Private *>(data);
        const auto gone = std::find_if(self->outputs.begin(), self->outputs.end(),
                                       [name](const auto &output) { return output->global == name; });
        if (gone == self->outputs.end())
            return;
        wl_output_release((*gone)->output);
        self->outputs.erase(gone);
        if (self->started)
            emit self->q->displaysChanged();
    }
    static constexpr wl_registry_listener registryListener = {global, globalRemove};

    // Outputs.
    static void geometry(void *data, wl_output *, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char *,
                         const char *, int32_t transform) {
        auto *output = static_cast<Output *>(data);
        output->x = x;
        output->y = y;
        output->transform = transform;
    }
    static void mode(void *data, wl_output *, uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
        auto *output = static_cast<Output *>(data);
        if (!(flags & WL_OUTPUT_MODE_CURRENT))
            return;
        output->width = width;
        output->height = height;
        output->refreshMilliHz = refresh;
    }
    static void done(void *data, wl_output *) {
        auto *output = static_cast<Output *>(data);
        output->ready = true;
        if (output->owner->started)
            emit output->owner->q->displaysChanged();
    }
    static void scale(void *, wl_output *, int32_t) {}
    static void name(void *data, wl_output *, const char *name) {
        static_cast<Output *>(data)->connector = QString::fromUtf8(name);
    }
    static void description(void *data, wl_output *, const char *description) {
        static_cast<Output *>(data)->description = QString::fromUtf8(description);
    }
    static constexpr wl_output_listener outputListener = {geometry, mode, done, scale, name, description};

    // The seat, for its keymap.
    static void capabilities(void *data, wl_seat *, uint32_t capabilities) {
        static_cast<Private *>(data)->seatCapabilities = capabilities;
    }
    static void seatName(void *, wl_seat *, const char *) {}
    static constexpr wl_seat_listener seatListener = {capabilities, seatName};

    static void keymapEvent(void *data, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
        auto *self = static_cast<Private *>(data);
        if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
            void *text = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (text != MAP_FAILED) {
                const char *begin = static_cast<const char *>(text);
                self->keymap.assign(begin, strnlen(begin, size));
                munmap(text, size);
            }
        }
        ::close(fd);
    }
    static void enter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
    static void leave(void *, wl_keyboard *, uint32_t, wl_surface *) {}
    static void keyEvent(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void modifiers(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void repeatInfo(void *, wl_keyboard *, int32_t, int32_t) {}
    static constexpr wl_keyboard_listener keyboardListener = {keymapEvent, enter, leave, keyEvent, modifiers,
                                                              repeatInfo};

    Output *find(const QString &connector) const {
        for (const auto &output : outputs) {
            if (connector.isEmpty() ? (output->x == 0 && output->y == 0) : output->connector == connector)
                return output.get();
        }
        if (connector.isEmpty() && !outputs.empty())
            return outputs.front().get();
        return nullptr;
    }

    void release() {
        QObject::disconnect(beforeSleep);
        delete notifier;
        notifier = nullptr;
        for (auto &output : outputs)
            wl_output_release(output->output);
        outputs.clear();
        if (keyboard)
            wl_keyboard_release(keyboard);
        if (pointers)
            zwlr_virtual_pointer_manager_v1_destroy(pointers);
        if (keyboards)
            zwp_virtual_keyboard_manager_v1_destroy(keyboards);
        if (seat)
            wl_seat_release(seat);
        if (registry)
            wl_registry_destroy(registry);
        if (display)
            wl_display_disconnect(display);
        keyboard = nullptr;
        pointers = nullptr;
        keyboards = nullptr;
        seat = nullptr;
        registry = nullptr;
        display = nullptr;
        if (xkb)
            xkb_context_unref(xkb);
        xkb = nullptr;
    }
};

namespace {

// One viewer's keyboard and pointer: what it holds down, so a viewer that
// goes mid-press leaves nothing stuck. Keys go on a keyboard of the kernel's
// where this user may make one, or else on the desktop's virtual keyboard.
class VirtualInput : public InputSink {
public:
    VirtualInput(wl_display *display, zwlr_virtual_pointer_v1 *pointer, std::unique_ptr<KernelKeyboard> kernel)
        : m_display(display), m_pointer(pointer), m_kernel(std::move(kernel)), m_keyboard(nullptr), m_state(nullptr) {}

    VirtualInput(wl_display *display, zwlr_virtual_pointer_v1 *pointer, zwp_virtual_keyboard_v1 *keyboard,
                 xkb_keymap *keymap)
        : m_display(display), m_pointer(pointer), m_keyboard(keyboard), m_state(keymap ? xkb_state_new(keymap) : nullptr) {
        if (keymap)
            xkb_keymap_unref(keymap);
    }

    ~VirtualInput() override {
        releaseAll();
        m_kernel.reset();
        zwlr_virtual_pointer_v1_destroy(m_pointer);
        if (m_keyboard)
            zwp_virtual_keyboard_v1_destroy(m_keyboard);
        wl_display_flush(m_display);
        if (m_state)
            xkb_state_unref(m_state);
    }

    void handle(const protocol::InputEvent &event) override {
        using Type = protocol::InputEvent::Type;
        const uint32_t time = nowMs();
        switch (event.type) {
        case Type::Move:
            moveTo(time, event.x, event.y);
            zwlr_virtual_pointer_v1_frame(m_pointer);
            break;
        case Type::ButtonDown:
        case Type::ButtonUp: {
            if (event.hasPosition)
                moveTo(time, event.x, event.y);
            const uint32_t button = evdevButton(event.button);
            const bool down = event.type == Type::ButtonDown;
            if (button && (down ? m_buttons.insert(button).second : m_buttons.erase(button) > 0))
                zwlr_virtual_pointer_v1_button(m_pointer, time, button,
                                               down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
            zwlr_virtual_pointer_v1_frame(m_pointer);
            break;
        }
        case Type::Wheel:
            if (event.hasPosition)
                moveTo(time, event.x, event.y);
            zwlr_virtual_pointer_v1_axis_source(m_pointer, event.notches ? WL_POINTER_AXIS_SOURCE_WHEEL
                                                                         : WL_POINTER_AXIS_SOURCE_FINGER);
            scroll(time, WL_POINTER_AXIS_VERTICAL_SCROLL, event.dy, event.notches);
            scroll(time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, event.dx, event.notches);
            zwlr_virtual_pointer_v1_frame(m_pointer);
            break;
        case Type::KeyDown:
        case Type::KeyUp:
            // The desktop repeats a held key by itself.
            if (event.repeat)
                return;
            key(time, protocol::evdevCode(event.code), event.type == Type::KeyDown);
            break;
        }
        wl_display_flush(m_display);
    }

    void releaseAll() override {
        const uint32_t time = nowMs();
        for (const uint32_t button : std::set<uint32_t>(m_buttons))
            zwlr_virtual_pointer_v1_button(m_pointer, time, button, WL_POINTER_BUTTON_STATE_RELEASED);
        if (!m_buttons.empty())
            zwlr_virtual_pointer_v1_frame(m_pointer);
        m_buttons.clear();
        for (const uint32_t code : std::set<uint32_t>(m_keys))
            key(time, code, false);
        wl_display_flush(m_display);
    }

    int takeFailures() override {
        return std::exchange(m_failures, 0);
    }

private:
    void moveTo(uint32_t time, double x, double y) {
        const auto scaled = [](double fraction) {
            return uint32_t(std::clamp(fraction, 0.0, 1.0) * (kExtent - 1) + 0.5);
        };
        zwlr_virtual_pointer_v1_motion_absolute(m_pointer, time, scaled(x), scaled(y), kExtent, kExtent);
    }

    void scroll(uint32_t time, uint32_t axis, double pixels, bool notches) {
        if (pixels == 0)
            return;
        if (!notches) {
            zwlr_virtual_pointer_v1_axis(m_pointer, time, axis, wl_fixed_from_double(pixels));
            return;
        }
        const double steps = pixels / kPixelsPerNotch;
        const wl_fixed_t value = wl_fixed_from_double(steps * kAxisPerNotch);
        if (steps == std::round(steps))
            zwlr_virtual_pointer_v1_axis_discrete(m_pointer, time, axis, value, int32_t(steps));
        else
            zwlr_virtual_pointer_v1_axis(m_pointer, time, axis, value);
    }

    void key(uint32_t time, uint32_t code, bool down) {
        if (!code || (down ? !m_keys.insert(code).second : m_keys.erase(code) == 0))
            return;
        if (m_kernel) {
            if (!m_kernel->key(code, down))
                ++m_failures;
            return;
        }
        zwp_virtual_keyboard_v1_key(m_keyboard, time, code,
                                    down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        if (!m_state)
            return;
        // XKB numbers keys 8 past evdev.
        xkb_state_update_key(m_state, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
        const uint32_t mods[4] = {
            xkb_state_serialize_mods(m_state, XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(m_state, XKB_STATE_MODS_LATCHED),
            xkb_state_serialize_mods(m_state, XKB_STATE_MODS_LOCKED),
            xkb_state_serialize_layout(m_state, XKB_STATE_LAYOUT_EFFECTIVE),
        };
        if (!std::equal(mods, mods + 4, m_mods)) {
            std::copy(mods, mods + 4, m_mods);
            zwp_virtual_keyboard_v1_modifiers(m_keyboard, mods[0], mods[1], mods[2], mods[3]);
        }
    }

    wl_display *m_display;
    zwlr_virtual_pointer_v1 *m_pointer;
    std::unique_ptr<KernelKeyboard> m_kernel;
    zwp_virtual_keyboard_v1 *m_keyboard;
    xkb_state *m_state;
    std::set<uint32_t> m_keys;
    std::set<uint32_t> m_buttons;
    uint32_t m_mods[4] = {0, 0, 0, 0};
    int m_failures = 0;
};

} // namespace

Desktop::Desktop(QObject *parent) : QObject(parent), d(std::make_unique<Private>()) {
    d->q = this;
}

Desktop::~Desktop() {
    d->release();
}

bool Desktop::open(QString *error) {
    const auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        d->release();
        return false;
    };
    d->display = wl_display_connect(nullptr);
    if (!d->display)
        return fail(QStringLiteral("Can't reach the desktop: no Wayland compositor answers."));
    d->registry = wl_display_get_registry(d->display);
    wl_registry_add_listener(d->registry, &Private::registryListener, d.get());
    // Once for the globals, once for what the outputs and the seat say.
    wl_display_roundtrip(d->display);
    wl_display_roundtrip(d->display);
    if (!d->seat || !d->pointers || !d->keyboards)
        return fail(QStringLiteral("The desktop doesn't let another program type and point on it "
                       "(it lacks the virtual keyboard and pointer protocols)."));
    if (d->seatCapabilities & WL_SEAT_CAPABILITY_KEYBOARD) {
        d->keyboard = wl_seat_get_keyboard(d->seat);
        wl_keyboard_add_listener(d->keyboard, &Private::keyboardListener, d.get());
        wl_display_roundtrip(d->display);
    }
    d->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!d->xkb)
        return fail(QStringLiteral("Can't load keyboard layouts."));
    if (d->keymap.empty()) {
        // No keyboard on this seat: the system's default layout, as XKB names it.
        if (xkb_keymap *keymap = xkb_keymap_new_from_names(d->xkb, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS)) {
            if (char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1)) {
                d->keymap = text;
                free(text);
            }
            xkb_keymap_unref(keymap);
        }
    }

    d->notifier = new QSocketNotifier(wl_display_get_fd(d->display), QSocketNotifier::Read, this);
    connect(d->notifier, &QSocketNotifier::activated, this, [this] {
        if (wl_display_dispatch(d->display) < 0) {
            d->notifier->setEnabled(false);
            emit lost();
        }
    });
    // Whatever came in with a reply, and whatever is still to send, before the
    // thread sleeps.
    d->beforeSleep = connect(QThread::currentThread()->eventDispatcher(), &QAbstractEventDispatcher::aboutToBlock, this,
                             [this] {
                                 if (d->display && d->notifier && d->notifier->isEnabled()) {
                                     wl_display_dispatch_pending(d->display);
                                     wl_display_flush(d->display);
                                 }
                             });
    d->started = true;
    return true;
}

QList<DisplayInfo> Desktop::displays() const {
    QList<DisplayInfo> list;
    for (const auto &output : d->outputs) {
        if (!output->ready || output->connector.isEmpty() || output->width <= 0)
            continue;
        DisplayInfo info;
        info.id = output->connector;
        info.name = output->description.isEmpty() ? output->connector : output->description;
        // A turned screen is as tall as its mode is wide.
        const bool turned = output->transform % 2 == 1;
        info.pixelWidth = turned ? output->height : output->width;
        info.pixelHeight = turned ? output->width : output->height;
        info.refreshRate = output->refreshMilliHz / 1000.0;
        info.primary = output->x == 0 && output->y == 0;
        list.append(info);
    }
    std::sort(list.begin(), list.end(), [](const DisplayInfo &a, const DisplayInfo &b) {
        return a.primary != b.primary ? a.primary : a.id < b.id;
    });
    return list;
}

std::unique_ptr<InputSink> Desktop::createInput(const QString &display) {
    if (!d->display)
        return nullptr;
    Private::Output *output = d->find(display);
    zwlr_virtual_pointer_v1 *pointer =
        output && d->pointersVersion >= 2
            ? zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(d->pointers, d->seat, output->output)
            : zwlr_virtual_pointer_manager_v1_create_virtual_pointer(d->pointers, d->seat);
    // A keyboard of the kernel's goes through whatever remaps this computer's
    // keys, as the ones typed here do; the virtual keyboard goes past it.
    if (auto kernel = KernelKeyboard::make(QStringLiteral("Tailview keyboard"))) {
        wl_display_flush(d->display);
        return std::make_unique<VirtualInput>(d->display, pointer, std::move(kernel));
    }
    zwp_virtual_keyboard_v1 *keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(d->keyboards, d->seat);

    // The keyboard types with the desktop's own keymap, handed over in a file.
    const int fd = memfd_create("tailview-keymap", MFD_CLOEXEC);
    const size_t size = d->keymap.size() + 1;
    if (fd >= 0 && write(fd, d->keymap.c_str(), size) == ssize_t(size))
        zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, uint32_t(size));
    if (fd >= 0)
        ::close(fd);
    xkb_keymap *keymap =
        xkb_keymap_new_from_string(d->xkb, d->keymap.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap)
        keymap = xkb_keymap_new_from_names(d->xkb, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    wl_display_flush(d->display);
    return std::make_unique<VirtualInput>(d->display, pointer, keyboard, keymap);
}

#include "moc_desktop.cpp"
