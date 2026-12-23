#pragma once

// Turns a screen in the dmabuf the compositor copied it into, in RGB, into
// what the GPU's encoder takes: NV12 at the size to send. VA-API's video
// processor does it, and the CPU doesn't touch a pixel.

#include <QSize>
#include <QString>

#include <cstdint>

#include <va/va.h>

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
    ~ScreenConverter() { close(); }
    ScreenConverter(const ScreenConverter &) = delete;
    ScreenConverter &operator=(const ScreenConverter &) = delete;

    // flip turns the picture upside down, for a copy that comes y-inverted.
    bool open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip);
    void close();
    bool isOpen() const { return m_context != VA_INVALID_ID; }
    // The pool the converted frames come from, for the encoder.
    AVBufferRef *frames() const { return m_converted; }
    // The caller frees the frame; null when it failed.
    AVFrame *convert(const ScreenBuffer &picture);
    // Why the last call failed.
    QString error() const { return m_error; }

private:
    bool fail(const QString &why);
    bool failed(const char *doing, VAStatus status);
    bool process(VASurfaceID from, QSize size, VASurfaceID to);

    // The dmabufs as libav knows them, the same as VA-API surfaces, and the
    // converted frames.
    AVBufferRef *m_buffers = nullptr;
    AVBufferRef *m_surfaces = nullptr;
    AVBufferRef *m_converted = nullptr;
    VADisplay m_display = nullptr;
    VAConfigID m_config = VA_INVALID_ID;
    VAContextID m_context = VA_INVALID_ID;
    bool m_flip = false;
    // How the GPU's driver wants to be told of the colors that go in and out.
    int m_inputStandard = 0;
    int m_outputStandard = 0;
    QString m_error;
};

