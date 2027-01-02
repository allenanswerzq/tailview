#include "vulkandevice.h"

#include <QByteArray>
#include <QDir>
#include <QStandardPaths>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

namespace {

// The loader's own, since version 1.3.234.
constexpr char kLoadOnly[] = "VK_LOADER_DRIVERS_SELECT";
// What else says which drivers to load.
constexpr const char *kPicked[] = {kLoadOnly, "VK_LOADER_DRIVERS_DISABLE", "VK_DRIVER_FILES", "VK_ICD_FILENAMES"};

// To take in the screen, and to encode: no GPU without these will do.
constexpr const char *kNeeded[] = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,          VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,   VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME};
// Used where there are.
constexpr const char *kWanted[] = {VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
                                   VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME};

#define INSTANCE_FUNCTIONS(X)                                                                                          \
    X(vkDestroyInstance)                                                                                               \
    X(vkEnumeratePhysicalDevices)                                                                                      \
    X(vkEnumerateDeviceExtensionProperties)                                                                            \
    X(vkGetPhysicalDeviceProperties2)                                                                                  \
    X(vkGetPhysicalDeviceFeatures2)                                                                                    \
    X(vkGetPhysicalDeviceQueueFamilyProperties2)                                                                       \
    X(vkCreateDevice)                                                                                                  \
    X(vkDestroyDevice)

// What a GPU can do, in the list of parts Vulkan has it in.
struct Features {
    VkPhysicalDeviceFeatures2 base = {};
    VkPhysicalDeviceVulkan11Features in11 = {};
    VkPhysicalDeviceVulkan12Features in12 = {};
    VkPhysicalDeviceVulkan13Features in13 = {};
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR video = {};

    void link(bool withVideo) {
        base.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        in11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        in12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        in13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        video.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
        base.pNext = &in11;
        in11.pNext = &in12;
        in12.pNext = &in13;
        in13.pNext = withVideo ? &video : nullptr;
    }
};

// Vulkan, and the device on it. FFmpeg looks at the features and the names of
// the extensions for as long as the device lasts.
struct Opened {
    PFN_vkGetInstanceProcAddr find = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    std::vector<const char *> extensions;
    Features features;

#define DECLARE(name) PFN_##name name = nullptr;
    INSTANCE_FUNCTIONS(DECLARE)
#undef DECLARE

    Opened() = default;
    Opened(const Opened &) = delete;
    Opened &operator=(const Opened &) = delete;
    ~Opened() {
        if (device)
            vkDestroyDevice(device, nullptr);
        if (instance)
            vkDestroyInstance(instance, nullptr);
    }

    bool start() {
        // Stays loaded: it is small, and lets go of the drivers itself.
        static void *const library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (library)
            find = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
        const auto create = find ? reinterpret_cast<PFN_vkCreateInstance>(find(nullptr, "vkCreateInstance")) : nullptr;
        VkApplicationInfo app = {};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.pApplicationName = app.pEngineName = "tailview";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        info.pApplicationInfo = &app;
        if (!create || create(&info, nullptr, &instance) != VK_SUCCESS) {
            instance = VK_NULL_HANDLE;
            return false;
        }
#define LOAD(name) name = reinterpret_cast<PFN_##name>(find(instance, #name));
        INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
        return true;
    }

    // Finds the GPU at this render node.
    bool pick(const QString &renderNode) {
        struct stat file = {};
        if (stat(renderNode.toUtf8().constData(), &file) != 0)
            return false;
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> each(count);
        if (vkEnumeratePhysicalDevices(instance, &count, each.data()) < VK_SUCCESS)
            return false;
        each.resize(count);
        for (VkPhysicalDevice one : each) {
            VkPhysicalDeviceDrmPropertiesEXT node = {};
            node.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 about = {};
            about.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            about.pNext = &node;
            vkGetPhysicalDeviceProperties2(one, &about);
            if (node.hasRender && about.properties.apiVersion >= VK_API_VERSION_1_3
                && file.st_rdev == makedev(unsigned(node.renderMajor), unsigned(node.renderMinor))) {
                gpu = one;
                return true;
            }
        }
        return false;
    }

    // False when it lacks an extension there is no encoding a screen without.
    bool pickExtensions() {
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> offered(count);
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, offered.data());
        const auto has = [&offered](const char *name) {
            return std::any_of(offered.begin(), offered.end(), [name](const VkExtensionProperties &one) {
                return std::strcmp(one.extensionName, name) == 0;
            });
        };
        extensions.assign(std::begin(kNeeded), std::end(kNeeded));
        if (!std::all_of(extensions.begin(), extensions.end(), has))
            return false;
        std::copy_if(std::begin(kWanted), std::end(kWanted), std::back_inserter(extensions), has);
        return true;
    }

    // Of what the GPU can do, what FFmpeg and the shader use.
    void pickFeatures() {
        const bool maintained = std::any_of(extensions.begin(), extensions.end(), [](const char *name) {
            return std::strcmp(name, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME) == 0;
        });
        Features can;
        can.link(maintained);
        vkGetPhysicalDeviceFeatures2(gpu, &can.base);
        features.link(maintained);
        features.base.features.shaderStorageImageExtendedFormats = can.base.features.shaderStorageImageExtendedFormats;
        features.in11.samplerYcbcrConversion = can.in11.samplerYcbcrConversion;
        features.in12.timelineSemaphore = can.in12.timelineSemaphore;
        features.in13.synchronization2 = can.in13.synchronization2;
        features.video.videoMaintenance1 = can.video.videoMaintenance1;
    }

    // Two queues: one that runs the shader, best of a kind that doesn't draw,
    // so a picture needn't wait behind what a game draws, and one that encodes.
    bool pickQueues(AVVulkanDeviceContext *to) const {
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties2(gpu, &count, nullptr);
        std::vector<VkQueueFamilyProperties2> families(count);
        std::vector<VkQueueFamilyVideoPropertiesKHR> videos(count);
        for (uint32_t i = 0; i < count; ++i) {
            families[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
            families[i].pNext = &videos[i];
            videos[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        }
        vkGetPhysicalDeviceQueueFamilyProperties2(gpu, &count, families.data());
        const auto does = [&families](int family) { return families[size_t(family)].queueFamilyProperties.queueFlags; };
        int shading = -1;
        int encoding = -1;
        for (int i = 0; i < int(count); ++i) {
            if ((does(i) & VK_QUEUE_COMPUTE_BIT)
                && (shading < 0 || ((does(shading) & VK_QUEUE_GRAPHICS_BIT) && !(does(i) & VK_QUEUE_GRAPHICS_BIT))))
                shading = i;
            if (encoding < 0 && (does(i) & VK_QUEUE_VIDEO_ENCODE_BIT_KHR))
                encoding = i;
        }
        if (shading < 0 || encoding < 0)
            return false;
        to->nb_qf = 0;
        for (const int family : {shading, encoding}) {
            if (to->nb_qf > 0 && to->qf[0].idx == family)
                break;
            AVVulkanDeviceQueueFamily &one = to->qf[to->nb_qf++];
            one.idx = family;
            one.num = 1;
            one.flags = VkQueueFlagBits(does(family));
            one.video_caps = VkVideoCodecOperationFlagBitsKHR(videos[size_t(family)].videoCodecOperations);
        }
        return true;
    }

    VkResult makeDevice(const AVVulkanDeviceContext *on) {
        const float priority = 1.0F;
        std::vector<VkDeviceQueueCreateInfo> queues;
        for (int i = 0; i < on->nb_qf; ++i) {
            VkDeviceQueueCreateInfo queue = {};
            queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            queue.queueFamilyIndex = uint32_t(on->qf[i].idx);
            queue.queueCount = 1;
            queue.pQueuePriorities = &priority;
            queues.push_back(queue);
        }
        VkDeviceCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        info.pNext = &features.base;
        info.queueCreateInfoCount = uint32_t(queues.size());
        info.pQueueCreateInfos = queues.data();
        info.enabledExtensionCount = uint32_t(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        const VkResult result = vkCreateDevice(gpu, &info, nullptr, &device);
        if (result != VK_SUCCESS)
            device = VK_NULL_HANDLE;
        return result;
    }
};

} // namespace

AVBufferRef *vulkandevice::open(const QString &renderNode, QString *error) {
    const auto fail = [&](const QString &why) -> AVBufferRef * {
        *error = QStringLiteral("Vulkan doesn't work on %1: %2").arg(renderNode, why);
        return nullptr;
    };
    auto opened = std::make_unique<Opened>();
    if (!opened->start())
        return fail(QStringLiteral("it won't start."));
    if (!opened->pick(renderNode))
        return fail(QStringLiteral("no driver has this GPU."));
    AVBufferRef *made = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!made)
        return fail(QStringLiteral("out of memory."));
    auto *context = reinterpret_cast<AVHWDeviceContext *>(made->data);
    auto *vulkan = static_cast<AVVulkanDeviceContext *>(context->hwctx);
    if (!opened->pickExtensions() || !opened->pickQueues(vulkan)) {
        av_buffer_unref(&made);
        return fail(QStringLiteral("this GPU can't share buffers, run shaders, or encode."));
    }
    opened->pickFeatures();
    if (const VkResult result = opened->makeDevice(vulkan); result != VK_SUCCESS) {
        av_buffer_unref(&made);
        return fail(QStringLiteral("the GPU won't open (%1).").arg(int(result)));
    }
    vulkan->get_proc_addr = opened->find;
    vulkan->inst = opened->instance;
    vulkan->phys_dev = opened->gpu;
    vulkan->act_dev = opened->device;
    vulkan->device_features = opened->features.base;
    vulkan->enabled_dev_extensions = opened->extensions.data();
    vulkan->nb_enabled_dev_extensions = int(opened->extensions.size());
    context->user_opaque = opened.release();
    context->free = [](AVHWDeviceContext *done) { delete static_cast<Opened *>(done->user_opaque); };
    if (const int result = av_hwdevice_ctx_init(made); result < 0) {
        av_buffer_unref(&made);
        char text[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(result, text, sizeof text);
        return fail(QString::fromUtf8(text));
    }
    return made;
}

QStringList vulkandevice::drivers(const QString &renderNode) {
    for (const char *name : kPicked)
        if (qEnvironmentVariableIsSet(name))
            return {};
    QStringList files;
    for (const auto place : {QStandardPaths::GenericConfigLocation, QStandardPaths::GenericDataLocation})
        for (const QString &folder :
             QStandardPaths::locateAll(place, QStringLiteral("vulkan/icd.d"), QStandardPaths::LocateDirectory))
            files += QDir(folder).entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
    files.removeDuplicates();
    QStringList found;
    for (const QString &file : std::as_const(files)) {
        loadOnly({file});
        Opened vulkan;
        if (vulkan.start() && vulkan.pick(renderNode))
            found << file;
    }
    loadOnly({});
    return found;
}

void vulkandevice::loadOnly(const QStringList &drivers) {
    if (drivers.isEmpty())
        qunsetenv(kLoadOnly);
    else
        qputenv(kLoadOnly, drivers.join(QLatin1Char(',')).toUtf8());
}
