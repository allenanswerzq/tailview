#include "gpubuffer.h"

#include <utility>

#include <gbm.h>
#include <unistd.h>

#include <drm_fourcc.h>

GpuBuffer::~GpuBuffer() {
    if (m_screen.fd >= 0)
        ::close(m_screen.fd);
    if (m_memory)
        gbm_bo_destroy(m_memory);
}

GpuBuffer::GpuBuffer(GpuBuffer &&other) noexcept {
    *this = std::move(other);
}

GpuBuffer &GpuBuffer::operator=(GpuBuffer &&other) noexcept {
    std::swap(m_memory, other.m_memory);
    std::swap(m_screen, other.m_screen);
    return *this;
}

bool GpuBuffer::make(gbm_device *gpu, uint32_t format, QSize size, const std::vector<uint64_t> &layouts) {
    *this = GpuBuffer();
    const uint32_t width = uint32_t(size.width());
    const uint32_t height = uint32_t(size.height());
    m_memory = gbm_bo_create(gpu, width, height, format, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    const bool rows = m_memory;
    if (!rows && !layouts.empty())
        m_memory = gbm_bo_create_with_modifiers2(gpu, width, height, format, layouts.data(), unsigned(layouts.size()),
                                                 GBM_BO_USE_RENDERING);
    if (!m_memory || gbm_bo_get_plane_count(m_memory) != 1)
        return false;
    m_screen.fd = gbm_bo_get_fd(m_memory);
    m_screen.format = format;
    // Some drivers don't say how they laid it out when only asked for rows,
    // and another GPU's won't take one it isn't told about.
    m_screen.modifier = rows ? DRM_FORMAT_MOD_LINEAR : gbm_bo_get_modifier(m_memory);
    m_screen.offset = gbm_bo_get_offset(m_memory, 0);
    m_screen.stride = gbm_bo_get_stride(m_memory);
    m_screen.size = size;
    return m_screen.fd >= 0;
}

bool GpuBuffer::refit(uint32_t format, QSize size) {
    const auto pixels = [](QSize of) { return int64_t(of.width()) * of.height(); };
    if (m_screen.fd < 0 || m_screen.format != format || m_screen.modifier != DRM_FORMAT_MOD_LINEAR)
        return false;
    const int64_t bytes = lseek(m_screen.fd, 0, SEEK_END);
    // Every format a screen comes in takes four bytes a pixel.
    if (int64_t(size.width()) * 4 > m_screen.stride
        || m_screen.offset + int64_t(m_screen.stride) * size.height() > bytes || pixels(size) * 4 * 2 < bytes)
        return false;
    m_screen.size = size;
    return true;
}
