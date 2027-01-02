#pragma once

// A picture's worth of a GPU's memory, which the desktop and the encoder share.

#include "screenconverter.h"

struct gbm_bo;
struct gbm_device;

class GpuBuffer {
public:
    GpuBuffer() = default;
    // Takes over what another process made, and its file.
    explicit GpuBuffer(const ScreenBuffer &made) : m_screen(made) {}
    ~GpuBuffer();
    GpuBuffer(GpuBuffer &&other) noexcept;
    GpuBuffer &operator=(GpuBuffer &&other) noexcept;

    // Row after row where the GPU takes that, which every other one can read,
    // else in the first of these layouts that suits it.
    bool make(gbm_device *gpu, uint32_t format, QSize size, const std::vector<uint64_t> &layouts);
    const ScreenBuffer &screen() const { return m_screen; }
    // Has it hold a picture of this size from now on, where it has room for
    // one: row after row, a smaller picture leaves the end of each unused.
    // False, and as it was, where it hasn't, or would be mostly unused.
    bool refit(uint32_t format, QSize size);

private:
    gbm_bo *m_memory = nullptr;
    ScreenBuffer m_screen;
};
