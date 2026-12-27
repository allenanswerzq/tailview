#pragma once

// The watched computer's sound, from packets as the network brings them to
// samples as the speaker takes them. It plays each packet as late as the
// latest ones lately needed, and no later, and says how much faster or slower
// to play, so two computers' clocks don't drift apart.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "rtp.h"

struct OpusDecoder;

class SoundReceiver {
public:
    // No packet for this long is silence there.
    static constexpr int64_t kQuietUs = 5000000;

    struct Stats {
        uint64_t packets = 0;
        // Packets' worth of sound that wasn't there in time, and was guessed.
        uint64_t gaps = 0;
        // How long a packet waits for the ones that take longer.
        int waitMs = 0;
    };

    SoundReceiver();
    ~SoundReceiver();

    // From the network's thread. True for the first after a silence.
    bool receive(const rtp::Packet &packet, int64_t nowUs);
    // From the speaker's thread: what plays next, interleaved, and how fast
    // to play from here, 1 being as it was recorded.
    double read(float *samples, size_t frames, int64_t nowUs);

    bool quiet(int64_t nowUs) const;
    Stats stats() const;

private:
    // The extreme of the last ten to twenty seconds.
    class Lately {
    public:
        explicit Lately(bool least) : m_least(least) { clear(); }
        void add(int64_t value, int64_t nowUs);
        int64_t value() const { return pick(m_now, m_before); }
        void clear();

    private:
        int64_t pick(int64_t a, int64_t b) const { return (a < b) == m_least ? a : b; }
        bool m_least;
        int64_t m_now = 0;
        int64_t m_before = 0;
        int64_t m_sinceUs = 0;
    };

    void decode(int64_t index);
    int64_t waitUs() const;

    struct Free {
        void operator()(OpusDecoder *decoder) const;
    };
    mutable std::mutex m_mutex;
    std::unique_ptr<OpusDecoder, Free> m_decoder;
    // By their place in time, counted in packets from the first.
    std::map<int64_t, std::vector<uint8_t>> m_packets;
    bool m_started = false;
    int64_t m_lastUs = std::numeric_limits<int64_t>::min() / 2;
    // The latest packet's timestamp, unwrapped, and the first one's.
    int64_t m_timestamp = 0;
    int64_t m_origin = 0;
    // When a packet that took no longer than any other lately would have come,
    // had it been the first; and how much longer they took.
    Lately m_quickest{true};
    Lately m_latest{false};

    // Where in time playing is, in samples from the first packet.
    bool m_playing = false;
    int64_t m_position = 0;
    double m_behind = 0;
    int64_t m_decoded = -1;
    std::vector<float> m_samples;
    // Packets not there in time, up to now, and whether something played
    // before them.
    int m_missed = 0;
    bool m_brokeOff = false;
    bool m_silent = true;
    Stats m_stats;
};
