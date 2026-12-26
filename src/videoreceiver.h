#pragma once

// Turns the host's video RTP packets back into whole encoded frames: puts
// packets back in order, asks again for the ones that went missing, unwraps
// the retransmissions, and depacketizes H.264 (RFC 6184) and H.265 (RFC 7798)
// into Annex B access units. A packet that never comes back breaks the frame
// that needed it and every frame after it, so then the receiver drops them
// and asks for keyframes until one arrives whole.

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "rtp.h"

enum class VideoCodec { H264, H265 };

struct EncodedFrame {
    std::vector<uint8_t> data;
    uint32_t timestamp = 0;
    bool keyframe = false;
    VideoCodec codec = VideoCodec::H264;
    int64_t receivedUs = 0;
};

class VideoReceiver {
public:
    struct Config {
        VideoCodec codec = VideoCodec::H264;
        int payloadType = -1;
        int rtxPayloadType = -1;
        uint32_t localSsrc = 1;
    };
    struct Stats {
        uint64_t packets = 0;
        uint64_t bytes = 0;
        uint64_t frames = 0;
        uint64_t keyframes = 0;
        uint64_t nacked = 0;
        uint64_t recovered = 0;
        uint64_t lost = 0;
        uint64_t keyframeRequests = 0;
    };

    explicit VideoReceiver(Config config);

    const Config &config() const { return m_config; }
    // An RTP packet on the video's payload type or its retransmission one.
    void receive(const rtp::Packet &packet, int64_t nowUs);
    void senderReport(const rtp::SenderReport &report, int64_t nowUs);
    // The timers: asks again for missing packets, gives up on them, and
    // reports reception. Call every few milliseconds.
    void poll(int64_t nowUs);
    // Asks the host for a keyframe, at most once per round trip or so; one
    // asked for sooner goes out when that is over.
    void requestKeyframe(int64_t nowUs);
    void setRoundTrip(int64_t us) { m_rttUs = us > 0 ? us : m_rttUs; }

    std::function<void(EncodedFrame &&)> onFrame;
    std::function<void(std::vector<uint8_t> &&)> sendRtcp;

    Stats stats() const { return m_stats; }
    uint32_t mediaSsrc() const { return m_ssrc; }
    bool waitingForKeyframe() const { return m_waitForKeyframe; }

private:
    struct Stored {
        uint32_t timestamp = 0;
        bool marker = false;
        std::vector<uint8_t> payload;
    };
    struct Missing {
        int64_t sinceUs = 0;
        int64_t lastNackUs = 0;
        int nacks = 0;
    };

    void reset();
    void assemble(int64_t nowUs);
    bool findKeyframe();
    void skipBrokenFrame(int64_t gone);
    bool startsKeyframe(const std::vector<uint8_t> &payload) const;
    bool depacketize(const std::vector<uint8_t> &payload, std::vector<uint8_t> &out) const;
    void sendReport(int64_t nowUs);

    Config m_config;
    uint32_t m_ssrc = 0;
    rtp::SequenceUnwrapper m_unwrapper;
    std::map<int64_t, Stored> m_packets;
    // The packets still hoped for. One that isn't here either, though later
    // ones came, is gone for good, and so is the frame it was part of.
    std::map<int64_t, Missing> m_missing;
    // Every sequence number below m_next was delivered or dropped, and
    // m_next is where the next frame starts.
    int64_t m_next = -1;
    int64_t m_highest = -1;
    int64_t m_first = -1;
    int64_t m_lastArrivalUs = 0;
    int64_t m_lastTailNackUs = 0;
    int m_tailNacks = 0;
    bool m_waitForKeyframe = true;
    // A keyframe is needed that hasn't been asked for yet.
    bool m_keyframeDue = false;
    int64_t m_lastKeyframeRequestUs = -1'000'000'000;
    int64_t m_rttUs = 20000;

    // What a receiver report says, per RFC 3550 appendix A.
    uint64_t m_received = 0;
    int64_t m_expectedPrior = 0;
    uint64_t m_receivedPrior = 0;
    double m_jitter = 0;
    int64_t m_lastTransit = 0;
    bool m_haveTransit = false;
    uint32_t m_lastSenderReport = 0;
    int64_t m_lastSenderReportUs = 0;
    int64_t m_lastReportUs = 0;

    Stats m_stats;
};
