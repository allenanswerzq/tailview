#include "gputrial.h"

#include <QCommandLineParser>
#include <QJsonArray>
#include <QJsonDocument>

#include <cstdio>

#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>

#include <drm_fourcc.h>

extern "C" {
#include <libavutil/log.h>
}

#include "encodinggpu.h"
#include "gpubuffer.h"
#include "gpus.h"
#include "videoencoder.h"
#include "vulkandevice.h"

namespace {

constexpr uint32_t kFormats[] = {DRM_FORMAT_XRGB8888,    DRM_FORMAT_ARGB8888,    DRM_FORMAT_XBGR8888,
                                 DRM_FORMAT_ABGR8888,    DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010};
// Large enough for every encoder.
constexpr QSize kTrySize(640, 360);

QString nameOf(VideoCodec codec) {
    return codec == VideoCodec::H265 ? QStringLiteral("H265") : QStringLiteral("H264");
}

// Has the GPU encode a picture in each codec, and notes those that came out.
void tryOut(EncodingGpu &gpu, gbm_device *memory) {
    VideoEncoder encoder;
    for (const VideoCodec codec : {VideoCodec::H265, VideoCodec::H264}) {
        VideoEncoder::Settings settings;
        settings.codec = codec;
        if (!encoder.openHardware(settings, gpu, DRM_FORMAT_XRGB8888, kTrySize, false, nullptr))
            continue;
        if (gpu.layouts.isEmpty())
            for (const uint32_t format : kFormats)
                gpu.layouts.insert(format, encoder.layouts(format));
        GpuBuffer buffer;
        std::vector<uint8_t> encoded;
        bool key = false;
        if (!buffer.make(memory, DRM_FORMAT_XRGB8888, kTrySize, gpu.layouts.value(DRM_FORMAT_XRGB8888))
            || !encoder.encode(buffer.screen(), true, 0, encoded, &key) || !key)
            continue;
        gpu.codecs << nameOf(codec);
        if (const QSize limit = encoder.limit(codec); !limit.isEmpty())
            gpu.limits.insert(nameOf(codec), limit);
    }
}

// What the GPU at this render node encodes, and how; with no codecs when it
// doesn't.
EncodingGpu tryOut(const QString &node) {
    EncodingGpu gpu;
    gpu.renderNode = node;
    gpu.name = gpus::name(node);
    // The desktop draws into them, so they are its GPU's to make.
    gpu.buffers = gpus::desktop().isEmpty() ? node : gpus::desktop();
    const int fd = ::open(gpu.buffers.toUtf8().constData(), O_RDWR | O_CLOEXEC);
    gbm_device *memory = fd >= 0 ? gbm_create_device(fd) : nullptr;
    // VA-API first: it is the longer tried of the two.
    if (memory)
        tryOut(gpu, memory);
    if (memory && gpu.codecs.isEmpty()) {
        gpu.way = EncodingGpu::Way::Vulkan;
        // A GPU can have several drivers, and not all of them encode.
        QStringList drivers = vulkandevice::drivers(node);
        if (drivers.isEmpty())
            drivers << QString();
        for (const QString &driver : std::as_const(drivers)) {
            gpu.driver = driver;
            gpu.layouts.clear();
            if (!driver.isEmpty())
                vulkandevice::loadOnly({driver});
            tryOut(gpu, memory);
            if (!driver.isEmpty())
                vulkandevice::loadOnly({});
            if (!gpu.codecs.isEmpty())
                break;
        }
    }
    if (memory)
        gbm_device_destroy(memory);
    if (fd >= 0)
        ::close(fd);
    return gpu;
}

} // namespace

int runGpus(const QStringList &arguments) {
    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Tries this computer's GPUs, and prints what each encodes as JSON, the one a host prefers first."));
    parser.addHelpOption();
    parser.addPositionalArgument(QStringLiteral("node"), QStringLiteral("Only this one, like /dev/dri/renderD128."),
                                 QStringLiteral("[node...]"));
    parser.process(arguments);
    // A GPU that can't is no error here, whatever its driver and libav say.
    av_log_set_level(AV_LOG_FATAL);
    QJsonArray tried;
    for (const QString &node : parser.positionalArguments().isEmpty() ? gpus::cardsFirst() : parser.positionalArguments())
        tried.append(tryOut(node).toJson());
    std::fputs(QJsonDocument(tried).toJson().constData(), stdout);
    return 0;
}
