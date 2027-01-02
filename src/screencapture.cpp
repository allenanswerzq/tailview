#include "screencapture.h"

#include <QSize>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-client.h>

#include <drm_fourcc.h>

#include "buffermaker.h"
#include "heap.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "log.h"
#include "videoencoder.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

namespace {

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Enough that the compositor never copies into one the encoder still reads.
constexpr int kSlots = 3;
// How much more memory the process may take on while it encodes before another
// encoder takes over, and after how many pictures to look: first once the
// encoder has all it starts with, then every minute or so.
constexpr size_t kGrowth = 8 * 1024 * 1024;
constexpr int kSettled = 300;
constexpr int kLook = 2000;
// How long after an encoder opened it has all it takes.
constexpr int64_t kOpenedUs = 3'000'000;
// A copy that keeps failing means the screen is gone, or can't be copied.
constexpr int kMaxFailures = 50;

} // namespace

struct ScreenSource::Private {
    struct Output {
        Private *owner = nullptr;
        uint32_t global = 0;
        wl_output *output = nullptr;
        QString connector;
        int x = 0;
        int y = 0;
    };
    struct Slot {
        GpuBuffer memory;
        wl_buffer *buffer = nullptr;
    };

    StreamRequest request;
    // The first is the one in use.
    QList<EncodingGpu> gpus;
    Sink sink;

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    zwlr_screencopy_manager_v1 *screencopy = nullptr;
    uint32_t screencopyVersion = 0;
    zwp_linux_dmabuf_v1 *dmabuf = nullptr;
    // How the desktop lets a buffer lie in memory, by format.
    QHash<uint32_t, std::vector<uint64_t>> layouts;
    std::vector<std::unique_ptr<Output>> outputs;
    Output *target = nullptr;

    std::vector<Slot> buffers;
    uint32_t slotFormat = 0;
    QSize slotSize;
    int nextSlot = 0;

    zwlr_screencopy_frame_v1 *frame = nullptr;
    bool frameWaitsForDamage = false;
    bool frameHasDmabuf = false;
    uint32_t frameFormat = 0;
    QSize frameSize;
    bool frameFlipped = false;
    int frameSlot = -1;

    std::unique_ptr<VideoEncoder> encoder = std::make_unique<VideoEncoder>();
    uint32_t encoderFormat = 0;
    bool encoderFlipped = false;
    // The one to take over from it, which a thread opens, and the one before,
    // which it closes.
    std::unique_ptr<VideoEncoder> spare;
    std::thread preparing;
    std::atomic<bool> prepared{false};
    // Pictures since the encoder started, and what memory it had settled on.
    int64_t pictures = 0;
    size_t settled = 0;
    std::vector<uint8_t> encoded;

    std::thread thread;
    int wake = -1;
    std::atomic<bool> stopping{false};
    std::atomic<bool> keyframe{true};
    bool finished = false;
    int64_t intervalUs = 16667;
    int64_t lastFrameUs = 0;
    // When to ask for the next copy. The desktop copies as it draws, so a
    // copy asked for just after it drew waits for the frame after: asking a
    // whole frame after the last came missed every other one, and a screen
    // at 60 Hz came at 30.
    int64_t dueUs = 0;
    int64_t encodeUs = 0;
    int64_t retryAtUs = 0;
    // When to give back what only opening the encoder took; 0 for not.
    int64_t tidyAtUs = 0;
    int failures = 0;

    // Registry.
    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
        auto *self = static_cast<Private *>(data);
        const std::string_view kind(interface);
        if (kind == wl_output_interface.name && version >= 4) {
            auto output = std::make_unique<Output>();
            output->owner = self;
            output->global = name;
            output->output = static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, 4));
            wl_output_add_listener(output->output, &outputListener, output.get());
            self->outputs.push_back(std::move(output));
        } else if (kind == zwlr_screencopy_manager_v1_interface.name) {
            self->screencopyVersion = std::min(version, 3u);
            self->screencopy = static_cast<zwlr_screencopy_manager_v1 *>(
                wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, self->screencopyVersion));
        } else if (kind == zwp_linux_dmabuf_v1_interface.name && version >= 3) {
            self->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
                wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, 3));
            zwp_linux_dmabuf_v1_add_listener(self->dmabuf, &dmabufListener, self);
        }
    }
    static void globalRemove(void *data, wl_registry *, uint32_t name) {
        auto *self = static_cast<Private *>(data);
        if (self->target && self->target->global == name) {
            // The screen went away under the viewer; it can pick another.
            self->fail(QStringLiteral("display-configuration-changed"));
        }
    }
    static constexpr wl_registry_listener registryListener = {global, globalRemove};

    static void dmabufFormat(void *, zwp_linux_dmabuf_v1 *, uint32_t) {}
    static void dmabufModifier(void *data, zwp_linux_dmabuf_v1 *, uint32_t format, uint32_t high, uint32_t low) {
        static_cast<Private *>(data)->layouts[format].push_back(uint64_t(high) << 32 | low);
    }
    static constexpr zwp_linux_dmabuf_v1_listener dmabufListener = {dmabufFormat, dmabufModifier};

    // Outputs: only the name and position matter here.
    static void geometry(void *data, wl_output *, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char *,
                         const char *, int32_t) {
        auto *output = static_cast<Output *>(data);
        output->x = x;
        output->y = y;
    }
    static void mode(void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {}
    static void done(void *, wl_output *) {}
    static void scale(void *, wl_output *, int32_t) {}
    static void name(void *data, wl_output *, const char *name) {
        static_cast<Output *>(data)->connector = QString::fromUtf8(name);
    }
    static void description(void *, wl_output *, const char *) {}
    static constexpr wl_output_listener outputListener = {geometry, mode, done, scale, name, description};

    // A copy of one frame.
    static void buffer(void *, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void flags(void *data, zwlr_screencopy_frame_v1 *, uint32_t flags) {
        static_cast<Private *>(data)->frameFlipped = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
    }
    static void ready(void *data, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t, uint32_t) {
        static_cast<Private *>(data)->copied();
    }
    static void failed(void *data, zwlr_screencopy_frame_v1 *) {
        static_cast<Private *>(data)->copyFailed();
    }
    static void damage(void *, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void linuxDmabuf(void *data, zwlr_screencopy_frame_v1 *, uint32_t format, uint32_t width, uint32_t height) {
        auto *self = static_cast<Private *>(data);
        self->frameHasDmabuf = true;
        self->frameFormat = format;
        self->frameSize = QSize(int(width), int(height));
    }
    static void bufferDone(void *data, zwlr_screencopy_frame_v1 *) {
        static_cast<Private *>(data)->copyInto();
    }
    static constexpr zwlr_screencopy_frame_v1_listener frameListener = {buffer, flags, ready, failed,
                                                                         damage, linuxDmabuf, bufferDone};

    void fail(const QString &why) {
        if (finished)
            return;
        finished = true;
        stopping = true;
        if (sink.failed)
            sink.failed(why);
    }

    void capture() {
        frameHasDmabuf = false;
        frameFlipped = false;
        frame = zwlr_screencopy_manager_v1_capture_output(screencopy, 1, target->output);
        zwlr_screencopy_frame_v1_add_listener(frame, &frameListener, this);
    }

    void dropFrame() {
        if (frame)
            zwlr_screencopy_frame_v1_destroy(frame);
        frame = nullptr;
        frameWaitsForDamage = false;
    }

    void freeSlots() {
        for (Slot &slot : buffers)
            wl_buffer_destroy(slot.buffer);
        buffers.clear();
        slotFormat = 0;
        slotSize = {};
    }

    // The buffers there are, where they have room for a picture like that.
    std::vector<GpuBuffer> refitted(uint32_t format, QSize size) {
        std::vector<GpuBuffer> memory;
        for (Slot &slot : buffers)
            if (slot.memory.refit(format, size))
                memory.push_back(std::move(slot.memory));
        return memory;
    }

    bool makeSlots(uint32_t format, QSize size) {
        if (!buffers.empty() && slotFormat == format && slotSize == size)
            return true;
        std::vector<GpuBuffer> memory = refitted(format, size);
        freeSlots();
        if (memory.empty()) {
            // Laid out in a way both the desktop and the encoder know.
            const std::vector<uint64_t> &desktops = layouts[format];
            std::vector<uint64_t> shared;
            for (const uint64_t layout : gpus.first().layouts.value(format))
                if (std::find(desktops.begin(), desktops.end(), layout) != desktops.end())
                    shared.push_back(layout);
            memory = buffermaker::make(gpus.first().buffers, format, size, shared, kSlots);
        }
        if (memory.empty())
            return false;
        for (GpuBuffer &one : memory) {
            Slot slot;
            slot.memory = std::move(one);
            const ScreenBuffer &screen = slot.memory.screen();
            zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
            zwp_linux_buffer_params_v1_add(params, screen.fd, 0, screen.offset, screen.stride,
                                           uint32_t(screen.modifier >> 32), uint32_t(screen.modifier & 0xffffffff));
            slot.buffer = zwp_linux_buffer_params_v1_create_immed(params, size.width(), size.height(), format, 0);
            zwp_linux_buffer_params_v1_destroy(params);
            buffers.push_back(std::move(slot));
        }
        slotFormat = format;
        slotSize = size;
        return true;
    }

    VideoEncoder::Settings settings() const {
        VideoEncoder::Settings wanted;
        wanted.codec = request.codec;
        wanted.fps = request.fps;
        wanted.maxSize = request.maxSize;
        return wanted;
    }

    // A graphics driver can keep a little of every picture for as long as the
    // GPU is open: NVIDIA's keeps some hundred bytes, which a day of watching
    // makes hundreds of megabytes. So once that adds up, another encoder opens
    // the GPU anew while this one goes on, and takes over when it is ready. The
    // viewer sees a keyframe.
    void watchMemory() {
        ++pictures;
        if (preparing.joinable() || (pictures != kSettled && pictures % kLook != 0))
            return;
        const size_t now = heap::used();
        if (pictures <= kSettled || settled == 0) {
            settled = now;
            return;
        }
        if (now < settled + kGrowth)
            return;
        Log::line(QStringLiteral("Encoding took %1 MB more after %2 pictures: starting the encoder anew")
                      .arg((now - settled) / (1024 * 1024))
                      .arg(pictures));
        prepared = false;
        spare = std::make_unique<VideoEncoder>();
        preparing = std::thread([this, next = spare.get(), wanted = settings(), gpu = gpus.first(),
                                 format = encoderFormat, size = encoder->sourceSize(), flipped = encoderFlipped] {
            next->openHardware(wanted, gpu, format, size, flipped, nullptr);
            prepared = true;
        });
    }

    // Has the one that is ready take over.
    void takeOver() {
        if (!preparing.joinable() || !prepared)
            return;
        preparing.join();
        pictures = 0;
        settled = 0;
        if (!spare)
            return;
        if (spare->isOpen()) {
            std::swap(encoder, spare);
            keyframe = true;
            tidyAtUs = nowUs() + kOpenedUs;
        }
        // Closing a GPU takes a few pictures' time as well.
        prepared = false;
        preparing = std::thread([this, done = std::move(spare)]() mutable {
            done.reset();
            heap::giveBack();
            prepared = true;
        });
    }

    void dropSpare() {
        if (preparing.joinable())
            preparing.join();
        spare.reset();
    }

    // The GPU in use won't encode: goes on with the next one there is.
    void nextGpu(const QString &why) {
        dropSpare();
        const QString left = gpus.takeFirst().describe();
        dropFrame();
        freeSlots();
        if (gpus.isEmpty()) {
            fail(why);
            return;
        }
        Log::line(QStringLiteral("%1 won't encode this screen now, so %2 does: %3")
                      .arg(left, gpus.first().describe(), why));
        keyframe = true;
        lastFrameUs = 0;
    }

    void copyInto() {
        if (!frameHasDmabuf) {
            fail(QStringLiteral("The desktop offers no GPU buffer to copy its screen into."));
            return;
        }
        if (!makeSlots(frameFormat, frameSize)) {
            nextGpu(QStringLiteral("The GPU can't make a buffer for a %1 × %2 screen.")
                     .arg(frameSize.width())
                     .arg(frameSize.height()));
            return;
        }
        frameSlot = nextSlot;
        nextSlot = (nextSlot + 1) % int(buffers.size());
        // The first picture, and one the viewer asks for, come at once; the
        // rest wait for the screen to change.
        const bool now = keyframe || lastFrameUs == 0;
        if (now)
            zwlr_screencopy_frame_v1_copy(frame, buffers[frameSlot].buffer);
        else
            zwlr_screencopy_frame_v1_copy_with_damage(frame, buffers[frameSlot].buffer);
        frameWaitsForDamage = !now;
    }

    void copyFailed() {
        dropFrame();
        if (++failures >= kMaxFailures) {
            fail(QStringLiteral("The desktop won't copy this screen."));
            return;
        }
        retryAtUs = nowUs() + 100000;
    }

    void copied() {
        dropFrame();
        failures = 0;
        const int64_t now = nowUs();
        lastFrameUs = now;
        // A frame after the last was due, which holds a faster screen to the
        // rate asked for, and half a frame from now at the soonest, in time
        // for the next one of a screen at that rate.
        dueUs = std::max(dueUs + intervalUs, now + intervalUs / 2);
        // This copy, before the next one starts filling in what describes it.
        const QSize size = frameSize;
        const bool flipped = frameFlipped;
        const ScreenBuffer picture = buffers[frameSlot].memory.screen();
        // An encode still going when the next copy is due would hold it up:
        // ask first, so the compositor copies while the GPU encodes. The next
        // copy goes into another buffer.
        if (now + encodeUs >= dueUs && !stopping) {
            capture();
            wl_display_flush(display);
        }
        takeOver();
        if (!encoder->isOpen() || encoder->sourceSize() != size || encoderFormat != picture.format
            || encoderFlipped != flipped) {
            QString error;
            if (!encoder->openHardware(settings(), gpus.first(), picture.format, size, flipped, &error)) {
                nextGpu(error);
                return;
            }
            encoderFormat = picture.format;
            encoderFlipped = flipped;
            keyframe = true;
            tidyAtUs = now + kOpenedUs;
        }
        const bool key = keyframe.exchange(false);
        bool wasKey = false;
        encoded.clear();
        if (!encoder->encode(picture, key, now, encoded, &wasKey)) {
            const QString why = encoder->lastError();
            encoder->close();
            nextGpu(why);
            return;
        }
        watchMemory();
        // How long encoding takes, smoothed.
        const int64_t took = nowUs() - now;
        encodeUs = encodeUs ? (encodeUs * 7 + took) / 8 : took;
        if (key && !wasKey)
            keyframe = true;
        if (!encoded.empty() && sink.frame)
            sink.frame(encoded.data(), encoded.size(), wasKey);
    }

    void run() {
        pollfd fds[2] = {{wl_display_get_fd(display), POLLIN, 0}, {wake, POLLIN, 0}};
        while (!stopping) {
            const int64_t now = nowUs();
            if (tidyAtUs && now >= tidyAtUs) {
                // Once no other thread has a driver to open or close.
                const bool busy = preparing.joinable() && !prepared;
                tidyAtUs = busy ? now + kOpenedUs : 0;
                if (!busy)
                    heap::giveBack();
            }
            const int64_t due = std::max(dueUs, retryAtUs);
            if (!frame && (now >= due || lastFrameUs == 0))
                capture();
            while (wl_display_prepare_read(display) != 0)
                wl_display_dispatch_pending(display);
            if (wl_display_flush(display) < 0 && errno != EAGAIN) {
                wl_display_cancel_read(display);
                fail(QStringLiteral("The desktop went away."));
                break;
            }
            int64_t until = frame ? INT64_MAX : due;
            if (tidyAtUs)
                until = std::min(until, tidyAtUs);
            const int timeout = until == INT64_MAX ? -1 : int(std::max<int64_t>(0, (until - nowUs()) / 1000 + 1));
            fds[0].revents = fds[1].revents = 0;
            const int ready = poll(fds, 2, timeout);
            if (ready > 0 && (fds[0].revents & POLLIN)) {
                if (wl_display_read_events(display) < 0) {
                    fail(QStringLiteral("The desktop went away."));
                    break;
                }
            } else {
                wl_display_cancel_read(display);
            }
            if ((fds[0].revents & (POLLERR | POLLHUP)) || wl_display_dispatch_pending(display) < 0) {
                fail(QStringLiteral("The desktop went away."));
                break;
            }
            if (fds[1].revents & POLLIN) {
                uint64_t count;
                [[maybe_unused]] const ssize_t got = read(wake, &count, sizeof count);
                // A copy waiting for the screen to change won't do for a
                // keyframe the viewer is waiting on: copy it now.
                if (keyframe && frame && frameWaitsForDamage) {
                    dropFrame();
                    lastFrameUs = 0;
                }
            }
        }
        dropFrame();
        wl_display_flush(display);
    }

    void release() {
        dropSpare();
        encoder->close();
        dropFrame();
        freeSlots();
        if (screencopy)
            zwlr_screencopy_manager_v1_destroy(screencopy);
        if (dmabuf)
            zwp_linux_dmabuf_v1_destroy(dmabuf);
        for (auto &output : outputs)
            wl_output_release(output->output);
        outputs.clear();
        if (registry)
            wl_registry_destroy(registry);
        if (display)
            wl_display_disconnect(display);
        screencopy = nullptr;
        dmabuf = nullptr;
        registry = nullptr;
        display = nullptr;
        target = nullptr;
        if (wake >= 0)
            ::close(wake);
        wake = -1;
    }
};

ScreenSource::ScreenSource(const StreamRequest &request, const QList<EncodingGpu> &gpus)
    : d(std::make_unique<Private>()) {
    d->request = request;
    const QString codec = request.codec == VideoCodec::H265 ? QStringLiteral("H265") : QStringLiteral("H264");
    for (const EncodingGpu &gpu : gpus)
        if (gpu.codecs.contains(codec))
            d->gpus << gpu;
    d->intervalUs = 1000000 / std::clamp(request.fps, 1, 240);
}

ScreenSource::~ScreenSource() {
    stop();
}

bool ScreenSource::start(Sink sink, QString *error) {
    const auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        d->release();
        return false;
    };
    d->sink = std::move(sink);
    d->display = wl_display_connect(nullptr);
    if (!d->display)
        return fail(QStringLiteral("Can't reach the desktop: no Wayland compositor answers."));
    d->registry = wl_display_get_registry(d->display);
    wl_registry_add_listener(d->registry, &Private::registryListener, d.get());
    // Once for the globals, once for the outputs' names.
    wl_display_roundtrip(d->display);
    wl_display_roundtrip(d->display);
    if (!d->screencopy || d->screencopyVersion < 3)
        return fail(QStringLiteral("The desktop can't copy its screens (it lacks wlr-screencopy version 3)."));
    if (!d->dmabuf)
        return fail(QStringLiteral("The desktop can't share GPU buffers (it lacks linux-dmabuf)."));
    for (const auto &output : d->outputs) {
        if (d->request.display.isEmpty() ? (output->x == 0 && output->y == 0) : output->connector == d->request.display)
            d->target = output.get();
    }
    if (!d->target && d->request.display.isEmpty() && !d->outputs.empty())
        d->target = d->outputs.front().get();
    if (!d->target)
        return fail(QStringLiteral("There is no display named %1 here.").arg(d->request.display));
    if (d->gpus.isEmpty())
        return fail(QStringLiteral("No GPU here encodes video that way."));
    d->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    d->thread = std::thread([this] { d->run(); });
    return true;
}

void ScreenSource::requestKeyframe() {
    d->keyframe = true;
    if (d->wake >= 0) {
        const uint64_t one = 1;
        [[maybe_unused]] const ssize_t put = write(d->wake, &one, sizeof one);
    }
}

void ScreenSource::stop() {
    if (d->thread.joinable()) {
        d->stopping = true;
        const uint64_t one = 1;
        [[maybe_unused]] const ssize_t put = write(d->wake, &one, sizeof one);
        d->thread.join();
    }
    d->sink = {};
    d->release();
}
