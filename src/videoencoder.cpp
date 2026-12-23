#include "videoencoder.h"

#include <QDir>

#include <algorithm>
#include <cmath>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <drm_fourcc.h>

namespace {

QString averror(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return QString::fromUtf8(text);
}

} // namespace

VideoEncoder::VideoEncoder() = default;

VideoEncoder::~VideoEncoder() {
    close();
}

void VideoEncoder::close() {
    avcodec_free_context(&m_codec);
    m_converter.close();
    av_packet_free(&m_packet);
    av_frame_free(&m_scratch);
    sws_freeContext(m_scaler);
    m_scaler = nullptr;
    m_source = m_output = {};
    m_bitrate = 0;
}

QSize VideoEncoder::fit(QSize source, QSize max) {
    double scale = 1.0;
    if (max.width() >= 16 && max.height() >= 16)
        scale = std::min({1.0, double(max.width()) / source.width(), double(max.height()) / source.height()});
    const int width = std::max(16, int(std::lround(source.width() * scale)) & ~1);
    const int height = std::max(16, int(std::lround(source.height() * scale)) & ~1);
    return {width, height};
}

int64_t VideoEncoder::defaultBitrate(VideoCodec codec, QSize size, int fps) {
    // About what a sharp desktop needs; text and edges cost the most, and a
    // desktop that holds still costs next to nothing whatever this says.
    const double pixelsPerSecond = double(size.width()) * size.height() * std::clamp(fps, 1, 60);
    const double bitsPerPixel = codec == VideoCodec::H265 ? 0.045 : 0.07;
    return std::clamp<int64_t>(int64_t(pixelsPerSecond * bitsPerPixel), 3'000'000, 40'000'000);
}

QString VideoEncoder::defaultRenderNode() {
    const QStringList nodes = QDir("/dev/dri").entryList({"renderD*"}, QDir::System, QDir::Name);
    return nodes.isEmpty() ? QString() : "/dev/dri/" + nodes.first();
}

QStringList VideoEncoder::hardwareCodecs(const QString &renderNode) {
    QStringList codecs;
    if (renderNode.isEmpty())
        return codecs;
    for (VideoCodec codec : {VideoCodec::H265, VideoCodec::H264}) {
        VideoEncoder encoder;
        Settings settings;
        settings.codec = codec;
        if (encoder.openHardware(settings, renderNode, DRM_FORMAT_XRGB8888, {640, 360}, false, nullptr))
            codecs << (codec == VideoCodec::H265 ? QStringLiteral("H265") : QStringLiteral("H264"));
    }
    return codecs;
}

QSize VideoEncoder::hardwareLimit(const QString &renderNode, VideoCodec codec) {
    AVBufferRef *device = nullptr;
    if (renderNode.isEmpty()
        || av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, renderNode.toUtf8().constData(), nullptr, 0) < 0)
        return {};
    const auto *context =
        static_cast<const AVVAAPIDeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(device->data)->hwctx);
    const VAProfile profile = codec == VideoCodec::H265 ? VAProfileHEVCMain : VAProfileH264High;
    // The encoder opens on either entry point (openCodec), so the larger
    // limit of the two is the one that holds.
    QSize limit;
    for (const VAEntrypoint entrypoint : {VAEntrypointEncSliceLP, VAEntrypointEncSlice}) {
        VAConfigAttrib attributes[2] = {{VAConfigAttribMaxPictureWidth, 0}, {VAConfigAttribMaxPictureHeight, 0}};
        if (vaGetConfigAttributes(context->display, profile, entrypoint, attributes, 2) != VA_STATUS_SUCCESS)
            continue;
        if (attributes[0].value == VA_ATTRIB_NOT_SUPPORTED || attributes[1].value == VA_ATTRIB_NOT_SUPPORTED
            || attributes[0].value == 0 || attributes[1].value == 0)
            continue;
        limit = limit.expandedTo(QSize(int(attributes[0].value), int(attributes[1].value)));
    }
    av_buffer_unref(&device);
    return limit;
}

bool VideoEncoder::openHardware(const Settings &settings, const QString &renderNode, uint32_t format, QSize size,
                                bool flip, QString *error) {
    close();
    m_source = size;
    m_output = fit(size, settings.maxSize);
    if (!m_converter.open(renderNode, format, m_source, m_output, flip)) {
        m_error = m_converter.error();
        if (error)
            *error = m_error;
        close();
        return false;
    }
    return openCodec(settings.codec == VideoCodec::H265 ? "hevc_vaapi" : "h264_vaapi", settings, m_converter.frames(),
                     error);
}

bool VideoEncoder::openSoftware(const Settings &settings, QSize size, QString *error) {
    close();
    m_source = size;
    m_output = fit(size, settings.maxSize);
    m_scaler = sws_getContext(size.width(), size.height(), AV_PIX_FMT_BGR0, m_output.width(), m_output.height(),
                              AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_scaler) {
        m_error = QStringLiteral("Can't convert the picture.");
        if (error)
            *error = m_error;
        close();
        return false;
    }
    // Full-range RGB in, BT.709 limited-range YUV out, as the hardware path makes it.
    sws_setColorspaceDetails(m_scaler, sws_getCoefficients(SWS_CS_DEFAULT), 1, sws_getCoefficients(SWS_CS_ITU709), 0,
                             0, 1 << 16, 1 << 16);
    return openCodec(settings.codec == VideoCodec::H265 ? "libx265" : "libx264", settings, nullptr, error);
}

bool VideoEncoder::openCodec(const char *name, const Settings &settings, AVBufferRef *frames, QString *error) {
    const auto fail = [&](const QString &why) {
        m_error = why;
        if (error)
            *error = why;
        close();
        return false;
    };
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    if (!codec)
        return fail(QStringLiteral("This FFmpeg has no %1 encoder.").arg(QString::fromLatin1(name)));
    const int fps = std::clamp(settings.fps, 1, 240);
    m_bitrate = settings.bitrate > 0 ? settings.bitrate : defaultBitrate(settings.codec, m_output, fps);
    // The GPU's fixed-function encoder (low power, VDENC on Intel) first: it
    // keeps up with a 60 Hz screen where the shader-assisted one manages a
    // third of that. A GPU without one (AMD's) opens the usual way.
    const QList<bool> lowPower = frames ? QList<bool>{true, false} : QList<bool>{false};
    int result = 0;
    for (const bool low : lowPower) {
        avcodec_free_context(&m_codec);
        m_codec = avcodec_alloc_context3(codec);
        if (!m_codec)
            return fail(QStringLiteral("Out of memory."));
        m_codec->width = m_output.width();
        m_codec->height = m_output.height();
        m_codec->time_base = AVRational{1, 1000000};
        m_codec->framerate = AVRational{fps, 1};
        m_codec->pix_fmt = frames ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_YUV420P;
        if (frames)
            m_codec->hw_frames_ctx = av_buffer_ref(frames);
        // Keyframes come when the viewer asks for one; a periodic one would be a
        // burst of data every few seconds for nothing.
        m_codec->gop_size = fps * 120;
        m_codec->max_b_frames = 0;
        m_codec->bit_rate = m_bitrate;
        m_codec->rc_max_rate = m_bitrate * 3 / 2;
        // A small buffer keeps a keyframe from being a second's worth of data.
        m_codec->rc_buffer_size = int(std::min<int64_t>(m_bitrate / 2, INT32_MAX));
        m_codec->color_range = AVCOL_RANGE_MPEG;
        m_codec->colorspace = AVCOL_SPC_BT709;
        m_codec->color_primaries = AVCOL_PRI_BT709;
        m_codec->color_trc = AVCOL_TRC_BT709;

        AVDictionary *options = nullptr;
        if (frames) {
            av_dict_set(&options, "rc_mode", "VBR", 0);
            // Each frame comes out before the next goes in.
            av_dict_set(&options, "async_depth", "1", 0);
            av_dict_set(&options, "profile", settings.codec == VideoCodec::H265 ? "main" : "high", 0);
            av_dict_set(&options, "low_power", low ? "1" : "0", 0);
        } else {
            av_dict_set(&options, "preset", "superfast", 0);
            av_dict_set(&options, "tune", "zerolatency", 0);
            av_dict_set(&options, "forced-idr", "1", 0);
            if (settings.codec == VideoCodec::H265)
                av_dict_set(&options, "x265-params", "log-level=error:repeat-headers=1", 0);
        }
        // A GPU without the low power encoder says so as an error before the
        // usual one opens fine, so that try goes unheard.
        const int logLevel = av_log_get_level();
        if (low)
            av_log_set_level(AV_LOG_FATAL);
        result = avcodec_open2(m_codec, codec, &options);
        if (low)
            av_log_set_level(logLevel);
        av_dict_free(&options);
        if (result >= 0)
            break;
    }
    if (result < 0)
        return fail(QStringLiteral("The %1 encoder won't start: %2").arg(QString::fromLatin1(name), averror(result)));
    m_packet = av_packet_alloc();
    if (!m_packet)
        return fail(QStringLiteral("Out of memory."));
    return true;
}

bool VideoEncoder::send(AVFrame *frame, bool keyframe, std::vector<uint8_t> &out, bool *wasKeyframe) {
    frame->pict_type = keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    int result = avcodec_send_frame(m_codec, frame);
    if (result < 0) {
        m_error = QStringLiteral("The encoder stopped: %1").arg(averror(result));
        return false;
    }
    for (;;) {
        result = avcodec_receive_packet(m_codec, m_packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
            return true;
        if (result < 0) {
            m_error = QStringLiteral("The encoder stopped: %1").arg(averror(result));
            return false;
        }
        out.insert(out.end(), m_packet->data, m_packet->data + m_packet->size);
        if (wasKeyframe && (m_packet->flags & AV_PKT_FLAG_KEY))
            *wasKeyframe = true;
        av_packet_unref(m_packet);
    }
}

bool VideoEncoder::encode(const ScreenBuffer &picture, bool keyframe, int64_t ptsUs, std::vector<uint8_t> &out,
                          bool *wasKeyframe) {
    if (!m_codec || !m_converter.isOpen() || picture.size != m_source)
        return false;
    AVFrame *converted = m_converter.convert(picture);
    if (!converted) {
        m_error = m_converter.error();
        return false;
    }
    converted->pts = ptsUs;
    const bool ok = send(converted, keyframe, out, wasKeyframe);
    av_frame_free(&converted);
    return ok;
}

bool VideoEncoder::encode(const uint8_t *bgrx, int stride, bool keyframe, int64_t ptsUs, std::vector<uint8_t> &out,
                          bool *wasKeyframe) {
    if (!m_codec || !m_scaler)
        return false;
    if (!m_scratch) {
        m_scratch = av_frame_alloc();
        m_scratch->format = AV_PIX_FMT_YUV420P;
        m_scratch->width = m_output.width();
        m_scratch->height = m_output.height();
        if (av_frame_get_buffer(m_scratch, 0) < 0) {
            av_frame_free(&m_scratch);
            return false;
        }
    }
    if (av_frame_make_writable(m_scratch) < 0)
        return false;
    const uint8_t *planes[1] = {bgrx};
    const int strides[1] = {stride};
    sws_scale(m_scaler, planes, strides, 0, m_source.height(), m_scratch->data, m_scratch->linesize);
    m_scratch->pts = ptsUs;
    return send(m_scratch, keyframe, out, wasKeyframe);
}
