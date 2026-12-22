#include "kernelkeyboard.h"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "protocol.h"

namespace {

constexpr const char *kDevice = "/dev/uinput";

QString describe(int code) {
    return QStringLiteral("%1: %2").arg(QString::fromLatin1(kDevice), QString::fromLocal8Bit(std::strerror(code)));
}

} // namespace

std::unique_ptr<KernelKeyboard> KernelKeyboard::make(const QString &name, QString *error) {
    const int fd = ::open(kDevice, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = describe(errno);
        return nullptr;
    }
    // Keys only, and only the ones a viewer sends: with no buttons or axes,
    // nothing takes it for a mouse.
    bool made = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0;
    for (const quint32 code : protocol::evdevCodes())
        made = made && ioctl(fd, UI_SET_KEYBIT, int(code)) == 0;
    uinput_setup setup{};
    setup.id.bustype = BUS_VIRTUAL;
    const QByteArray utf8 = name.toUtf8().left(UINPUT_MAX_NAME_SIZE - 1);
    std::memcpy(setup.name, utf8.constData(), size_t(utf8.size()));
    made = made && ioctl(fd, UI_DEV_SETUP, &setup) == 0 && ioctl(fd, UI_DEV_CREATE) == 0;
    if (!made) {
        const int code = errno;
        ::close(fd);
        if (error)
            *error = describe(code);
        return nullptr;
    }
    return std::unique_ptr<KernelKeyboard>(new KernelKeyboard(fd));
}

bool KernelKeyboard::available(QString *error) {
    if (::access(kDevice, W_OK) == 0)
        return true;
    if (error)
        *error = describe(errno);
    return false;
}

KernelKeyboard::~KernelKeyboard() {
    ioctl(m_fd, UI_DEV_DESTROY);
    ::close(m_fd);
}

void KernelKeyboard::key(uint32_t code, bool down) {
    input_event events[2]{};
    events[0].type = EV_KEY;
    events[0].code = uint16_t(code);
    events[0].value = down ? 1 : 0;
    events[1].type = EV_SYN;
    events[1].code = SYN_REPORT;
    [[maybe_unused]] const ssize_t written = ::write(m_fd, events, sizeof events);
}
