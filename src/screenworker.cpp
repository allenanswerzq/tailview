#include "screenworker.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <csignal>
#include <cstdio>
#include <mutex>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include "encodinggpu.h"
#include "log.h"
#include "screencapture.h"
#include "screenwire.h"
#include "vulkandevice.h"

using namespace screenwire;

int runScreen() {
    // systemd stops a whole service at once. The host says goodbye to its
    // viewers first, then closes the socket.
    std::signal(SIGTERM, SIG_IGN);
    std::signal(SIGINT, SIG_IGN);
    // Else a list of processes calls it by a number, after the link it started
    // from.
    pthread_setname_np(pthread_self(), "tailview-screen");
    Kind kind;
    std::vector<uint8_t> data;
    if (!read(kSocket, &kind, &data) || kind != Kind::Request) {
        std::fprintf(stderr, "tailview host runs this itself, for each viewer.\n");
        return 1;
    }
    fcntl(kSocket, F_SETFD, FD_CLOEXEC);

    const QJsonObject json =
        QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(data.data()), qsizetype(data.size()))).object();
    StreamRequest request;
    request.display = json["display"].toString();
    request.codec = json["h265"].toBool() ? VideoCodec::H265 : VideoCodec::H264;
    request.fps = json["fps"].toInt();
    request.maxSize = QSize(json["maxWidth"].toInt(-1), json["maxHeight"].toInt(-1));
    QList<EncodingGpu> gpus;
    for (const QJsonValue &gpu : json["gpus"].toArray())
        gpus << EncodingGpu::fromJson(gpu.toObject());
    QStringList drivers;
    for (const EncodingGpu &gpu : std::as_const(gpus))
        if (gpu.way == EncodingGpu::Way::Vulkan)
            drivers << gpu.driver;
    // Unless one of them needs them all.
    if (!drivers.isEmpty() && !drivers.contains(QString()))
        vulkandevice::loadOnly(drivers);

    std::mutex sending;
    const auto say = [&sending](Kind kind, const void *what, size_t size) {
        std::lock_guard lock(sending);
        send(kSocket, kind, what, size);
    };
    const auto sayText = [&say](Kind kind, const QString &text) {
        const QByteArray bytes = text.toUtf8();
        say(kind, bytes.constData(), size_t(bytes.size()));
    };
    Log::pass([&sayText](const QString &text) { sayText(Kind::Note, text); });

    ScreenSource source(request, gpus);
    VideoSource::Sink sink;
    sink.frame = [&say](const uint8_t *frame, size_t size, bool keyframe) {
        say(keyframe ? Kind::Keyframe : Kind::Frame, frame, size);
    };
    sink.failed = [&sayText](const QString &why) { sayText(Kind::Failed, why); };
    QString error;
    if (!source.start(std::move(sink), &error))
        sayText(Kind::Failed, error);
    while (read(kSocket, &kind, &data))
        if (kind == Kind::WantKeyframe)
            source.requestKeyframe();
    source.stop();
    // Past the drivers' own tidying up: the system takes back everything.
    _exit(0);
}
