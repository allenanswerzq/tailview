#pragma once

// Turns screen pictures into H.264 or H.265 for a host to send: one encoded
// frame out for each picture in, with nothing held back (no B-frames), and a
// keyframe whenever asked. On the GPU a picture arrives as the dmabuf the
// compositor copied the screen into, and VA-API or Vulkan scales it, converts
// it to YUV, and encodes it without the CPU touching a pixel. The software
// encoders, x264 and x265, take pixels in memory: the tests use them.

#include <QSize>
#include <QString>

#include <cstdint>
#include <memory>
#include <vector>

#include "encodinggpu.h"
#include "screenconverter.h"
#include "videoreceiver.h"

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

class VideoEncoder {
public:
    struct Settings {
        VideoCodec codec = VideoCodec::H265;
        int fps = 60;
        // The largest picture to send; the source's size when empty.
        QSize maxSize;
        // Bits per second, or 0 to pick from the size and frame rate.
        int64_t bitrate = 0;
    };

    VideoEncoder();
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder &) = delete;
    VideoEncoder &operator=(const VideoEncoder &) = delete;

    // flip turns the picture upside down, for a copy that comes y-inverted.
    bool openHardware(const Settings &settings, const EncodingGpu &gpu, uint32_t format, QSize size, bool flip,
                      QString *error);
    bool openSoftware(const Settings &settings, QSize size, QString *error);
    void close();
    bool isOpen() const { return m_codec != nullptr; }
    QSize sourceSize() const { return m_source; }
    QSize outputSize() const { return m_output; }
    int64_t bitrate() const { return m_bitrate; }
    QString lastError() const { return m_error; }

    // Each appends the encoded frame to out, which stays as it was when the
    // encoder has nothing yet; false when encoding failed.
    bool encode(const ScreenBuffer &picture, bool keyframe, int64_t ptsUs, std::vector<uint8_t> &out,
                bool *wasKeyframe = nullptr);
    bool encode(const uint8_t *bgrx, int stride, bool keyframe, int64_t ptsUs, std::vector<uint8_t> &out,
                bool *wasKeyframe = nullptr);

    // The largest size with the source's shape that fits in max, never
    // larger than the source, in even numbers as YUV 4:2:0 wants.
    static QSize fit(QSize source, QSize max);
    static int64_t defaultBitrate(VideoCodec codec, QSize size, int fps);
    // What the GPU it is open on takes: the largest picture in a codec, empty
    // when the driver doesn't say, and how a buffer may lie in memory.
    QSize limit(VideoCodec codec) const { return m_converter ? m_converter->limit(codec) : QSize(); }
    std::vector<uint64_t> layouts(uint32_t format) const {
        return m_converter ? m_converter->layouts(format) : std::vector<uint64_t>();
    }

private:
    enum class Kind { Software, Vaapi, Vulkan };
    bool openCodec(Kind kind, const Settings &settings, QString *error);
    bool send(AVFrame *frame, bool keyframe, std::vector<uint8_t> &out, bool *wasKeyframe);

    QSize m_source;
    QSize m_output;
    int64_t m_bitrate = 0;
    QString m_error;
    // Kept when the encoder closes, for the next picture size on the same GPU.
    std::unique_ptr<ScreenConverter> m_converter;
    EncodingGpu::Way m_way = EncodingGpu::Way::Vaapi;
    AVCodecContext *m_codec = nullptr;
    AVPacket *m_packet = nullptr;
    AVFrame *m_scratch = nullptr;
    SwsContext *m_scaler = nullptr;
};
