#include "soundencoder.h"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "rtp.h"
#include "sound.h"

namespace {

// Nothing anyone tells from the original, at a tenth of what the picture takes.
constexpr int kBitrate = 128000;
// Quieter than the last bit of 16.
constexpr float kSilence = 1.0f / 65536;
// Silence this long, in packets, and no more goes: enough for the end of a
// sound to be heard out.
constexpr int kSilentPackets = 20;
// The sound stopped coming for this long: it takes up again at the time it is.
constexpr int64_t kGapUs = 100000;

} // namespace

void SoundEncoder::Free::operator()(OpusEncoder *encoder) const {
    opus_encoder_destroy(encoder);
}

SoundEncoder::SoundEncoder(Send send) : m_send(std::move(send)) {
    int error = OPUS_OK;
    m_encoder.reset(opus_encoder_create(sound::kRate, sound::kChannels, OPUS_APPLICATION_AUDIO, &error));
    if (!m_encoder)
        throw std::runtime_error(opus_strerror(error));
    opus_encoder_ctl(m_encoder.get(), OPUS_SET_BITRATE(kBitrate));
    m_pending.reserve(sound::kFrame * sound::kChannels);
}

SoundEncoder::~SoundEncoder() = default;

void SoundEncoder::play(const float *samples, size_t frames, int64_t nowUs) {
    if (nowUs - m_lastUs > kGapUs) {
        m_playing = false;
        m_pending.clear();
    }
    m_lastUs = nowUs;
    const size_t whole = size_t(sound::kFrame) * sound::kChannels;
    for (size_t left = frames * sound::kChannels; left > 0;) {
        const size_t take = std::min(left, whole - m_pending.size());
        m_pending.insert(m_pending.end(), samples, samples + take);
        samples += take;
        left -= take;
        if (m_pending.size() == whole) {
            encode(nowUs);
            m_pending.clear();
        }
    }
}

void SoundEncoder::encode(int64_t nowUs) {
    const bool silent = std::all_of(m_pending.begin(), m_pending.end(),
                                    [](float sample) { return std::abs(sample) < kSilence; });
    m_silent = silent ? m_silent + 1 : 0;
    if (silent && (!m_playing || m_silent > kSilentPackets)) {
        m_playing = false;
        return;
    }
    // Packets follow each other by what they play; after a silence, or should
    // the desktop have skipped some, the clock says where they are.
    const int64_t clock = nowUs / sound::kFrameUs;
    if (!m_playing || clock - m_next > kGapUs / sound::kFrameUs) {
        m_next = std::max(m_next, clock);
        m_before.clear();
    }
    m_playing = true;
    const int64_t at = m_next++;

    std::vector<uint8_t> packet(1275);
    const int size = opus_encode_float(m_encoder.get(), m_pending.data(), sound::kFrame, packet.data(),
                                       opus_int32(packet.size()));
    if (size <= 0) {
        m_before.clear();
        return;
    }
    packet.resize(size_t(size));
    m_send(rtp::redundant(sound::kOpusType, packet, m_before, sound::kFrame), uint32_t(at * sound::kFrame));
    m_before = std::move(packet);
}
