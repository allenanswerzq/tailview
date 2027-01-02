#include "videodecoder.h"

#include <algorithm>
#include <chrono>
#include <vector>

#include "gpus.h"
#include "remotepicture.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
}

namespace {

// A keyframe asked for can get lost on the way like anything else: when none
// came for this long, the decoder asks again.
constexpr std::chrono::seconds kAskAgain{1};

AVPixelFormat pickHardware(AVCodecContext *, const AVPixelFormat *formats) {
    for (const AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; ++f) {
        if (*f == AV_PIX_FMT_VAAPI)
            return *f;
    }
    return formats[0];
}

// The GPU at this render node, ready to decode, when it decodes all of these.
AVBufferRef *openGpu(const QString &node, std::initializer_list<VideoCodec> codecs) {
    AVBufferRef *device = nullptr;
    if (node.isEmpty()
        || av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, node.toUtf8().constData(), nullptr, 0) < 0)
        return nullptr;
    const auto *context = reinterpret_cast<const AVHWDeviceContext *>(device->data);
    VADisplay display = static_cast<const AVVAAPIDeviceContext *>(context->hwctx)->display;
    const auto decodes = [display](VideoCodec codec) {
        const VAProfile profile = codec == VideoCodec::H265 ? VAProfileHEVCMain : VAProfileH264High;
        std::vector<VAEntrypoint> ways(size_t(vaMaxNumEntrypoints(display)));
        int count = 0;
        return vaQueryConfigEntrypoints(display, profile, ways.data(), &count) == VA_STATUS_SUCCESS
            && std::find(ways.begin(), ways.begin() + count, VAEntrypointVLD) != ways.begin() + count;
    };
    if (!std::all_of(codecs.begin(), codecs.end(), decodes))
        av_buffer_unref(&device);
    return device;
}

} // namespace

PicturePointer VideoDecoder::gpuPicture() {
    AVBufferRef *device = openGpu(gpus::desktop(), {VideoCodec::H264, VideoCodec::H265});
    if (!device)
        return nullptr;
    PicturePointer picture;
    AVBufferRef *pool = av_hwframe_ctx_alloc(device);
    AVFrame *frame = av_frame_alloc();
    if (pool && frame) {
        auto *frames = reinterpret_cast<AVHWFramesContext *>(pool->data);
        frames->format = AV_PIX_FMT_VAAPI;
        frames->sw_format = AV_PIX_FMT_NV12;
        frames->width = 1280;
        frames->height = 720;
        if (av_hwframe_ctx_init(pool) == 0 && av_hwframe_get_buffer(pool, frame, 0) == 0)
            picture = std::make_shared<Picture>(frame);
    }
    av_frame_free(&frame);
    av_buffer_unref(&pool);
    av_buffer_unref(&device);
    return picture;
}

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
        if (m_resting)
            return;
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
        m_resting = false;
    }
    m_announce = true;
    m_wake.notify_one();
}

void VideoDecoder::rest() {
    {
        std::lock_guard lock(m_mutex);
        m_queue.clear();
        m_latest.reset();
        m_reset = false;
        m_resting = true;
    }
    m_wake.notify_one();
}

void VideoDecoder::setScreen(RemotePicture *screen) {
    m_screen = screen;
    if (const PicturePointer latest = lastPicture(); m_screen && latest)
        m_screen->show(latest);
}

PicturePointer VideoDecoder::lastPicture() const {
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
    if (hardware) {
        for (const QString &gpu : gpus::all())
            if ((m_device = openGpu(gpu, {codec})))
                break;
    }
    const bool usingHardware = m_device;
    if (usingHardware) {
        m_context->hw_device_ctx = av_buffer_ref(m_device);
        m_context->get_format = pickHardware;
        m_context->thread_count = 1;
        // The pictures on their way to the screen, and those still on it.
        m_context->extra_hw_frames = 4;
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
            m_wake.wait(lock, [&] {
                return m_stopping || m_reset || !m_queue.empty() || (m_resting && m_context);
            });
            if (m_stopping)
                break;
            if (m_resting) {
                lock.unlock();
                closeCodec();
                continue;
            }
            if (m_reset) {
                m_reset = false;
                m_waitForKeyframe = true;
                m_askedForKeyframe = std::chrono::steady_clock::now();
                if (m_queue.empty())
                    continue;
            }
            encoded = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (m_waitForKeyframe && !encoded.keyframe) {
            if (const auto now = std::chrono::steady_clock::now(); now - m_askedForKeyframe >= kAskAgain) {
                m_askedForKeyframe = now;
                QMetaObject::invokeMethod(this, &VideoDecoder::keyframeNeeded, Qt::QueuedConnection);
            }
            continue;
        }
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
            m_askedForKeyframe = std::chrono::steady_clock::now();
            QMetaObject::invokeMethod(this, &VideoDecoder::keyframeNeeded, Qt::QueuedConnection);
        }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
}

void VideoDecoder::present(AVFrame *decoded) {
    const auto picture = std::make_shared<const Picture>(decoded);
    const QSize size = picture->size();
    bool sizeChanged;
    {
        std::lock_guard lock(m_mutex);
        if (m_resting)
            return;
        sizeChanged = m_stats.size != size;
        m_stats.size = size;
        m_latest = picture;
    }
    if (m_announce.exchange(false) || sizeChanged)
        QMetaObject::invokeMethod(this, [this, size] { emit this->picture(size); }, Qt::QueuedConnection);
    // Only the newest picture matters: one hand-off to the GUI thread at a
    // time, which takes whatever is newest when it runs.
    if (!m_posted.exchange(true)) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_posted = false;
                if (const PicturePointer newest = lastPicture(); m_screen && newest)
                    m_screen->show(newest);
            },
            Qt::QueuedConnection);
    }
}

#include "moc_videodecoder.cpp"
