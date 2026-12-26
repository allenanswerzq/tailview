#pragma once

// A ScreenConverter that works through VA-API's video processor, next to the
// encoder of the same GPU: the usual way on Intel's and AMD's.

#include "screenconverter.h"

#include <va/va.h>

class VaapiConverter : public ScreenConverter {
public:
    ~VaapiConverter() override { close(); }

    bool open(const QString &renderNode, uint32_t format, QSize source, QSize output, bool flip) override;
    void close() override;
    AVBufferRef *frames() const override { return m_converted; }
    AVFrame *convert(const ScreenBuffer &picture) override;
    QSize limit(VideoCodec codec) const override;
    std::vector<uint64_t> layouts(uint32_t) const override { return {}; }

private:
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
};
