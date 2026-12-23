#pragma once

// One decoded picture of the remote screen: a frame in the GPU's memory, as
// VA-API leaves it, or in the computer's, as the software decoders do. The
// window draws one in the GPU's memory from there; a copy is only made when
// something asks for one. The decoder's surface is free for the next frame
// once the last reference to the picture goes.

#include <QImage>
#include <QSize>

#include <memory>

struct AVFrame;

class Picture {
public:
    // Takes a reference to frame, and waits for the GPU to finish drawing it.
    explicit Picture(const AVFrame *frame);
    ~Picture();
    Picture(const Picture &) = delete;
    Picture &operator=(const Picture &) = delete;

    QSize size() const;
    // As the decoder made it.
    const AVFrame *frame() const { return m_frame; }
    // The frame's planes as dmabufs (AV_PIX_FMT_DRM_PRIME), or null when it
    // isn't in the GPU's memory or the driver doesn't hand it out.
    const AVFrame *dmabuf() const { return m_dmabuf; }
    // The frame in the computer's memory, copied there when it isn't, or null
    // when that fails. The caller frees it.
    AVFrame *inMemory() const;
    // In RGB, or a null image when that fails.
    QImage toImage() const;

private:
    AVFrame *m_frame = nullptr;
    AVFrame *m_dmabuf = nullptr;
};

using PicturePointer = std::shared_ptr<const Picture>;

