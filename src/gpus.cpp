#include "gpus.h"

#include <QDir>

#include <cstring>

#include <sys/types.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xf86drm.h>

#include "linux-dmabuf-v1-client-protocol.h"

namespace {

// The desktop names the GPU it draws on in what it says of GPU buffers.
struct Question {
    zwp_linux_dmabuf_v1 *dmabuf = nullptr;
    dev_t device = 0;

    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
        auto *self = static_cast<Question *>(data);
        if (!self->dmabuf && version >= 4 && std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0)
            self->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
                wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 4));
    }
    static void globalRemove(void *, wl_registry *, uint32_t) {}

    static void done(void *, zwp_linux_dmabuf_feedback_v1 *) {}
    static void table(void *, zwp_linux_dmabuf_feedback_v1 *, int32_t fd, uint32_t) { ::close(fd); }
    static void mainDevice(void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *device) {
        auto *self = static_cast<Question *>(data);
        if (device->size == sizeof self->device)
            std::memcpy(&self->device, device->data, sizeof self->device);
    }
    static void trancheDone(void *, zwp_linux_dmabuf_feedback_v1 *) {}
    static void trancheDevice(void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {}
    static void trancheFormats(void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {}
    static void trancheFlags(void *, zwp_linux_dmabuf_feedback_v1 *, uint32_t) {}
};

QStringList nodes() {
    QStringList paths;
    for (const QString &name : QDir("/dev/dri").entryList({"renderD*"}, QDir::System, QDir::Name))
        paths << "/dev/dri/" + name;
    return paths;
}

QString ask() {
    wl_display *display = wl_display_connect(nullptr);
    if (!display)
        return {};
    Question question;
    wl_registry *registry = wl_display_get_registry(display);
    static const wl_registry_listener globals = {Question::global, Question::globalRemove};
    wl_registry_add_listener(registry, &globals, &question);
    wl_display_roundtrip(display);
    if (question.dmabuf) {
        zwp_linux_dmabuf_feedback_v1 *feedback = zwp_linux_dmabuf_v1_get_default_feedback(question.dmabuf);
        static const zwp_linux_dmabuf_feedback_v1_listener listener = {
            Question::done,          Question::table,          Question::mainDevice,  Question::trancheDone,
            Question::trancheDevice, Question::trancheFormats, Question::trancheFlags};
        zwp_linux_dmabuf_feedback_v1_add_listener(feedback, &listener, &question);
        wl_display_roundtrip(display);
        zwp_linux_dmabuf_feedback_v1_destroy(feedback);
        zwp_linux_dmabuf_v1_destroy(question.dmabuf);
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(display);

    // It may name the node that sets up monitors; the one that renders is
    // another of the same GPU.
    QString path;
    drmDevicePtr device = nullptr;
    if (question.device && drmGetDeviceFromDevId(question.device, 0, &device) == 0) {
        if (device->available_nodes & (1 << DRM_NODE_RENDER))
            path = QString::fromUtf8(device->nodes[DRM_NODE_RENDER]);
        drmFreeDevice(&device);
    }
    return path;
}

} // namespace

QString gpus::desktop() {
    static const QString node = [] {
        const QString said = ask();
        const QStringList known = nodes();
        return said.isEmpty() && known.size() == 1 ? known.first() : said;
    }();
    return node;
}

QStringList gpus::all() {
    QStringList paths = nodes();
    if (const QString first = desktop(); !first.isEmpty()) {
        paths.removeAll(first);
        paths.prepend(first);
    }
    return paths;
}
