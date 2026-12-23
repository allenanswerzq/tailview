#include "screenconverter.h"

#include <algorithm>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
}

#include <drm_fourcc.h>
#include <va/va_vpp.h>

namespace {

QString reason(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return QString::fromUtf8(text);
}

AVPixelFormat pixelFormat(uint32_t format) {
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

void freeDescriptor(void *, uint8_t *data) {
    av_free(data);
}

VASurfaceID surface(const AVFrame *frame) {
    return VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
}

} // namespace

bool ScreenConverter::fail(const QString &why) {
    m_error = why;
    return false;
}

bool ScreenConverter::failed(const char *doing, VAStatus status) {
    return fail(QStringLiteral("VA-API can't convert the screen (%1): %2")
                    .arg(QString::fromLatin1(doing), QString::fromUtf8(vaErrorStr(status))));
}

void ScreenConverter::close() {
    if (m_context != VA_INVALID_ID)
        vaDestroyContext(m_display, m_context);
    if (m_config != VA_INVALID_ID)
        vaDestroyConfig(m_display, m_config);
    m_context = VA_INVALID_ID;
    m_config = VA_INVALID_ID;
    m_display = nullptr;
    av_buffer_unref(&m_converted);
    av_buffer_unref(&m_surfaces);
    av_buffer_unref(&m_buffers);
}

bool ScreenConverter::open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) {
    close();
    const AVPixelFormat softwareFormat = pixelFormat(format);
    if (softwareFormat == AV_PIX_FMT_NONE)
        return fail(QStringLiteral("The screen comes in a pixel format (%1) the encoder doesn't take.")
                        .arg(format, 8, 16, QLatin1Char('0')));
    m_flip = flip;

    AVBufferRef *drm = nullptr;
    int result = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, renderNode.toUtf8().constData(), nullptr, 0);
    if (result < 0)
        return fail(QStringLiteral("Can't open %1: %2").arg(renderNode, reason(result)));
    AVBufferRef *vaapi = nullptr;
    result = av_hwdevice_ctx_create_derived(&vaapi, AV_HWDEVICE_TYPE_VAAPI, drm, 0);
    m_buffers = av_hwframe_ctx_alloc(drm);
    av_buffer_unref(&drm);
    if (result < 0)
        return fail(QStringLiteral("VA-API doesn't work on %1: %2").arg(renderNode, reason(result)));
    m_display =
        static_cast<AVVAAPIDeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(vaapi->data)->hwctx)->display;
    m_converted = av_hwframe_ctx_alloc(vaapi);
    if (!m_buffers || !m_converted) {
        av_buffer_unref(&vaapi);
        return fail(QStringLiteral("Out of memory."));
    }

    auto *buffers = reinterpret_cast<AVHWFramesContext *>(m_buffers->data);
    buffers->format = AV_PIX_FMT_DRM_PRIME;
    buffers->sw_format = softwareFormat;
    buffers->width = source.width();
    buffers->height = source.height();
    auto *converted = reinterpret_cast<AVHWFramesContext *>(m_converted->data);
    converted->format = AV_PIX_FMT_VAAPI;
    converted->sw_format = AV_PIX_FMT_NV12;
    converted->width = output.width();
    converted->height = output.height();
    if ((result = av_hwframe_ctx_init(m_buffers)) >= 0)
        result = av_hwframe_ctx_create_derived(&m_surfaces, AV_PIX_FMT_VAAPI, vaapi, m_buffers,
                                               AV_HWFRAME_MAP_DIRECT);
    if (result >= 0)
        result = av_hwframe_ctx_init(m_converted);
    av_buffer_unref(&vaapi);
    if (result < 0)
        return fail(QStringLiteral("VA-API can't take the screen: %1").arg(reason(result)));

    VAStatus status = vaCreateConfig(m_display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &m_config);
    if (status != VA_STATUS_SUCCESS) {
        m_config = VA_INVALID_ID;
        return failed("the processor", status);
    }
    status = vaCreateContext(m_display, m_config, output.width(), output.height(), VA_PROGRESSIVE, nullptr, 0,
                             &m_context);
    if (status != VA_STATUS_SUCCESS) {
        m_context = VA_INVALID_ID;
        return failed("a context", status);
    }

    VAProcPipelineCaps caps = {};
    status = vaQueryVideoProcPipelineCaps(m_display, m_context, nullptr, 0, &caps);
    if (status != VA_STATUS_SUCCESS)
        return failed("what it can do", status);
    if (flip && !(caps.mirror_flags & VA_MIRROR_VERTICAL))
        return fail(QStringLiteral("VA-API can't turn the screen the right way up on this GPU."));
    // Told in so many words where the driver listens to that, and by the
    // standard's name where it doesn't.
    const auto knows = [](const VAProcColorStandardType *standards, uint32_t count, VAProcColorStandardType wanted) {
        return std::find(standards, standards + count, wanted) != standards + count;
    };
    m_inputStandard = knows(caps.input_color_standards, caps.num_input_color_standards, VAProcColorStandardExplicit)
        ? VAProcColorStandardExplicit
        : VAProcColorStandardNone;
    m_outputStandard = VAProcColorStandardNone;
    for (const auto standard : {VAProcColorStandardBT709, VAProcColorStandardExplicit})
        if (knows(caps.output_color_standards, caps.num_output_color_standards, standard))
            m_outputStandard = standard;
    return true;
}

AVFrame *ScreenConverter::convert(const ScreenBuffer &picture) {
    AVFrame *buffer = av_frame_alloc();
    AVFrame *mapped = av_frame_alloc();
    AVFrame *converted = av_frame_alloc();
    auto *descriptor = static_cast<AVDRMFrameDescriptor *>(av_mallocz(sizeof(AVDRMFrameDescriptor)));
    bool ok = buffer && mapped && converted && descriptor;
    if (ok) {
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
        buffer->hw_frames_ctx = av_buffer_ref(m_buffers);
        buffer->data[0] = reinterpret_cast<uint8_t *>(descriptor);
        buffer->buf[0] = av_buffer_create(buffer->data[0], sizeof(*descriptor), freeDescriptor, nullptr, 0);
        // The dmabuf becomes a VA-API surface as it is.
        mapped->format = AV_PIX_FMT_VAAPI;
        mapped->hw_frames_ctx = av_buffer_ref(m_surfaces);
        int result = av_hwframe_map(mapped, buffer, AV_HWFRAME_MAP_DIRECT);
        if (result >= 0)
            result = av_hwframe_get_buffer(m_converted, converted, 0);
        ok = result >= 0 ? process(surface(mapped), picture.size, surface(converted))
                         : fail(QStringLiteral("VA-API can't take the screen: %1").arg(reason(result)));
        converted->colorspace = AVCOL_SPC_BT709;
        converted->color_range = AVCOL_RANGE_MPEG;
    } else {
        fail(QStringLiteral("Out of memory."));
        av_free(descriptor);
    }
    av_frame_free(&mapped);
    av_frame_free(&buffer);
    if (!ok)
        av_frame_free(&converted);
    return converted;
}

bool ScreenConverter::process(VASurfaceID from, QSize size, VASurfaceID to) {
    const VARectangle all = {0, 0, uint16_t(size.width()), uint16_t(size.height())};
    VAProcPipelineParameterBuffer parameters = {};
    parameters.surface = from;
    parameters.surface_region = &all;
    parameters.output_background_color = 0xff000000;
    parameters.filter_flags = VA_FRAME_PICTURE | VA_FILTER_SCALING_HQ;
    parameters.mirror_state = m_flip ? VA_MIRROR_VERTICAL : VA_MIRROR_NONE;
    // A desktop's RGB goes in, and BT.709 in the range video uses comes out.
    // Both have the same primaries and brightness curve, so only the matrix
    // is left to apply: Intel's driver takes BT.601's unless they are named,
    // and AMD's bends the curve when only one side's are.
    parameters.surface_color_standard = VAProcColorStandardType(m_inputStandard);
    parameters.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    parameters.input_color_properties.colour_primaries = AVCOL_PRI_BT709;
    parameters.input_color_properties.transfer_characteristics = AVCOL_TRC_BT709;
    parameters.input_color_properties.matrix_coefficients = AVCOL_SPC_RGB;
    parameters.output_color_standard = VAProcColorStandardType(m_outputStandard);
    parameters.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    parameters.output_color_properties.colour_primaries = AVCOL_PRI_BT709;
    parameters.output_color_properties.transfer_characteristics = AVCOL_TRC_BT709;
    parameters.output_color_properties.matrix_coefficients = AVCOL_SPC_BT709;

    VAStatus status = vaBeginPicture(m_display, m_context, to);
    if (status != VA_STATUS_SUCCESS)
        return failed("the start", status);
    VABufferID buffer = VA_INVALID_ID;
    status = vaCreateBuffer(m_display, m_context, VAProcPipelineParameterBufferType, sizeof parameters, 1, &parameters,
                            &buffer);
    if (status == VA_STATUS_SUCCESS)
        status = vaRenderPicture(m_display, m_context, &buffer, 1);
    // What has begun has to end, whatever came of it.
    const VAStatus ended = vaEndPicture(m_display, m_context);
    if (buffer != VA_INVALID_ID)
        vaDestroyBuffer(m_display, buffer);
    if (status == VA_STATUS_SUCCESS)
        status = ended;
    return status == VA_STATUS_SUCCESS || failed("the picture", status);
}

