#include "encodinggpu.h"

#include <QCommandLineParser>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>

#include <cstdio>

#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>

#include <drm_fourcc.h>

extern "C" {
#include <libavutil/log.h>
}

#include "gpubuffer.h"
#include "gpus.h"
#include "videoencoder.h"

namespace {

constexpr uint32_t kFormats[] = {DRM_FORMAT_XRGB8888,    DRM_FORMAT_ARGB8888,    DRM_FORMAT_XBGR8888,
                                 DRM_FORMAT_ABGR8888,    DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010};
// Large enough for every encoder.
constexpr QSize kTrySize(640, 360);
// A card asleep takes a second or two to wake.
constexpr int kFindLimitMs = 20000;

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
    for (const EncodingGpu::Way way : {EncodingGpu::Way::Vaapi, EncodingGpu::Way::Vulkan}) {
        if (!memory || !gpu.codecs.isEmpty())
            break;
        gpu.way = way;
        gpu.layouts.clear();
        tryOut(gpu, memory);
    }
    if (memory)
        gbm_device_destroy(memory);
    if (fd >= 0)
        ::close(fd);
    return gpu;
}

// Has another process try these GPUs, or every one; false when it came to
// grief over them.
bool askAnother(const QStringList &renderNodes, QList<EncodingGpu> *found) {
    QProcess process;
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    process.start(QStringLiteral("/proc/self/exe"), QStringList(QStringLiteral("gpus")) + renderNodes);
    if (!process.waitForFinished(kFindLimitMs) || process.exitStatus() != QProcess::NormalExit
        || process.exitCode() != 0) {
        process.kill();
        process.waitForFinished();
        return false;
    }
    for (const QJsonValue &gpu : QJsonDocument::fromJson(process.readAllStandardOutput()).array())
        if (const EncodingGpu one = EncodingGpu::fromJson(gpu.toObject()); !one.codecs.isEmpty())
            found->append(one);
    return true;
}

} // namespace

QString EncodingGpu::describe() const {
    return QStringLiteral("%1 (%2)").arg(name.isEmpty() ? renderNode : QStringLiteral("%1 at %2").arg(name, renderNode),
                                         way == Way::Vulkan ? QStringLiteral("Vulkan") : QStringLiteral("VA-API"));
}

QJsonObject EncodingGpu::toJson() const {
    QJsonObject takes;
    for (const QString &codec : codecs) {
        const QSize limit = limits.value(codec);
        takes.insert(codec, QJsonArray{limit.width(), limit.height()});
    }
    // Hexadecimal: JSON's numbers are too short for a layout.
    QJsonObject laid;
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        QJsonArray each;
        for (const uint64_t layout : it.value())
            each.append(QString::number(layout, 16));
        laid.insert(QString::number(it.key(), 16), each);
    }
    return {{"node", renderNode},
            {"name", name},
            {"through", way == Way::Vulkan ? "vulkan" : "va-api"},
            {"buffers", buffers},
            {"codecs", takes},
            {"layouts", laid}};
}

EncodingGpu EncodingGpu::fromJson(const QJsonObject &object) {
    EncodingGpu gpu;
    gpu.renderNode = object["node"].toString();
    gpu.name = object["name"].toString();
    gpu.way = object["through"].toString() == QLatin1String("vulkan") ? Way::Vulkan : Way::Vaapi;
    gpu.buffers = object["buffers"].toString();
    const QJsonObject codecs = object["codecs"].toObject();
    for (const QString &codec : {QStringLiteral("H265"), QStringLiteral("H264")}) {
        if (!codecs.contains(codec))
            continue;
        gpu.codecs << codec;
        const QJsonArray limit = codecs[codec].toArray();
        if (limit.at(0).toInt() > 0)
            gpu.limits.insert(codec, QSize(limit.at(0).toInt(), limit.at(1).toInt()));
    }
    const QJsonObject layouts = object["layouts"].toObject();
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        std::vector<uint64_t> each;
        for (const QJsonValue &layout : it.value().toArray())
            each.push_back(layout.toString().toULongLong(nullptr, 16));
        gpu.layouts.insert(it.key().toUInt(nullptr, 16), each);
    }
    return gpu;
}

QList<EncodingGpu> EncodingGpu::find(const QStringList &renderNodes) {
    QList<EncodingGpu> found;
    if (askAnother(renderNodes, &found))
        return found;
    // One of them crashed its driver, or hung: each by itself, then, so the
    // others still count.
    found.clear();
    for (const QString &node : renderNodes.isEmpty() ? gpus::all() : renderNodes)
        askAnother({node}, &found);
    return found;
}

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
