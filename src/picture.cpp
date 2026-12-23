#include "picture.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

Picture::Picture(const AVFrame *frame) : m_frame(av_frame_clone(frame)) {
    if (!m_frame || m_frame->format != AV_PIX_FMT_VAAPI)
        return;
    m_dmabuf = av_frame_alloc();
    if (!m_dmabuf)
        return;
    m_dmabuf->format = AV_PIX_FMT_DRM_PRIME;
    if (av_hwframe_map(m_dmabuf, m_frame, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT) < 0)
        av_frame_free(&m_dmabuf);
}

Picture::~Picture() {
    av_frame_free(&m_dmabuf);
    av_frame_free(&m_frame);
}

QSize Picture::size() const {
    return m_frame ? QSize(m_frame->width, m_frame->height) : QSize();
}

AVFrame *Picture::inMemory() const {
    if (!m_frame)
        return nullptr;
    if (!m_frame->hw_frames_ctx)
        return av_frame_clone(m_frame);
    AVFrame *copy = av_frame_alloc();
    if (copy && (av_hwframe_transfer_data(copy, m_frame, 0) < 0 || av_frame_copy_props(copy, m_frame) < 0))
        av_frame_free(&copy);
    return copy;
}

QImage Picture::toImage() const {
    AVFrame *source = inMemory();
    if (!source)
        return {};
    QImage image(source->width, source->height, QImage::Format_RGB32);
    SwsContext *scaler = sws_getContext(source->width, source->height, AVPixelFormat(source->format), source->width,
                                        source->height, AV_PIX_FMT_BGR0, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (scaler && !image.isNull()) {
        int matrix = SWS_CS_ITU709;
        if (source->colorspace == AVCOL_SPC_BT470BG || source->colorspace == AVCOL_SPC_SMPTE170M)
            matrix = SWS_CS_ITU601;
        else if (source->colorspace == AVCOL_SPC_BT2020_NCL || source->colorspace == AVCOL_SPC_BT2020_CL)
            matrix = SWS_CS_BT2020;
        sws_setColorspaceDetails(scaler, sws_getCoefficients(matrix), source->color_range == AVCOL_RANGE_JPEG,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        uint8_t *planes[1] = {image.bits()};
        const int strides[1] = {int(image.bytesPerLine())};
        sws_scale(scaler, source->data, source->linesize, 0, source->height, planes, strides);
    } else {
        image = {};
    }
    sws_freeContext(scaler);
    av_frame_free(&source);
    return image;
}

