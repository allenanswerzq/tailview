#pragma once

// Turns a screen in the dmabuf the compositor copied it into, in RGB, into
// what the GPU's encoder takes: NV12 at the size to send. The GPU does it, and
// the CPU doesn't touch a pixel. VaapiConverter and VulkanConverter are the
// two ways there are.

#include <QSize>
#include <QString>

#include <cstdint>
#include <vector>

#include "videoreceiver.h"

extern "C" {
#include <libavutil/pixfmt.h>
}

struct AVBufferRef;
struct AVFrame;

// One plane of a dmabuf, as wlr-screencopy fills it.
struct ScreenBuffer {
    int fd = -1;
    uint32_t format = 0;
    uint64_t modifier = 0;
    uint32_t offset = 0;
    uint32_t stride = 0;
    QSize size;
};

class ScreenConverter {
public:
    ScreenConverter() = default;
    virtual ~ScreenConverter() = default;
    ScreenConverter(const ScreenConverter &) = delete;
    ScreenConverter &operator=(const ScreenConverter &) = delete;

    // flip turns the picture upside down, for a copy that comes y-inverted.
    virtual bool open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) = 0;
    virtual void close() = 0;
    // The pool the converted frames come from, for the encoder.
    virtual AVBufferRef *frames() const = 0;
    // The caller frees the frame; null when it failed.
    virtual AVFrame *convert(const ScreenBuffer &picture) = 0;
    // The largest picture the encoder beside it takes, as the driver says;
    // empty when it doesn't say.
    virtual QSize limit(VideoCodec codec) const = 0;
    // How a buffer may lie in memory for the GPU to read it, as DRM
    // modifiers, besides row after row.
    virtual std::vector<uint64_t> layouts(uint32_t format) const = 0;
    // Why the last call failed.
    QString error() const { return m_error; }

protected:
    bool fail(const QString &why);
    bool failFormat(uint32_t format);
    // What libav calls a DRM format; none for one that isn't a screen's.
    static AVPixelFormat pixelFormat(uint32_t format);
    static QString reason(int code);
    // The dmabufs as libav knows them, ready to be mapped: their pool (null
    // when out of memory, not yet set up), and one of them.
    static AVBufferRef *bufferPool(AVBufferRef *drm, AVPixelFormat format, QSize size);
    static AVFrame *wrap(const ScreenBuffer &picture, AVBufferRef *pool);

private:
    QString m_error;
};
