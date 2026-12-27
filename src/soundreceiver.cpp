#include "soundreceiver.h"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "sound.h"

namespace {

// Waiting longer than this for the last few packets would be heard more than
// they are missed.
constexpr int64_t kLongestWaitUs = 120000;
constexpr int64_t kShortestWaitUs = 10000;
// What to expect of a network before it showed.
constexpr int64_t kFirstWaitUs = 30000;
// On top of the latest packet lately.
constexpr int64_t kSpareUs = 5000;
// A packet this much out of its time starts the count over.
constexpr int64_t kLostCountUs = 1000000;
constexpr int64_t kLatelyUs = 10000000;
// Off by more than this, playing jumps to where it should be; by less, it
// goes a little faster or slower, which no one hears.
constexpr double kJump = 0.1 * sound::kRate;
// Where a jump isn't heard, in a silence, and where the sound broke off
// already, being off by this is enough.
constexpr double kSlack = 0.005 * sound::kRate;
constexpr double kFastest = 0.005;
// How much of what it is off by is made up for in a second.
constexpr double kCatchUp = 0.5;
// Sound that is missing is guessed for this many packets, then it is silence.
constexpr int kGuessed = 5;
// Sound that comes again within this many broke off; later, it had stopped.
constexpr int kBrokeOff = 20;
// Packets that no one reads don't pile up past this many.
constexpr int64_t kKept = 100;
constexpr float kSilence = 1.0f / 32768;

} // namespace

void SoundReceiver::Free::operator()(OpusDecoder *decoder) const {
    opus_decoder_destroy(decoder);
}

void SoundReceiver::Lately::clear() {
    m_now = m_before = m_least ? std::numeric_limits<int64_t>::max() : std::numeric_limits<int64_t>::min();
    m_sinceUs = 0;
}

void SoundReceiver::Lately::add(int64_t value, int64_t nowUs) {
    if (nowUs - m_sinceUs > kLatelyUs) {
        m_before = m_now;
        m_now = value;
        m_sinceUs = nowUs;
    }
    m_now = pick(m_now, value);
}

SoundReceiver::SoundReceiver() : m_samples(size_t(sound::kFrame) * sound::kChannels) {
    int error = OPUS_OK;
    m_decoder.reset(opus_decoder_create(sound::kRate, sound::kChannels, &error));
    if (!m_decoder)
        throw std::runtime_error(opus_strerror(error));
}

SoundReceiver::~SoundReceiver() = default;

bool SoundReceiver::receive(const rtp::Packet &packet, int64_t nowUs) {
    std::lock_guard lock(m_mutex);
    const bool first = nowUs - m_lastUs > kQuietUs;
    m_lastUs = nowUs;
    ++m_stats.packets;

    if (!m_started) {
        m_timestamp = m_origin = packet.timestamp;
        m_latest.add(kFirstWaitUs, nowUs);
        m_started = true;
    }
    m_timestamp += int32_t(packet.timestamp - uint32_t(m_timestamp));
    const auto place = [this](int64_t timestamp) {
        return int64_t(std::floor(double(timestamp - m_origin) / sound::kFrame));
    };
    const int64_t came = nowUs - place(m_timestamp) * sound::kFrameUs;
    if (m_quickest.value() != std::numeric_limits<int64_t>::max()
        && std::abs(came - m_quickest.value()) > kLostCountUs) {
        m_quickest.clear();
        m_latest.clear();
        m_latest.add(kFirstWaitUs, nowUs);
        m_packets.clear();
        m_playing = false;
    }
    m_quickest.add(came, nowUs);
    m_latest.add(came - m_quickest.value(), nowUs);

    for (const rtp::Block &block : rtp::blocks(packet)) {
        if (block.payloadType != sound::kOpusType || block.size == 0)
            continue;
        const int64_t index = place(m_timestamp - int64_t(block.ago));
        // The ones playing just did without are wanted yet: should it wait
        // longer from here, they still play.
        if (!m_playing || index > m_decoded - m_missed)
            m_packets.try_emplace(index, block.data, block.data + block.size);
    }
    m_packets.erase(m_packets.begin(), m_packets.lower_bound(place(m_timestamp) - kKept));
    return first;
}

int64_t SoundReceiver::waitUs() const {
    return std::clamp(m_latest.value() + kSpareUs, kShortestWaitUs, kLongestWaitUs);
}

double SoundReceiver::read(float *samples, size_t frames, int64_t nowUs) {
    std::lock_guard lock(m_mutex);
    if (!m_started || m_quickest.value() == std::numeric_limits<int64_t>::max()) {
        std::fill_n(samples, frames * sound::kChannels, 0.0f);
        return 1;
    }
    // Everything up to here had the time it needs to come.
    const double due = double(nowUs - m_quickest.value() - waitUs()) * sound::kRate / 1e6;
    double behind = due - double(m_position + int64_t(frames));
    if (!m_playing || std::abs(behind) > kJump || (m_silent && std::abs(behind) > kSlack)
        || (m_missed > 0 && behind < -kSlack)) {
        m_position = std::llround(due) - int64_t(frames);
        m_decoded = std::min(m_decoded, int64_t(std::floor(double(m_position) / sound::kFrame)) - 1);
        m_behind = behind = 0;
        m_playing = true;
    }
    // The speaker asks in bursts, so what counts is how it is on the whole.
    m_behind += (behind - m_behind) * std::min(1.0, double(frames) / (0.25 * sound::kRate));

    for (size_t done = 0; done < frames;) {
        const int64_t index = int64_t(std::floor(double(m_position) / sound::kFrame));
        const size_t skip = size_t(m_position - index * sound::kFrame);
        if (index != m_decoded)
            decode(index);
        const size_t take = std::min(frames - done, size_t(sound::kFrame) - skip);
        std::copy_n(m_samples.data() + skip * sound::kChannels, take * sound::kChannels,
                    samples + done * sound::kChannels);
        done += take;
        m_position += int64_t(take);
    }
    return 1 + std::clamp(m_behind * kCatchUp / sound::kRate, -kFastest, kFastest);
}

void SoundReceiver::decode(int64_t index) {
    m_decoded = index;
    const auto packet = m_packets.find(index);
    int decoded = 0;
    if (packet != m_packets.end()) {
        decoded = opus_decode_float(m_decoder.get(), packet->second.data(), opus_int32(packet->second.size()),
                                    m_samples.data(), sound::kFrame, 0);
        if (m_brokeOff && m_missed <= kBrokeOff)
            m_stats.gaps += uint64_t(m_missed);
        m_missed = 0;
        m_brokeOff = false;
    } else if (++m_missed == 1) {
        m_brokeOff = !m_silent;
    }
    if (decoded != sound::kFrame && !m_silent && m_missed <= kGuessed)
        decoded = opus_decode_float(m_decoder.get(), nullptr, 0, m_samples.data(), sound::kFrame, 0);
    if (decoded != sound::kFrame) {
        std::fill(m_samples.begin(), m_samples.end(), 0.0f);
        m_silent = true;
    } else {
        m_silent = std::all_of(m_samples.begin(), m_samples.end(),
                               [](float sample) { return std::abs(sample) < kSilence; });
    }
    m_packets.erase(m_packets.begin(), m_packets.upper_bound(index));
}

bool SoundReceiver::quiet(int64_t nowUs) const {
    std::lock_guard lock(m_mutex);
    return nowUs - m_lastUs > kQuietUs;
}

SoundReceiver::Stats SoundReceiver::stats() const {
    std::lock_guard lock(m_mutex);
    Stats stats = m_stats;
    if (m_started)
        stats.waitMs = int(waitUs() / 1000);
    return stats;
}
