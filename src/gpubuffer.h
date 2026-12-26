#pragma once

// A picture's worth of a GPU's memory, which the desktop and the encoder share.

#include "screenconverter.h"

struct gbm_bo;
struct gbm_device;

class GpuBuffer {
public:
    GpuBuffer() = default;
    ~GpuBuffer();
    GpuBuffer(GpuBuffer &&other) noexcept;
    GpuBuffer &operator=(GpuBuffer &&other) noexcept;

    // Row after row where the GPU takes that, which every other one can read,
    // else in the first of these layouts that suits it.
    bool make(gbm_device *gpu, uint32_t format, QSize size, const std::vector<uint64_t> &layouts);
    const ScreenBuffer &screen() const { return m_screen; }

private:
    gbm_bo *m_memory = nullptr;
    ScreenBuffer m_screen;
};
