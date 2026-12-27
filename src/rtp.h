#pragma once

// The RTP and RTCP wire formats the viewer reads and writes. Plain bytes in,
// plain bytes out, so the receive path can be tested without a network.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace rtp {

struct Packet {
    bool marker = false;
    uint8_t payloadType = 0;
    uint16_t sequence = 0;
    uint32_t timestamp = 0;
    uint32_t ssrc = 0;
    const uint8_t *payload = nullptr;
    size_t payloadSize = 0;
    // The transport-wide sequence number, when the packet carries that
    // header extension and its id was negotiated.
    std::optional<uint16_t> transportSequence;
};

inline uint16_t readU16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t readU32(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void appendU16(std::vector<uint8_t> &out, uint16_t value);
void appendU32(std::vector<uint8_t> &out, uint32_t value);

// RTCP shares the port with RTP; its packet types sit at 192 to 223.
bool isRtcp(const uint8_t *data, size_t size);

// Reads an RTP packet in place: the payload points into data. transportCcId
// is the negotiated id of the transport-wide-cc extension, or 0.
std::optional<Packet> parse(const uint8_t *data, size_t size, int transportCcId = 0);

// A sender report's NTP time, middle 32 bits, as a receiver report echoes it.
struct SenderReport {
    uint32_t ssrc = 0;
    uint32_t ntpMiddle = 0;
};
// The sender reports in a compound RTCP packet.
std::vector<SenderReport> senderReports(const uint8_t *data, size_t size);

std::vector<uint8_t> pictureLossIndication(uint32_t sender, uint32_t media);
std::vector<uint8_t> nack(uint32_t sender, uint32_t media, const std::vector<uint16_t> &sequences);

struct ReportBlock {
    uint32_t ssrc = 0;
    uint8_t fractionLost = 0;
    int32_t cumulativeLost = 0;
    uint32_t highestSequence = 0;
    uint32_t jitter = 0;
    uint32_t lastSenderReport = 0;
    uint32_t delaySinceLastSenderReport = 0;
};
std::vector<uint8_t> receiverReport(uint32_t sender, const ReportBlock &block);

// Sound that carries the packet before it once more (RFC 2198), so a lost
// packet costs nothing when the next one comes.
struct Block {
    uint8_t payloadType = 0;
    // How long before the packet's own time it plays, in its clock.
    uint32_t ago = 0;
    const uint8_t *data = nullptr;
    size_t size = 0;
};
// before is the packet before, which played ago earlier, or empty.
std::vector<uint8_t> redundant(uint8_t payloadType, const std::vector<uint8_t> &data,
                               const std::vector<uint8_t> &before, uint32_t ago);
// What such a payload carries, the oldest first; the blocks point into it.
std::vector<Block> blocks(const Packet &packet);

// Extends 16-bit sequence numbers to a count that never wraps.
class SequenceUnwrapper {
public:
    int64_t unwrap(uint16_t sequence);

private:
    bool m_started = false;
    int64_t m_last = 0;
};

} // namespace rtp
