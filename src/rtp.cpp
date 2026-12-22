#include "rtp.h"

#include <algorithm>

namespace rtp {

void appendU16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(uint8_t(value >> 8));
    out.push_back(uint8_t(value));
}

void appendU32(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(uint8_t(value >> 24));
    out.push_back(uint8_t(value >> 16));
    out.push_back(uint8_t(value >> 8));
    out.push_back(uint8_t(value));
}

bool isRtcp(const uint8_t *data, size_t size) {
    return size >= 8 && (data[0] >> 6) == 2 && data[1] >= 192 && data[1] <= 223;
}

std::optional<Packet> parse(const uint8_t *data, size_t size, int transportCcId) {
    if (size < 12 || (data[0] >> 6) != 2)
        return std::nullopt;
    Packet packet;
    const bool padding = data[0] & 0x20;
    const bool extension = data[0] & 0x10;
    const size_t csrcs = data[0] & 0x0f;
    packet.marker = data[1] & 0x80;
    packet.payloadType = data[1] & 0x7f;
    packet.sequence = readU16(data + 2);
    packet.timestamp = readU32(data + 4);
    packet.ssrc = readU32(data + 8);

    size_t offset = 12 + csrcs * 4;
    if (offset > size)
        return std::nullopt;
    if (extension) {
        if (offset + 4 > size)
            return std::nullopt;
        const uint16_t profile = readU16(data + offset);
        const size_t length = size_t(readU16(data + offset + 2)) * 4;
        const size_t start = offset + 4, end = start + length;
        if (end > size)
            return std::nullopt;
        // RFC 8285: one-byte elements under 0xBEDE, two-byte ones under 0x100x.
        for (size_t i = start; transportCcId > 0 && i < end;) {
            int id = 0;
            size_t elementSize = 0;
            if (data[i] == 0) {
                ++i;
                continue;
            }
            if (profile == 0xBEDE) {
                id = data[i] >> 4;
                elementSize = (data[i] & 0x0f) + 1;
                if (id == 15)
                    break;
                ++i;
            } else if ((profile & 0xfff0) == 0x1000) {
                if (i + 2 > end)
                    break;
                id = data[i];
                elementSize = data[i + 1];
                i += 2;
            } else {
                break;
            }
            if (i + elementSize > end)
                break;
            if (id == transportCcId && elementSize >= 2)
                packet.transportSequence = readU16(data + i);
            i += elementSize;
        }
        offset = end;
    }
    size_t paddingSize = 0;
    if (padding) {
        if (size == offset)
            return std::nullopt;
        paddingSize = data[size - 1];
        if (offset + paddingSize > size)
            return std::nullopt;
    }
    packet.payload = data + offset;
    packet.payloadSize = size - offset - paddingSize;
    return packet;
}

std::vector<SenderReport> senderReports(const uint8_t *data, size_t size) {
    std::vector<SenderReport> reports;
    for (size_t offset = 0; offset + 4 <= size;) {
        const size_t length = (size_t(readU16(data + offset + 2)) + 1) * 4;
        if (offset + length > size)
            break;
        if (data[offset + 1] == 200 && length >= 28) {
            const uint8_t *sr = data + offset;
            const uint32_t seconds = readU32(sr + 8), fraction = readU32(sr + 12);
            reports.push_back({readU32(sr + 4), (seconds & 0xffff) << 16 | fraction >> 16});
        }
        offset += length;
    }
    return reports;
}

std::vector<uint8_t> pictureLossIndication(uint32_t sender, uint32_t media) {
    std::vector<uint8_t> out{0x81, 206, 0, 2};
    appendU32(out, sender);
    appendU32(out, media);
    return out;
}

std::vector<uint8_t> nack(uint32_t sender, uint32_t media, const std::vector<uint16_t> &sequences) {
    // Each entry names one packet and a bitmask of the 16 after it.
    std::vector<std::pair<uint16_t, uint16_t>> entries;
    for (uint16_t sequence : sequences) {
        if (!entries.empty()) {
            const uint16_t distance = uint16_t(sequence - entries.back().first);
            if (distance >= 1 && distance <= 16) {
                entries.back().second |= uint16_t(1u << (distance - 1));
                continue;
            }
        }
        entries.push_back({sequence, 0});
    }
    std::vector<uint8_t> out{0x81, 205};
    appendU16(out, uint16_t(2 + entries.size()));
    appendU32(out, sender);
    appendU32(out, media);
    for (const auto &[first, mask] : entries) {
        appendU16(out, first);
        appendU16(out, mask);
    }
    return out;
}

std::vector<uint8_t> receiverReport(uint32_t sender, const ReportBlock &block) {
    std::vector<uint8_t> out{0x81, 201, 0, 7};
    appendU32(out, sender);
    appendU32(out, block.ssrc);
    const int32_t lost = std::clamp<int32_t>(block.cumulativeLost, -0x800000, 0x7fffff);
    appendU32(out, uint32_t(block.fractionLost) << 24 | (uint32_t(lost) & 0xffffff));
    appendU32(out, block.highestSequence);
    appendU32(out, block.jitter);
    appendU32(out, block.lastSenderReport);
    appendU32(out, block.delaySinceLastSenderReport);
    return out;
}

int64_t SequenceUnwrapper::unwrap(uint16_t sequence) {
    if (!m_started) {
        m_started = true;
        m_last = sequence;
        return m_last;
    }
    const int16_t delta = int16_t(sequence - uint16_t(m_last));
    const int64_t value = m_last + delta;
    if (value > m_last)
        m_last = value;
    return value;
}

} // namespace rtp
