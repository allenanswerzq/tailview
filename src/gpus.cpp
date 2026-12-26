#include "gpus.h"

#include <QDir>
#include <QHash>

#include <algorithm>
#include <cstring>
#include <vector>

#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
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

struct About {
    QString name;
    bool card = false;
};

// Every maker's driver tells Vulkan the same way what its GPU is, so that is
// who to ask. By render node; empty on a computer without Vulkan.
QHash<QString, About> askVulkan() {
    QHash<QString, About> found;
    void *library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library)
        return found;
    const auto find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
    const auto create =
        find ? reinterpret_cast<PFN_vkCreateInstance>(find(nullptr, "vkCreateInstance")) : nullptr;
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create && create(&info, nullptr, &instance) == VK_SUCCESS) {
        const auto list =
            reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(find(instance, "vkEnumeratePhysicalDevices"));
        const auto describe =
            reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(find(instance, "vkGetPhysicalDeviceProperties2"));
        uint32_t count = 0;
        std::vector<VkPhysicalDevice> devices;
        if (list(instance, &count, nullptr) == VK_SUCCESS) {
            devices.resize(count);
            if (list(instance, &count, devices.data()) < VK_SUCCESS)
                count = 0;
            devices.resize(count);
        }
        for (VkPhysicalDevice device : devices) {
            VkPhysicalDeviceDrmPropertiesEXT node = {};
            node.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 about = {};
            about.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            about.pNext = &node;
            describe(device, &about);
            if (!node.hasRender)
                continue;
            for (const QString &path : nodes()) {
                struct stat file = {};
                if (stat(path.toUtf8().constData(), &file) == 0
                    && file.st_rdev == makedev(unsigned(node.renderMajor), unsigned(node.renderMinor)))
                    found.insert(path, {QString::fromUtf8(about.properties.deviceName),
                                        about.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU});
            }
        }
        reinterpret_cast<PFN_vkDestroyInstance>(find(instance, "vkDestroyInstance"))(instance, nullptr);
    }
    dlclose(library);
    return found;
}

// With a single GPU there is nothing to choose, so nothing to ask: the drivers
// would stay in memory for it.
const QHash<QString, About> &described() {
    static const QHash<QString, About> found = nodes().size() > 1 ? askVulkan() : QHash<QString, About>();
    return found;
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

QStringList gpus::cardsFirst() {
    QStringList paths = all();
    std::stable_partition(paths.begin(), paths.end(), [](const QString &path) { return described().value(path).card; });
    return paths;
}

QString gpus::name(const QString &node) {
    return described().value(node).name;
}
