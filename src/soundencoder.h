#pragma once

// Turns what a computer plays into packets for its viewers: Opus, 10 ms each,
// with the packet before it once more, so one that gets lost is no loss.
// Nothing goes while nothing plays.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct OpusEncoder;

class SoundEncoder {
public:
    // One packet's payload (RFC 2198), and the time it plays at, which goes on
    // through silence.
    using Send = std::function<void(const std::vector<uint8_t> &payload, uint32_t timestamp)>;

    explicit SoundEncoder(Send send);
    ~SoundEncoder();

    // What plays next, interleaved, as sound.h has it; nowUs is a steady clock.
    void play(const float *samples, size_t frames, int64_t nowUs);

private:
    void encode(int64_t nowUs);

    struct Free {
        void operator()(OpusEncoder *encoder) const;
    };
    std::unique_ptr<OpusEncoder, Free> m_encoder;
    Send m_send;
    std::vector<float> m_pending;
    std::vector<uint8_t> m_before;
    // The next packet's place in time, in packets.
    int64_t m_next = 0;
    int64_t m_lastUs = 0;
    int m_silent = 0;
    bool m_playing = false;
};
