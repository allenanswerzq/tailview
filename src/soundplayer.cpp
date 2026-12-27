#include "soundplayer.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <cstring>

#include "sound.h"

struct SoundPlayer::Events {
    static void stateChanged(void *data, pw_stream_state, pw_stream_state state, const char *) {
        auto *self = static_cast<SoundPlayer *>(data);
        if (state == PW_STREAM_STATE_ERROR)
            self->m_lost = true;
        // Its number is known from here on.
        else if (state == PW_STREAM_STATE_PAUSED)
            self->chooseSpeaker();
    }

    static void process(void *data) { static_cast<SoundPlayer *>(data)->play(); }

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

std::unique_ptr<SoundPlayer> SoundPlayer::make(Read read, std::string *error) {
    std::unique_ptr<SoundPlayer> player(new SoundPlayer(std::move(read)));
    PipeWire::Handlers handlers;
    SoundPlayer *self = player.get();
    handlers.ready = [self] { self->makeStream(); };
    handlers.speakerChanged = [self] { self->chooseSpeaker(); };
    handlers.lost = [self](const std::string &) { self->m_lost = true; };
    if (!player->m_pipewire.open(std::move(handlers), error))
        return nullptr;
    return player;
}

SoundPlayer::SoundPlayer(Read read) : m_read(std::move(read)) {}

SoundPlayer::~SoundPlayer() {
    m_pipewire.close([this] {
        if (m_stream) {
            spa_hook_remove(m_hook.get());
            pw_stream_destroy(m_stream);
        }
    });
}

void SoundPlayer::makeStream() {
    const std::string latency = std::to_string(sound::kFrame) + "/" + std::to_string(sound::kRate);
    pw_properties *properties = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_APP_NAME, "Tailview", PW_KEY_NODE_NAME,
        "tailview-viewer", PW_KEY_NODE_DESCRIPTION, "Tailview", PW_KEY_NODE_LATENCY, latency.c_str(),
        // Where it plays follows the desktop, and isn't kept from the time
        // it was sent past this computer's own.
        "state.restore-target", "false", nullptr);
    m_speaker = m_pipewire.speaker() == sound::kSpeaker ? std::string() : m_pipewire.speaker();
    m_stream = pw_stream_new(m_pipewire.core(), "Tailview", properties);
    if (!m_stream) {
        m_lost = true;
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
    int flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS;
    if (!m_playing)
        flags |= PW_STREAM_FLAG_INACTIVE;
    if (pw_stream_connect(m_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, pw_stream_flags(flags), parameters, 1) < 0)
        m_lost = true;
}

void SoundPlayer::chooseSpeaker() {
    if (!m_stream || pw_stream_get_node_id(m_stream) == SPA_ID_INVALID)
        return;
    const bool own = m_pipewire.speaker() == sound::kSpeaker;
    if (!own && !m_pipewire.speaker().empty())
        m_speaker = m_pipewire.speaker();
    if (own == m_sent)
        return;
    std::string past;
    if (own)
        past = m_speaker.empty() ? m_pipewire.speakerBesides(sound::kSpeaker) : m_speaker;
    m_pipewire.playTo(pw_stream_get_node_id(m_stream), past);
    m_sent = own;
}

void SoundPlayer::setPlaying(bool playing) {
    const PipeWire::Lock lock(m_pipewire);
    if (playing == m_playing)
        return;
    m_playing = playing;
    if (m_stream)
        pw_stream_set_active(m_stream, playing);
}

void SoundPlayer::play() {
    pw_buffer *buffer = pw_stream_dequeue_buffer(m_stream);
    if (!buffer)
        return;
    spa_data &data = buffer->buffer->datas[0];
    if (data.data) {
        constexpr uint32_t stride = sizeof(float) * sound::kChannels;
        uint32_t frames = data.maxsize / stride;
        if (buffer->requested > 0)
            frames = std::min(frames, uint32_t(buffer->requested));
        const double rate = m_read(static_cast<float *>(data.data), frames);
        data.chunk->offset = 0;
        data.chunk->stride = stride;
        data.chunk->size = frames * stride;
        // PipeWire counts how long to make the sound, not how fast it goes.
        if (rate != m_rate)
            pw_stream_set_rate(m_stream, 1 / (m_rate = rate));
    }
    pw_stream_queue_buffer(m_stream, buffer);
}
