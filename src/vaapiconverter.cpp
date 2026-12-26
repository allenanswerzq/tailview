#include "vaapiconverter.h"

#include <algorithm>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
}

#include <va/va_vpp.h>

namespace {

VASurfaceID surface(const AVFrame *frame) {
    return VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
}

} // namespace

bool VaapiConverter::failed(const char *doing, VAStatus status) {
    return fail(QStringLiteral("VA-API can't convert the screen (%1): %2")
                    .arg(QString::fromLatin1(doing), QString::fromUtf8(vaErrorStr(status))));
}

void VaapiConverter::close() {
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

bool VaapiConverter::open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) {
    close();
    const AVPixelFormat softwareFormat = pixelFormat(format);
    if (softwareFormat == AV_PIX_FMT_NONE)
        return failFormat(format);
    m_flip = flip;

    AVBufferRef *drm = nullptr;
    int result = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, renderNode.toUtf8().constData(), nullptr, 0);
    if (result < 0)
        return fail(QStringLiteral("Can't open %1: %2").arg(renderNode, reason(result)));
    AVBufferRef *vaapi = nullptr;
    result = av_hwdevice_ctx_create_derived(&vaapi, AV_HWDEVICE_TYPE_VAAPI, drm, 0);
    m_buffers = bufferPool(drm, softwareFormat, source);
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

    auto *converted = reinterpret_cast<AVHWFramesContext *>(m_converted->data);
    converted->format = AV_PIX_FMT_VAAPI;
    converted->sw_format = AV_PIX_FMT_NV12;
    converted->width = output.width();
    converted->height = output.height();
    result = av_hwframe_ctx_create_derived(&m_surfaces, AV_PIX_FMT_VAAPI, vaapi, m_buffers, AV_HWFRAME_MAP_DIRECT);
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

AVFrame *VaapiConverter::convert(const ScreenBuffer &picture) {
    AVFrame *buffer = wrap(picture, m_buffers);
    AVFrame *mapped = av_frame_alloc();
    AVFrame *converted = av_frame_alloc();
    bool ok = buffer && mapped && converted;
    if (ok) {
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
    }
    av_frame_free(&mapped);
    av_frame_free(&buffer);
    if (!ok)
        av_frame_free(&converted);
    return converted;
}

bool VaapiConverter::process(VASurfaceID from, QSize size, VASurfaceID to) {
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

QSize VaapiConverter::limit(VideoCodec codec) const {
    const VAProfile profile = codec == VideoCodec::H265 ? VAProfileHEVCMain : VAProfileH264High;
    // The encoder opens on either entry point (VideoEncoder::openCodec), so
    // the larger limit of the two is the one that holds.
    QSize limit;
    for (const VAEntrypoint entrypoint : {VAEntrypointEncSliceLP, VAEntrypointEncSlice}) {
        VAConfigAttrib attributes[2] = {{VAConfigAttribMaxPictureWidth, 0}, {VAConfigAttribMaxPictureHeight, 0}};
        if (!m_display || vaGetConfigAttributes(m_display, profile, entrypoint, attributes, 2) != VA_STATUS_SUCCESS)
            continue;
        if (attributes[0].value == VA_ATTRIB_NOT_SUPPORTED || attributes[1].value == VA_ATTRIB_NOT_SUPPORTED
            || attributes[0].value == 0 || attributes[1].value == 0)
            continue;
        limit = limit.expandedTo(QSize(int(attributes[0].value), int(attributes[1].value)));
    }
    return limit;
}
