#include "videodecoder.h"

#include <QAbstractVideoBuffer>
#include <QCoreApplication>
#include <QVideoFrameFormat>
#include <QVideoSink>

#include <chrono>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

namespace {

// Hands Qt the planes of a decoded AVFrame without copying them; the frame
// is freed with the last QVideoFrame that refers to it.
class FrameBuffer : public QAbstractVideoBuffer {
public:
    FrameBuffer(AVFrame *frame, QVideoFrameFormat format) : m_frame(frame), m_format(std::move(format)) {}
    ~FrameBuffer() override { av_frame_free(&m_frame); }

    MapData map(QVideoFrame::MapMode) override {
        MapData data;
        const int planes = m_format.planeCount();
        data.planeCount = planes;
        for (int i = 0; i < planes; ++i) {
            const int height = i == 0 ? m_frame->height : (m_frame->height + 1) / 2;
            data.data[i] = m_frame->data[i];
            data.bytesPerLine[i] = m_frame->linesize[i];
            data.dataSize[i] = m_frame->linesize[i] * height;
        }
        return data;
    }
    QVideoFrameFormat format() const override { return m_format; }

private:
    AVFrame *m_frame;
    QVideoFrameFormat m_format;
};

AVPixelFormat pickHardware(AVCodecContext *, const AVPixelFormat *formats) {
    for (const AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; ++f) {
        if (*f == AV_PIX_FMT_VAAPI)
            return *f;
    }
    return formats[0];
}

QVideoFrameFormat::PixelFormat qtFormat(int format) {
    switch (format) {
    case AV_PIX_FMT_NV12: return QVideoFrameFormat::Format_NV12;
    case AV_PIX_FMT_P010: return QVideoFrameFormat::Format_P010;
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P: return QVideoFrameFormat::Format_YUV420P;
    default: return QVideoFrameFormat::Format_Invalid;
    }
}

} // namespace

VideoDecoder::VideoDecoder(QObject *parent) : QObject(parent) {
    m_thread = std::thread([this] { run(); });
}

VideoDecoder::~VideoDecoder() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    closeCodec();
}

void VideoDecoder::push(EncodedFrame &&frame) {
    {
        std::lock_guard lock(m_mutex);
        // Falling this far behind means the GPU can't keep up; every frame
        // still needs the one before it, so start over at a keyframe.
        if (m_queue.size() > 20) {
            m_stats.dropped += m_queue.size();
            m_queue.clear();
            m_reset = true;
            QMetaObject::invokeMethod(this, &VideoDecoder::keyframeNeeded, Qt::QueuedConnection);
        }
        m_queue.push_back(std::move(frame));
    }
    m_wake.notify_one();
}

void VideoDecoder::reset() {
    {
        std::lock_guard lock(m_mutex);
        m_queue.clear();
        m_reset = true;
    }
    m_announce = true;
    m_wake.notify_one();
}

void VideoDecoder::setSink(QVideoSink *sink) {
    m_sink = sink;
    std::lock_guard lock(m_mutex);
    if (m_sink && m_latest.isValid())
        m_sink->setVideoFrame(m_latest);
}

QVideoFrame VideoDecoder::lastFrame() const {
    std::lock_guard lock(m_mutex);
    return m_latest;
}

VideoDecoder::Stats VideoDecoder::stats() const {
    std::lock_guard lock(m_mutex);
    return m_stats;
}

bool VideoDecoder::open(VideoCodec codec, bool hardware) {
    closeCodec();
    const AVCodec *decoder = avcodec_find_decoder(codec == VideoCodec::H265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    if (!decoder)
        return false;
    m_context = avcodec_alloc_context3(decoder);
    if (!m_context)
        return false;
    m_context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    m_context->flags2 |= AV_CODEC_FLAG2_FAST;
    bool usingHardware = false;
    if (hardware && av_hwdevice_ctx_create(&m_device, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) == 0) {
        m_context->hw_device_ctx = av_buffer_ref(m_device);
        m_context->get_format = pickHardware;
        m_context->thread_count = 1;
        usingHardware = true;
    } else {
        // Slice threads add no delay; frame threads would hold frames back.
        m_context->thread_type = FF_THREAD_SLICE;
        m_context->thread_count = 0;
    }
    if (avcodec_open2(m_context, decoder, nullptr) < 0) {
        closeCodec();
        return false;
    }
    m_codec = codec;
    std::lock_guard lock(m_mutex);
    m_stats.hardware = usingHardware;
    return true;
}

void VideoDecoder::closeCodec() {
    avcodec_free_context(&m_context);
    av_buffer_unref(&m_device);
}

void VideoDecoder::run() {
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    for (;;) {
        EncodedFrame encoded;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stopping || m_reset || !m_queue.empty(); });
            if (m_stopping)
                break;
            if (m_reset) {
                m_reset = false;
                m_waitForKeyframe = true;
                if (m_queue.empty())
                    continue;
            }
            encoded = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (m_waitForKeyframe && !encoded.keyframe)
            continue;
        if (!m_context || m_codec != encoded.codec) {
            if (!open(encoded.codec, !m_hardwareFailed) && !open(encoded.codec, false))
                continue;
        }
        if (encoded.keyframe && m_waitForKeyframe) {
            avcodec_flush_buffers(m_context);
            m_waitForKeyframe = false;
        }

        const auto started = std::chrono::steady_clock::now();
        const size_t size = encoded.data.size();
        encoded.data.resize(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        packet->data = encoded.data.data();
        packet->size = int(size);
        packet->pts = encoded.timestamp;
        packet->flags = encoded.keyframe ? AV_PKT_FLAG_KEY : 0;
        int result = avcodec_send_packet(m_context, packet);
        bool failed = result < 0 && result != AVERROR(EAGAIN);
        while (!failed) {
            result = avcodec_receive_frame(m_context, frame);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
                break;
            if (result < 0) {
                failed = true;
                break;
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            {
                std::lock_guard lock(m_mutex);
                m_stats.decoded++;
                m_stats.decodeMs = m_stats.decodeMs == 0 ? ms : m_stats.decodeMs * 0.9 + ms * 0.1;
            }
            present(frame);
            av_frame_unref(frame);
        }
        if (failed) {
            {
                std::lock_guard lock(m_mutex);
                m_stats.failed++;
            }
            // A GPU that can't decode this stream at all fails on its first
            // keyframe; decode in software from then on.
            if (m_stats.hardware && m_stats.decoded == 0)
                m_hardwareFailed = true;
            closeCodec();
            m_waitForKeyframe = true;
            QMetaObject::invokeMethod(this, &VideoDecoder::keyframeNeeded, Qt::QueuedConnection);
        }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
}

void VideoDecoder::present(AVFrame *decoded) {
    AVFrame *image = av_frame_alloc();
    if (decoded->format == AV_PIX_FMT_VAAPI) {
        if (av_hwframe_transfer_data(image, decoded, 0) < 0) {
            av_frame_free(&image);
            return;
        }
        av_frame_copy_props(image, decoded);
    } else {
        av_frame_ref(image, decoded);
    }
    const auto pixelFormat = qtFormat(image->format);
    if (pixelFormat == QVideoFrameFormat::Format_Invalid) {
        qWarning("tailview: can't show %s pictures", av_get_pix_fmt_name(AVPixelFormat(image->format)));
        av_frame_free(&image);
        return;
    }
    const QSize size(image->width, image->height);
    QVideoFrameFormat format(size, pixelFormat);
    switch (decoded->colorspace) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: format.setColorSpace(QVideoFrameFormat::ColorSpace_BT601); break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: format.setColorSpace(QVideoFrameFormat::ColorSpace_BT2020); break;
    default: format.setColorSpace(QVideoFrameFormat::ColorSpace_BT709); break;
    }
    format.setColorRange(decoded->color_range == AVCOL_RANGE_JPEG ? QVideoFrameFormat::ColorRange_Full
                                                                  : QVideoFrameFormat::ColorRange_Video);
    QVideoFrame videoFrame(std::make_unique<FrameBuffer>(image, format));

    bool sizeChanged;
    {
        std::lock_guard lock(m_mutex);
        sizeChanged = m_stats.size != size;
        m_stats.size = size;
        m_latest = videoFrame;
    }
    if (m_announce.exchange(false) || sizeChanged)
        QMetaObject::invokeMethod(this, [this, size] { emit picture(size); }, Qt::QueuedConnection);
    // Only the newest picture matters: one hand-off to the GUI thread at a
    // time, which takes whatever is newest when it runs.
    if (!m_posted.exchange(true)) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_posted = false;
                QVideoFrame newest;
                {
                    std::lock_guard lock(m_mutex);
                    newest = m_latest;
                }
                if (m_sink && newest.isValid())
                    m_sink->setVideoFrame(newest);
            },
            Qt::QueuedConnection);
    }
}
