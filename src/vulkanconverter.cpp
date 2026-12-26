#include "vulkanconverter.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <drm_fourcc.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

// Its functions come from the library FFmpeg opened, so a computer without
// Vulkan still runs this.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

#include "nv12-shader.h"

namespace {

// The shader's own: how many colors across and down one group of it makes.
constexpr uint32_t kGroup = 8;
// The desktop draws a copy in milliseconds.
constexpr int kDrawnLimitMs = 1000;

struct Sizes {
    int32_t width;
    int32_t height;
    int32_t across;
    int32_t down;
    int32_t flip;
};

VkFormat vulkanFormat(uint32_t format) {
    switch (format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888: return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888: return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_XRGB2101010: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case DRM_FORMAT_XBGR2101010: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

} // namespace

#define INSTANCE_FUNCTIONS(X)                                                                                          \
    X(vkGetDeviceProcAddr)                                                                                             \
    X(vkGetPhysicalDeviceFormatProperties2)                                                                            \
    X(vkGetPhysicalDeviceImageFormatProperties2)                                                                       \
    X(vkGetPhysicalDeviceVideoCapabilitiesKHR)

#define DEVICE_FUNCTIONS(X)                                                                                            \
    X(vkGetDeviceQueue2)                                                                                               \
    X(vkDeviceWaitIdle)                                                                                                \
    X(vkCreateShaderModule)                                                                                            \
    X(vkDestroyShaderModule)                                                                                           \
    X(vkCreateSampler)                                                                                                 \
    X(vkDestroySampler)                                                                                                \
    X(vkCreateDescriptorSetLayout)                                                                                     \
    X(vkDestroyDescriptorSetLayout)                                                                                    \
    X(vkCreatePipelineLayout)                                                                                          \
    X(vkDestroyPipelineLayout)                                                                                         \
    X(vkCreateComputePipelines)                                                                                        \
    X(vkDestroyPipeline)                                                                                               \
    X(vkCreateDescriptorPool)                                                                                          \
    X(vkDestroyDescriptorPool)                                                                                         \
    X(vkAllocateDescriptorSets)                                                                                        \
    X(vkUpdateDescriptorSets)                                                                                          \
    X(vkCreateCommandPool)                                                                                             \
    X(vkDestroyCommandPool)                                                                                            \
    X(vkAllocateCommandBuffers)                                                                                        \
    X(vkBeginCommandBuffer)                                                                                            \
    X(vkEndCommandBuffer)                                                                                              \
    X(vkCmdPipelineBarrier2)                                                                                           \
    X(vkCmdBindPipeline)                                                                                               \
    X(vkCmdBindDescriptorSets)                                                                                         \
    X(vkCmdPushConstants)                                                                                              \
    X(vkCmdDispatch)                                                                                                   \
    X(vkQueueSubmit2)                                                                                                  \
    X(vkCreateFence)                                                                                                   \
    X(vkDestroyFence)                                                                                                  \
    X(vkResetFences)                                                                                                   \
    X(vkWaitForFences)                                                                                                 \
    X(vkCreateImage)                                                                                                   \
    X(vkDestroyImage)                                                                                                  \
    X(vkGetImageMemoryRequirements)                                                                                    \
    X(vkGetMemoryFdPropertiesKHR)                                                                                      \
    X(vkAllocateMemory)                                                                                                \
    X(vkFreeMemory)                                                                                                    \
    X(vkBindImageMemory)                                                                                               \
    X(vkCreateImageView)                                                                                               \
    X(vkDestroyImageView)

struct VulkanConverter::Private {
    // A dmabuf the desktop copies the screen into, as this GPU reads it. The
    // desktop has a few and fills them in turn, so each is taken in once.
    struct Screen {
        ino_t buffer = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };

    // The GPU, and the render node it was opened at.
    AVBufferRef *gpu = nullptr;
    QString node;
    AVVulkanDeviceContext *vulkan = nullptr;
    VkDevice device = VK_NULL_HANDLE;

    std::vector<Screen> screens;
    // The converted frames.
    AVBufferRef *converted = nullptr;

    Sizes sizes = {};

    uint32_t family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkCommandPool commands = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

#define DECLARE(name) PFN_##name name = nullptr;
    INSTANCE_FUNCTIONS(DECLARE)
    DEVICE_FUNCTIONS(DECLARE)
#undef DECLARE

    bool load() {
        bool all = true;
#define LOAD(name)                                                                                                     \
    name = reinterpret_cast<PFN_##name>(vulkan->get_proc_addr(vulkan->inst, #name));                                   \
    all = all && name;
        INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
        if (!vkGetDeviceProcAddr)
            return false;
#define LOAD(name)                                                                                                     \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));                                           \
    all = all && name;
        DEVICE_FUNCTIONS(LOAD)
#undef LOAD
        return all;
    }

    void forget() {
        release();
        av_buffer_unref(&gpu);
        *this = Private();
    }

    // Shaders run on a queue of their own where the GPU has one, so a picture
    // needn't wait behind what a game draws.
    bool pickQueue() {
        const AVVulkanDeviceQueueFamily *best = nullptr;
        for (int i = 0; i < vulkan->nb_qf; ++i) {
            const AVVulkanDeviceQueueFamily &one = vulkan->qf[i];
            if (one.num > 0 && (one.flags & VK_QUEUE_COMPUTE_BIT)
                && (!best || ((best->flags & VK_QUEUE_GRAPHICS_BIT) && !(one.flags & VK_QUEUE_GRAPHICS_BIT))))
                best = &one;
        }
        if (!best)
            return false;
        family = uint32_t(best->idx);
        VkDeviceQueueInfo2 info = {};
        info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2;
        info.flags = vulkan->queue_flags;
        info.queueFamilyIndex = family;
        vkGetDeviceQueue2(device, &info, &queue);
        return queue != VK_NULL_HANDLE;
    }

    VkResult makePipeline() {
        VkSamplerCreateInfo smooth = {};
        smooth.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        smooth.magFilter = smooth.minFilter = VK_FILTER_LINEAR;
        smooth.addressModeU = smooth.addressModeV = smooth.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkResult result = vkCreateSampler(device, &smooth, nullptr, &sampler);
        if (result != VK_SUCCESS)
            return result;

        VkDescriptorSetLayoutBinding bindings[3] = {};
        for (uint32_t i = 0; i < 3; ++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType =
                i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        bindings[0].pImmutableSamplers = &sampler;
        VkDescriptorSetLayoutCreateInfo sets = {};
        sets.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        sets.bindingCount = 3;
        sets.pBindings = bindings;
        result = vkCreateDescriptorSetLayout(device, &sets, nullptr, &setLayout);
        if (result != VK_SUCCESS)
            return result;

        const VkPushConstantRange constants = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Sizes)};
        VkPipelineLayoutCreateInfo layouts = {};
        layouts.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layouts.setLayoutCount = 1;
        layouts.pSetLayouts = &setLayout;
        layouts.pushConstantRangeCount = 1;
        layouts.pPushConstantRanges = &constants;
        result = vkCreatePipelineLayout(device, &layouts, nullptr, &layout);
        if (result != VK_SUCCESS)
            return result;

        VkShaderModuleCreateInfo shader = {};
        shader.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shader.codeSize = sizeof nv12_shader;
        shader.pCode = nv12_shader;
        VkShaderModule module = VK_NULL_HANDLE;
        result = vkCreateShaderModule(device, &shader, nullptr, &module);
        if (result != VK_SUCCESS)
            return result;
        VkComputePipelineCreateInfo pipelines = {};
        pipelines.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipelines.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipelines.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelines.stage.module = module;
        pipelines.stage.pName = "main";
        pipelines.layout = layout;
        result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelines, nullptr, &pipeline);
        vkDestroyShaderModule(device, module, nullptr);
        return result;
    }

    VkResult makeCommands() {
        const VkDescriptorPoolSize kinds[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                               {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}};
        VkDescriptorPoolCreateInfo pool = {};
        pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pool.maxSets = 1;
        pool.poolSizeCount = 2;
        pool.pPoolSizes = kinds;
        VkResult result = vkCreateDescriptorPool(device, &pool, nullptr, &descriptors);
        if (result != VK_SUCCESS)
            return result;
        VkDescriptorSetAllocateInfo one = {};
        one.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        one.descriptorPool = descriptors;
        one.descriptorSetCount = 1;
        one.pSetLayouts = &setLayout;
        result = vkAllocateDescriptorSets(device, &one, &set);
        if (result != VK_SUCCESS)
            return result;

        VkCommandPoolCreateInfo recorder = {};
        recorder.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        recorder.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        recorder.queueFamilyIndex = family;
        result = vkCreateCommandPool(device, &recorder, nullptr, &commands);
        if (result != VK_SUCCESS)
            return result;
        VkCommandBufferAllocateInfo buffer = {};
        buffer.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        buffer.commandPool = commands;
        buffer.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        buffer.commandBufferCount = 1;
        result = vkAllocateCommandBuffers(device, &buffer, &command);
        if (result != VK_SUCCESS)
            return result;
        VkFenceCreateInfo done = {};
        done.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        return vkCreateFence(device, &done, nullptr, &fence);
    }

    VkResult view(VkImage of, VkFormat as, VkImageAspectFlags part, VkImageUsageFlags use, VkImageView *out) {
        VkImageViewUsageCreateInfo usage = {};
        usage.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        usage.usage = use;
        VkImageViewCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        info.pNext = &usage;
        info.image = of;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = as;
        info.subresourceRange = {part, 0, 1, 0, 1};
        return vkCreateImageView(device, &info, nullptr, out);
    }

    // Takes in a dmabuf, or finds it taken in already. What another GPU made
    // lies in the computer's memory rather than this one's, which FFmpeg's own
    // way in won't have.
    VkResult takeIn(const ScreenBuffer &picture, Screen *out) {
        struct stat about = {};
        if (fstat(picture.fd, &about) < 0)
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        for (const Screen &screen : screens) {
            if (screen.buffer == about.st_ino) {
                *out = screen;
                return VK_SUCCESS;
            }
        }
        Screen screen;
        screen.buffer = about.st_ino;
        const VkResult result = import(picture, &screen);
        // Released with the rest, whether or not it worked out.
        screens.push_back(screen);
        *out = screen;
        return result;
    }

    VkResult import(const ScreenBuffer &picture, Screen *screen) {
        const VkFormat format = vulkanFormat(picture.format);
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT laid = {};
        laid.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
        laid.drmFormatModifier = picture.modifier;
        laid.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkPhysicalDeviceExternalImageFormatInfo from = {};
        from.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        from.pNext = &laid;
        from.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkPhysicalDeviceImageFormatInfo2 wanted = {};
        wanted.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        wanted.pNext = &from;
        wanted.format = format;
        wanted.type = VK_IMAGE_TYPE_2D;
        wanted.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        wanted.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageFormatProperties2 can = {};
        can.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        VkResult result = vkGetPhysicalDeviceImageFormatProperties2(vulkan->phys_dev, &wanted, &can);
        if (result != VK_SUCCESS)
            return result;

        VkSubresourceLayout plane = {};
        plane.offset = picture.offset;
        plane.rowPitch = picture.stride;
        VkImageDrmFormatModifierExplicitCreateInfoEXT layouts = {};
        layouts.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        layouts.drmFormatModifier = picture.modifier;
        layouts.drmFormatModifierPlaneCount = 1;
        layouts.pPlaneLayouts = &plane;
        VkExternalMemoryImageCreateInfo shared = {};
        shared.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        shared.pNext = &layouts;
        shared.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &shared;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {uint32_t(picture.size.width()), uint32_t(picture.size.height()), 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        result = vkCreateImage(device, &info, nullptr, &screen->image);
        if (result != VK_SUCCESS)
            return result;

        VkMemoryRequirements needs = {};
        vkGetImageMemoryRequirements(device, screen->image, &needs);
        VkMemoryFdPropertiesKHR offers = {};
        offers.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        result = vkGetMemoryFdPropertiesKHR(device, from.handleType, picture.fd, &offers);
        if (result != VK_SUCCESS)
            return result;
        // Any kind of memory will do: it is only read.
        const uint32_t kinds = offers.memoryTypeBits & needs.memoryTypeBits;
        if (!kinds)
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        VkMemoryDedicatedAllocateInfo whole = {};
        whole.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        whole.image = screen->image;
        VkImportMemoryFdInfoKHR dmabuf = {};
        dmabuf.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        dmabuf.pNext = &whole;
        dmabuf.handleType = from.handleType;
        // The driver keeps the one it gets.
        dmabuf.fd = dup(picture.fd);
        VkMemoryAllocateInfo memory = {};
        memory.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        memory.pNext = &dmabuf;
        memory.allocationSize = needs.size;
        memory.memoryTypeIndex = uint32_t(__builtin_ctz(kinds));
        result = vkAllocateMemory(device, &memory, nullptr, &screen->memory);
        if (result != VK_SUCCESS) {
            ::close(dmabuf.fd);
            return result;
        }
        result = vkBindImageMemory(device, screen->image, screen->memory, 0);
        if (result != VK_SUCCESS)
            return result;
        return view(screen->image, format, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, &screen->view);
    }

    // Converts on the GPU and waits for it.
    VkResult run(const ScreenBuffer &picture, AVVkFrame *to) {
        Screen from;
        VkResult result = takeIn(picture, &from);
        if (result != VK_SUCCESS)
            return result;
        // Another GPU may still be drawing into it.
        pollfd drawn = {picture.fd, POLLIN, 0};
        poll(&drawn, 1, kDrawnLimitMs);

        // Where the color is an image of its own next to the brightness.
        const bool apart = to->img[1] != VK_NULL_HANDLE;
        VkImageView views[2] = {};
        result = view(to->img[0], VK_FORMAT_R8_UNORM, apart ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT,
                      VK_IMAGE_USAGE_STORAGE_BIT, &views[0]);
        if (result == VK_SUCCESS)
            result = view(to->img[apart ? 1 : 0], VK_FORMAT_R8G8_UNORM,
                          apart ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, VK_IMAGE_USAGE_STORAGE_BIT,
                          &views[1]);
        if (result == VK_SUCCESS)
            result = record(from, to, apart, views);
        if (result == VK_SUCCESS)
            result = submit(to, apart);
        for (VkImageView one : views)
            vkDestroyImageView(device, one, nullptr);
        return result;
    }

    VkResult record(const Screen &from, AVVkFrame *to, bool apart, const VkImageView views[2]) {
        const VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, from.view, VK_IMAGE_LAYOUT_GENERAL},
                                                 {VK_NULL_HANDLE, views[0], VK_IMAGE_LAYOUT_GENERAL},
                                                 {VK_NULL_HANDLE, views[1], VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[3] = {};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType =
                i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

        VkCommandBufferBeginInfo begin = {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult result = vkBeginCommandBuffer(command, &begin);
        if (result != VK_SUCCESS)
            return result;

        VkImageMemoryBarrier2 barriers[3] = {};
        for (VkImageMemoryBarrier2 &barrier : barriers) {
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        // The screen comes from the desktop, and goes back to it after.
        VkImageMemoryBarrier2 &screen = barriers[0];
        screen.image = from.image;
        screen.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        screen.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        screen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        screen.dstQueueFamilyIndex = family;
        const int parts = apart ? 2 : 1;
        for (int i = 0; i < parts; ++i) {
            barriers[1 + i].image = to->img[i];
            to->layout[i] = VK_IMAGE_LAYOUT_GENERAL;
            to->access[i] = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        VkDependencyInfo between = {};
        between.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        between.imageMemoryBarrierCount = uint32_t(1 + parts);
        between.pImageMemoryBarriers = barriers;
        vkCmdPipelineBarrier2(command, &between);

        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof sizes, &sizes);
        const auto groups = [](int pixels) { return (uint32_t(pixels) / 2 + kGroup - 1) / kGroup; };
        vkCmdDispatch(command, groups(sizes.width), groups(sizes.height), 1);

        std::swap(screen.srcStageMask, screen.dstStageMask);
        std::swap(screen.srcAccessMask, screen.dstAccessMask);
        std::swap(screen.srcQueueFamilyIndex, screen.dstQueueFamilyIndex);
        between.imageMemoryBarrierCount = 1;
        vkCmdPipelineBarrier2(command, &between);
        return vkEndCommandBuffer(command);
    }

    VkResult submit(AVVkFrame *to, bool apart) {
        VkSemaphoreSubmitInfo before[2] = {};
        VkSemaphoreSubmitInfo after[2] = {};
        const int parts = apart ? 2 : 1;
        for (int i = 0; i < parts; ++i) {
            before[i].sType = after[i].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            before[i].semaphore = after[i].semaphore = to->sem[i];
            before[i].stageMask = after[i].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            before[i].value = to->sem_value[i];
            after[i].value = ++to->sem_value[i];
        }
        VkCommandBufferSubmitInfo work = {};
        work.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        work.commandBuffer = command;
        VkSubmitInfo2 info = {};
        info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        info.waitSemaphoreInfoCount = info.signalSemaphoreInfoCount = uint32_t(parts);
        info.pWaitSemaphoreInfos = before;
        info.pSignalSemaphoreInfos = after;
        info.commandBufferInfoCount = 1;
        info.pCommandBufferInfos = &work;
        VkResult result = vkResetFences(device, 1, &fence);
        if (result == VK_SUCCESS)
            result = vkQueueSubmit2(queue, 1, &info, fence);
        if (result == VK_SUCCESS)
            result = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        return result;
    }

    // Everything but the GPU.
    void release() {
        if (sampler) {
            vkDeviceWaitIdle(device);
            for (const Screen &screen : screens) {
                vkDestroyImageView(device, screen.view, nullptr);
                vkDestroyImage(device, screen.image, nullptr);
                vkFreeMemory(device, screen.memory, nullptr);
            }
            vkDestroyFence(device, fence, nullptr);
            vkDestroyCommandPool(device, commands, nullptr);
            vkDestroyDescriptorPool(device, descriptors, nullptr);
            vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
            vkDestroySampler(device, sampler, nullptr);
        }
        screens.clear();
        fence = VK_NULL_HANDLE;
        commands = VK_NULL_HANDLE;
        descriptors = VK_NULL_HANDLE;
        pipeline = VK_NULL_HANDLE;
        layout = VK_NULL_HANDLE;
        setLayout = VK_NULL_HANDLE;
        sampler = VK_NULL_HANDLE;
        av_buffer_unref(&converted);
    }
};

VulkanConverter::VulkanConverter() : d(std::make_unique<Private>()) {}

VulkanConverter::~VulkanConverter() {
    d->forget();
}

void VulkanConverter::close() {
    d->release();
}

AVBufferRef *VulkanConverter::frames() const {
    return d->converted;
}

bool VulkanConverter::open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) {
    close();
    if (vulkanFormat(format) == VK_FORMAT_UNDEFINED)
        return failFormat(format);

    int result = 0;
    if (!d->gpu || d->node != renderNode) {
        d->forget();
        AVBufferRef *drm = nullptr;
        result = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, renderNode.toUtf8().constData(), nullptr, 0);
        if (result < 0)
            return fail(QStringLiteral("Can't open %1: %2").arg(renderNode, reason(result)));
        result = av_hwdevice_ctx_create_derived(&d->gpu, AV_HWDEVICE_TYPE_VULKAN, drm, 0);
        av_buffer_unref(&drm);
        if (result < 0)
            return fail(QStringLiteral("Vulkan doesn't work on %1: %2").arg(renderNode, reason(result)));
        d->vulkan = static_cast<AVVulkanDeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(d->gpu->data)->hwctx);
        d->device = d->vulkan->act_dev;
        if (!d->load() || !d->pickQueue()) {
            d->forget();
            return fail(QStringLiteral("Vulkan can't share buffers, run shaders, or encode on %1.").arg(renderNode));
        }
        d->node = renderNode;
    }
    d->converted = av_hwframe_ctx_alloc(d->gpu);
    if (!d->converted)
        return fail(QStringLiteral("Out of memory."));
    auto *converted = reinterpret_cast<AVHWFramesContext *>(d->converted->data);
    converted->format = AV_PIX_FMT_VULKAN;
    converted->sw_format = AV_PIX_FMT_NV12;
    converted->width = output.width();
    converted->height = output.height();
    // FFmpeg makes pictures that a shader writes and the encoder reads.
    // NVIDIA's driver doesn't list the two together, but takes them.
    result = av_hwframe_ctx_init(d->converted);
    if (result < 0)
        return fail(QStringLiteral("Vulkan can't make video pictures on this GPU: %1").arg(reason(result)));

    // As many looks at the screen for a pixel as it covers of the screen's.
    const auto looks = [](int from, int to) { return std::max(1, int(std::ceil(double(from) / to - 0.01))); };
    d->sizes = {output.width(), output.height(), looks(source.width(), output.width()),
                looks(source.height(), output.height()), flip};
    VkResult made = d->makePipeline();
    if (made == VK_SUCCESS)
        made = d->makeCommands();
    return made == VK_SUCCESS || fail(QStringLiteral("Vulkan can't set up the conversion (%1).").arg(int(made)));
}

AVFrame *VulkanConverter::convert(const ScreenBuffer &picture) {
    AVFrame *converted = av_frame_alloc();
    if (!converted) {
        fail(QStringLiteral("Out of memory."));
        return nullptr;
    }
    const int result = av_hwframe_get_buffer(d->converted, converted, 0);
    VkResult ran = VK_SUCCESS;
    if (result < 0)
        fail(QStringLiteral("Vulkan has no picture to convert into: %1").arg(reason(result)));
    else if (ran = d->run(picture, reinterpret_cast<AVVkFrame *>(converted->data[0])); ran != VK_SUCCESS)
        fail(QStringLiteral("Vulkan can't convert the screen (%1).").arg(int(ran)));
    if (result < 0 || ran != VK_SUCCESS)
        av_frame_free(&converted);
    if (converted) {
        converted->colorspace = AVCOL_SPC_BT709;
        converted->color_range = AVCOL_RANGE_MPEG;
    }
    return converted;
}

std::vector<uint64_t> VulkanConverter::layouts(uint32_t format) const {
    if (!d->gpu)
        return {};
    VkDrmFormatModifierPropertiesListEXT list = {};
    list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    VkFormatProperties2 about = {};
    about.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    about.pNext = &list;
    d->vkGetPhysicalDeviceFormatProperties2(d->vulkan->phys_dev, vulkanFormat(format), &about);
    std::vector<VkDrmFormatModifierPropertiesEXT> each(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = each.data();
    d->vkGetPhysicalDeviceFormatProperties2(d->vulkan->phys_dev, vulkanFormat(format), &about);
    std::vector<uint64_t> found;
    // One plane is all a ScreenBuffer has.
    for (const VkDrmFormatModifierPropertiesEXT &one : each)
        if (one.drmFormatModifierPlaneCount == 1 && (one.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            found.push_back(one.drmFormatModifier);
    return found;
}

QSize VulkanConverter::limit(VideoCodec codec) const {
    if (!d->gpu)
        return {};
    VkVideoEncodeH265ProfileInfoKHR h265 = {};
    h265.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR;
    h265.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
    VkVideoEncodeH264ProfileInfoKHR h264 = {};
    h264.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR;
    h264.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    VkVideoProfileInfoKHR profile = {};
    profile.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    profile.lumaBitDepth = profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkVideoEncodeH265CapabilitiesKHR h265Can = {};
    h265Can.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR;
    VkVideoEncodeH264CapabilitiesKHR h264Can = {};
    h264Can.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR;
    VkVideoEncodeCapabilitiesKHR encodes = {};
    encodes.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
    VkVideoCapabilitiesKHR can = {};
    can.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    can.pNext = &encodes;
    if (codec == VideoCodec::H265) {
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        profile.pNext = &h265;
        encodes.pNext = &h265Can;
    } else {
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        profile.pNext = &h264;
        encodes.pNext = &h264Can;
    }
    if (d->vkGetPhysicalDeviceVideoCapabilitiesKHR(d->vulkan->phys_dev, &profile, &can) != VK_SUCCESS)
        return {};
    return {int(can.maxCodedExtent.width), int(can.maxCodedExtent.height)};
}
