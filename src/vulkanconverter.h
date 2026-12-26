#pragma once

// A ScreenConverter that works through Vulkan, with a shader of its own: for
// a GPU that VA-API can't encode on, like NVIDIA's. It keeps the GPU open from
// one screen size to the next, as opening it takes some makers' drivers most
// of a second.

#include "screenconverter.h"

#include <memory>

class VulkanConverter : public ScreenConverter {
public:
    VulkanConverter();
    ~VulkanConverter() override;

    bool open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) override;
    void close() override;
    AVBufferRef *frames() const override;
    AVFrame *convert(const ScreenBuffer &picture) override;
    QSize limit(VideoCodec codec) const override;
    std::vector<uint64_t> layouts(uint32_t format) const override;

private:
    struct Private;
    std::unique_ptr<Private> d;
};
