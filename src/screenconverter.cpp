#include "screenconverter.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/mem.h>
}

#include <drm_fourcc.h>

namespace {

void freeDescriptor(void *, uint8_t *data) {
    av_free(data);
}

} // namespace

bool ScreenConverter::fail(const QString &why) {
    m_error = why;
    return false;
}

bool ScreenConverter::failFormat(uint32_t format) {
    return fail(QStringLiteral("The screen comes in a pixel format (%1) the encoder doesn't take.")
                    .arg(format, 8, 16, QLatin1Char('0')));
}

QString ScreenConverter::reason(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return QString::fromUtf8(text);
}

AVPixelFormat ScreenConverter::pixelFormat(uint32_t format) {
    switch (format) {
    case DRM_FORMAT_XRGB8888: return AV_PIX_FMT_BGR0;
    case DRM_FORMAT_ARGB8888: return AV_PIX_FMT_BGRA;
    case DRM_FORMAT_XBGR8888: return AV_PIX_FMT_RGB0;
    case DRM_FORMAT_ABGR8888: return AV_PIX_FMT_RGBA;
    case DRM_FORMAT_XRGB2101010: return AV_PIX_FMT_X2RGB10;
    case DRM_FORMAT_XBGR2101010: return AV_PIX_FMT_X2BGR10;
    default: return AV_PIX_FMT_NONE;
    }
}

AVBufferRef *ScreenConverter::bufferPool(AVBufferRef *drm, AVPixelFormat format, QSize size) {
    AVBufferRef *pool = av_hwframe_ctx_alloc(drm);
    if (!pool)
        return nullptr;
    auto *buffers = reinterpret_cast<AVHWFramesContext *>(pool->data);
    buffers->format = AV_PIX_FMT_DRM_PRIME;
    buffers->sw_format = format;
    buffers->width = size.width();
    buffers->height = size.height();
    if (av_hwframe_ctx_init(pool) < 0)
        av_buffer_unref(&pool);
    return pool;
}

AVFrame *ScreenConverter::wrap(const ScreenBuffer &picture, AVBufferRef *pool) {
    AVFrame *buffer = av_frame_alloc();
    auto *descriptor = static_cast<AVDRMFrameDescriptor *>(av_mallocz(sizeof(AVDRMFrameDescriptor)));
    if (!buffer || !descriptor) {
        av_frame_free(&buffer);
        av_free(descriptor);
        return nullptr;
    }
    descriptor->nb_objects = 1;
    descriptor->objects[0].fd = picture.fd;
    descriptor->objects[0].size = size_t(picture.offset) + size_t(picture.stride) * size_t(picture.size.height());
    descriptor->objects[0].format_modifier = picture.modifier;
    descriptor->nb_layers = 1;
    descriptor->layers[0].format = picture.format;
    descriptor->layers[0].nb_planes = 1;
    descriptor->layers[0].planes[0].object_index = 0;
    descriptor->layers[0].planes[0].offset = picture.offset;
    descriptor->layers[0].planes[0].pitch = picture.stride;
    buffer->format = AV_PIX_FMT_DRM_PRIME;
    buffer->width = picture.size.width();
    buffer->height = picture.size.height();
    buffer->hw_frames_ctx = av_buffer_ref(pool);
    buffer->data[0] = reinterpret_cast<uint8_t *>(descriptor);
    buffer->buf[0] = av_buffer_create(buffer->data[0], sizeof(*descriptor), freeDescriptor, nullptr, 0);
    return buffer;
}
