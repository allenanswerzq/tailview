#include "soundsink.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "sound.h"
#include "soundencoder.h"

namespace {

int64_t steadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

struct SoundSink::Events {
    static void stateChanged(void *data, pw_stream_state, pw_stream_state state, const char *error) {
        auto *self = static_cast<SoundSink *>(data);
        if (state == PW_STREAM_STATE_ERROR && self->m_sink.failed)
            self->m_sink.failed(QString::fromUtf8(error ? error : "PipeWire gave no reason"));
    }

    static void process(void *data) { static_cast<SoundSink *>(data)->play(); }

    static const pw_stream_events &stream() {
        static const pw_stream_events events = [] {
            pw_stream_events events{};
            events.version = PW_VERSION_STREAM_EVENTS;
            events.state_changed = stateChanged;
            events.process = process;
            return events;
        }();
        return events;
    }
};

SoundSink::SoundSink() = default;

SoundSink::~SoundSink() {
    stop();
}

bool SoundSink::start(Sink sink, QString *error) {
    m_sink = std::move(sink);
    std::string why;
    try {
        m_encoder = std::make_unique<SoundEncoder>(m_sink.packet);
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return false;
    }
    PipeWire::Handlers handlers;
    handlers.ready = [this] { makeSpeaker(); };
    handlers.lost = [this](const std::string &why) {
        if (m_sink.failed)
            m_sink.failed(QString::fromStdString(why));
    };
    if (!m_pipewire.open(std::move(handlers), &why)) {
        if (error)
            *error = QString::fromStdString(why);
        return false;
    }
    return true;
}

void SoundSink::makeSpeaker() {
    // As quick as a packet is long; the desktop goes along with the quickest.
    const std::string latency = std::to_string(sound::kFrame) + "/" + std::to_string(sound::kRate);
    pw_properties *properties =
        pw_properties_new(PW_KEY_MEDIA_CLASS, "Audio/Sink", PW_KEY_NODE_NAME, sound::kSpeaker, PW_KEY_NODE_DESCRIPTION,
                          "Tailview", PW_KEY_NODE_VIRTUAL, "true", PW_KEY_NODE_LATENCY, latency.c_str(), nullptr);
    m_stream = pw_stream_new(m_pipewire.core(), "Tailview", properties);
    if (!m_stream) {
        m_sink.failed(QString::fromUtf8(std::strerror(errno)));
        return;
    }
    m_hook = std::make_unique<spa_hook>();
    std::memset(m_hook.get(), 0, sizeof(spa_hook));
    pw_stream_add_listener(m_stream, m_hook.get(), &Events::stream(), this);

    spa_audio_info_raw format{};
    format.format = SPA_AUDIO_FORMAT_F32;
    format.rate = sound::kRate;
    format.channels = sound::kChannels;
    format.position[0] = SPA_AUDIO_CHANNEL_FL;
    format.position[1] = SPA_AUDIO_CHANNEL_FR;
    uint8_t buffer[1024];
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, buffer, sizeof(buffer));
    const spa_pod *parameters[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format)};
    const int result = pw_stream_connect(m_stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS,
                                         parameters, 1);
    if (result < 0) {
        m_sink.failed(QString::fromUtf8(std::strerror(-result)));
        return;
    }

    // Picked by its name, so WirePlumber turns to it as it appears, and back
    // to what it knows from before once it is gone.
    const std::optional<std::string> picked = m_pipewire.picked();
    if (!picked || PipeWire::nameOf(*picked) != sound::kSpeaker) {
        m_before = picked;
        m_pipewire.pick(PipeWire::named(sound::kSpeaker));
    }
}

void SoundSink::play() {
    while (pw_buffer *buffer = pw_stream_dequeue_buffer(m_stream)) {
        const spa_data &data = buffer->buffer->datas[0];
        if (data.data && data.chunk) {
            const uint32_t offset = std::min(data.chunk->offset, data.maxsize);
            const uint32_t size = std::min(data.chunk->size, data.maxsize - offset);
            m_encoder->play(reinterpret_cast<const float *>(static_cast<const uint8_t *>(data.data) + offset),
                            size / (sizeof(float) * sound::kChannels), steadyUs());
        }
        pw_stream_queue_buffer(m_stream, buffer);
    }
}

void SoundSink::stop() {
    if (!m_pipewire.core())
        return;
    {
        const PipeWire::Lock lock(m_pipewire);
        // Unless someone there picked yet another one since.
        const std::optional<std::string> &picked = m_pipewire.picked();
        if (m_before && picked && PipeWire::nameOf(*picked) == sound::kSpeaker) {
            m_pipewire.pick(*m_before);
            m_pipewire.settle();
        }
        m_before.reset();
    }
    m_pipewire.close([this] {
        if (m_stream) {
            spa_hook_remove(m_hook.get());
            pw_stream_destroy(m_stream);
        }
        m_stream = nullptr;
    });
}
