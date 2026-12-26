#include "videoreceiver.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace {

constexpr uint8_t kStartCode[4] = {0, 0, 0, 1};
// Packets this far from the last ones are a stream that started over, or came
// back after a long silence; the host keeps fewer than this to send again.
constexpr int64_t kStartedOver = 4000;
// With more than this missing in one go, a keyframe is less to send than the
// packets, and shows sooner.
constexpr int64_t kWorthAskingFor = 500;
// How long a keyframe asked for may take to start coming, and to be whole,
// before another is asked for.
constexpr int64_t kKeyframeStartsUs = 500'000;
constexpr int64_t kKeyframeWholeUs = 1'000'000;
// Times to ask whether more came after the last whole frame.
constexpr int kTailAsks = 6;
// Packets asked for past the last one: what one entry of a NACK names.
constexpr int kTailPackets = 17;

bool h264Key(int type) { return type == 5; }
bool h265Key(int type) { return type >= 16 && type <= 21; }

// Whether a keyframe starts with this NAL unit: its parameter sets, or, when
// those were lost, its first slice, which says so in the bit after the header.
bool h264StartsKey(int type, uint8_t next) { return type == 7 || (h264Key(type) && (next & 0x80)); }
bool h265StartsKey(int type, uint8_t next) {
    return type == 32 || type == 33 || (h265Key(type) && (next & 0x80));
}

void appendNal(std::vector<uint8_t> &out, const uint8_t *nal, size_t size) {
    out.insert(out.end(), kStartCode, kStartCode + 4);
    out.insert(out.end(), nal, nal + size);
}

} // namespace

VideoReceiver::VideoReceiver(Config config) : m_config(config) {}

void VideoReceiver::reset() {
    m_unwrapper = {};
    m_packets.clear();
    m_missing.clear();
    m_next = m_highest = m_first = -1;
    m_waitForKeyframe = true;
    m_keyframeDue = true;
    m_received = 0;
    m_expectedPrior = 0;
    m_receivedPrior = 0;
    m_haveTransit = false;
}

void VideoReceiver::receive(const rtp::Packet &packet, int64_t nowUs) {
    const uint8_t *payload = packet.payload;
    size_t size = packet.payloadSize;
    uint16_t sequence = packet.sequence;
    const bool retransmission = m_config.rtxPayloadType >= 0 && packet.payloadType == m_config.rtxPayloadType;
    if (retransmission) {
        // RFC 4588: the original sequence number, then the original payload.
        // Shorter ones are padding the host sends to probe the link.
        // One from before the stream's first packet is of the stream before.
        if (size < 2 || m_next < 0)
            return;
        sequence = rtp::readU16(payload);
        payload += 2;
        size -= 2;
    } else if (packet.ssrc != m_ssrc) {
        if (m_ssrc != 0)
            reset();
        m_ssrc = packet.ssrc;
    }
    if (size == 0)
        return;
    m_stats.packets++;
    m_stats.bytes += size;
    m_lastArrivalUs = nowUs;
    m_tailNacks = 0;

    int64_t extended = m_unwrapper.unwrap(sequence);
    if (m_next >= 0 && std::abs(extended - m_highest) > kStartedOver) {
        if (retransmission)
            return;
        reset();
        extended = m_unwrapper.unwrap(sequence);
    }
    if (m_next < 0) {
        m_next = m_first = extended;
        m_highest = extended - 1;
    }
    if (extended < m_next || m_packets.count(extended))
        return;

    if (!retransmission) {
        // Interarrival jitter in 90 kHz units.
        const int64_t transit = nowUs * 90 / 1000 - int64_t(packet.timestamp);
        if (m_haveTransit)
            m_jitter += (std::abs(double(transit - m_lastTransit)) - m_jitter) / 16.0;
        m_lastTransit = transit;
        m_haveTransit = true;
    }
    if (auto missing = m_missing.find(extended); missing != m_missing.end()) {
        // Asked for again and here, on the packet's own stream or the
        // retransmissions'.
        if (retransmission || missing->second.nacks > 0)
            m_stats.recovered++;
        m_missing.erase(missing);
    }
    if (extended > m_highest) {
        const int64_t gone = extended - m_highest - 1;
        if (gone > kWorthAskingFor)
            m_stats.lost += uint64_t(gone);
        else
            for (int64_t s = m_highest + 1; s < extended; ++s)
                m_missing.emplace(s, Missing{nowUs, 0, 0});
        m_highest = extended;
    }
    m_received++;
    m_packets.emplace(extended, Stored{packet.timestamp, packet.marker, std::vector<uint8_t>(payload, payload + size)});
    assemble(nowUs);
}

void VideoReceiver::assemble(int64_t nowUs) {
    for (;;) {
        if (m_waitForKeyframe && !findKeyframe())
            return;

        // m_next sits where a frame starts: walk its packets to the marker.
        const auto first = m_packets.lower_bound(m_next);
        int64_t end = -1, gone = -1;
        auto it = first;
        for (int64_t s = m_next;; ++s, ++it) {
            if (it == m_packets.end() || it->first != s) {
                if (s > m_highest || m_missing.count(s))
                    return;
                gone = s;
                break;
            }
            if (it->second.timestamp != first->second.timestamp) {
                // The host never marked the end; the new timestamp does.
                end = s - 1;
                break;
            }
            if (it->second.marker) {
                end = s;
                break;
            }
        }
        if (gone >= 0) {
            // This frame can't be decoded, and the frames after it refer
            // back to it.
            skipBrokenFrame(gone);
            m_waitForKeyframe = true;
            m_keyframeDue = true;
            continue;
        }

        EncodedFrame frame;
        frame.timestamp = first->second.timestamp;
        frame.codec = m_config.codec;
        frame.receivedUs = nowUs;
        const auto last = m_packets.upper_bound(end);
        for (auto p = first; p != last; ++p)
            frame.keyframe |= depacketize(p->second.payload, frame.data);
        m_packets.erase(first, last);
        m_next = end + 1;
        if (frame.data.empty() || (m_waitForKeyframe && !frame.keyframe))
            continue;
        m_waitForKeyframe = false;
        m_keyframeDue = false;
        m_stats.frames++;
        if (frame.keyframe)
            m_stats.keyframes++;
        if (onFrame)
            onFrame(std::move(frame));
    }
}

// Moves on to where a keyframe starts, if one does.
bool VideoReceiver::findKeyframe() {
    const auto key = std::find_if(m_packets.begin(), m_packets.end(),
                                  [&](const auto &entry) { return startsKeyframe(entry.second.payload); });
    if (key == m_packets.end()) {
        // The first missing packet still might, so hold there; drop what
        // comes before it.
        const auto missing = m_missing.lower_bound(m_next);
        m_next = missing != m_missing.end() ? missing->first : m_highest + 1;
    } else {
        m_next = key->first;
    }
    m_packets.erase(m_packets.begin(), m_packets.lower_bound(m_next));
    m_missing.erase(m_missing.begin(), m_missing.lower_bound(m_next));
    return key != m_packets.end();
}

// Drops the frame at m_next, which this packet is gone from: what came of it
// before the packet and after.
void VideoReceiver::skipBrokenFrame(int64_t gone) {
    const auto first = m_packets.lower_bound(m_next);
    auto rest = m_packets.lower_bound(gone);
    m_next = gone + 1;
    if (first != rest) {
        for (const uint32_t timestamp = first->second.timestamp;
             rest != m_packets.end() && rest->second.timestamp == timestamp; ++rest)
            m_next = rest->first + 1;
    }
    m_packets.erase(first, rest);
    m_missing.erase(m_missing.begin(), m_missing.lower_bound(m_next));
}

bool VideoReceiver::startsKeyframe(const std::vector<uint8_t> &p) const {
    if (m_config.codec == VideoCodec::H264) {
        if (p.size() < 2)
            return false;
        const int type = p[0] & 0x1f;
        if (type == 28)
            return p.size() > 2 && (p[1] & 0x80) && h264StartsKey(p[1] & 0x1f, p[2]);
        if (type == 24) {
            for (size_t off = 1; off + 3 <= p.size();) {
                const size_t n = rtp::readU16(p.data() + off);
                if (n > 1 && off + 2 + n <= p.size() && h264StartsKey(p[off + 2] & 0x1f, p[off + 3]))
                    return true;
                off += 2 + n;
            }
            return false;
        }
        return h264StartsKey(type, p[1]);
    }
    if (p.size() < 3)
        return false;
    const int type = (p[0] >> 1) & 0x3f;
    if (type == 49)
        return p.size() > 3 && (p[2] & 0x80) && h265StartsKey(p[2] & 0x3f, p[3]);
    if (type == 48) {
        for (size_t off = 2; off + 3 <= p.size();) {
            const size_t n = rtp::readU16(p.data() + off);
            if (n > 2 && off + 2 + n <= p.size() && h265StartsKey((p[off + 2] >> 1) & 0x3f, p[off + 4]))
                return true;
            off += 2 + n;
        }
        return false;
    }
    return h265StartsKey(type, p[2]);
}

bool VideoReceiver::depacketize(const std::vector<uint8_t> &payload, std::vector<uint8_t> &out) const {
    const uint8_t *p = payload.data();
    const size_t size = payload.size();
    bool key = false;
    if (m_config.codec == VideoCodec::H264) {
        if (size < 1)
            return false;
        const int type = p[0] & 0x1f;
        if (type >= 1 && type <= 23) {
            appendNal(out, p, size);
            key = h264Key(type);
        } else if (type == 24) {
            for (size_t off = 1; off + 2 <= size;) {
                const size_t n = rtp::readU16(p + off);
                off += 2;
                if (n == 0 || off + n > size)
                    break;
                appendNal(out, p + off, n);
                key |= h264Key(p[off] & 0x1f);
                off += n;
            }
        } else if (type == 28 && size > 2) {
            const uint8_t header = p[1];
            if (header & 0x80) {
                out.insert(out.end(), kStartCode, kStartCode + 4);
                out.push_back(uint8_t((p[0] & 0xe0) | (header & 0x1f)));
                key = h264Key(header & 0x1f);
            }
            out.insert(out.end(), p + 2, p + size);
        }
        return key;
    }

    if (size < 2)
        return false;
    const int type = (p[0] >> 1) & 0x3f;
    if (type < 48) {
        appendNal(out, p, size);
        key = h265Key(type);
    } else if (type == 48) {
        for (size_t off = 2; off + 2 <= size;) {
            const size_t n = rtp::readU16(p + off);
            off += 2;
            if (n == 0 || off + n > size)
                break;
            appendNal(out, p + off, n);
            key |= h265Key((p[off] >> 1) & 0x3f);
            off += n;
        }
    } else if (type == 49 && size > 3) {
        const uint8_t header = p[2];
        const int fragmentType = header & 0x3f;
        if (header & 0x80) {
            out.insert(out.end(), kStartCode, kStartCode + 4);
            out.push_back(uint8_t((p[0] & 0x81) | (fragmentType << 1)));
            out.push_back(p[1]);
            key = h265Key(fragmentType);
        }
        out.insert(out.end(), p + 3, p + size);
    }
    return key;
}

void VideoReceiver::senderReport(const rtp::SenderReport &report, int64_t nowUs) {
    if (report.ssrc != m_ssrc)
        return;
    m_lastSenderReport = report.ntpMiddle;
    m_lastSenderReportUs = nowUs;
}

void VideoReceiver::poll(int64_t nowUs) {
    // Packets the assembler has moved past are no longer worth asking for.
    m_missing.erase(m_missing.begin(), m_missing.lower_bound(m_next));

    const int64_t giveUpUs = std::clamp<int64_t>(m_rttUs * 3 + 50000, 80000, 400000);
    const int64_t retryUs = std::max<int64_t>(m_rttUs * 3 / 2, 10000);
    std::vector<uint16_t> nacks;
    bool gaveUp = false;
    for (auto it = m_missing.begin(); it != m_missing.end();) {
        Missing &missing = it->second;
        if (nowUs - missing.sinceUs > giveUpUs) {
            it = m_missing.erase(it);
            m_stats.lost++;
            gaveUp = true;
            continue;
        }
        if (missing.nacks == 0 || (missing.nacks < 8 && nowUs - missing.lastNackUs >= retryUs)) {
            if (missing.nacks == 0)
                m_stats.nacked++;
            missing.nacks++;
            missing.lastNackUs = nowUs;
            nacks.push_back(uint16_t(it->first));
        }
        ++it;
    }
    // The last packets before the screen holds still show no gap when they go
    // missing, and without them what shows is out of date until the screen
    // changes again. Ask for the packets after the last one, which the host
    // sends again if there were any: until the frame is whole, or, when it is,
    // a few times, further and further apart.
    const bool whole = m_next > m_highest;
    const int64_t tailWaitUs = std::max<int64_t>(m_rttUs * 2, 20000) << (whole ? m_tailNacks : 0);
    if (m_highest >= 0 && (!whole || m_tailNacks < kTailAsks) && nowUs - m_lastArrivalUs > tailWaitUs
        && nowUs - m_lastTailNackUs > tailWaitUs) {
        m_lastTailNackUs = nowUs;
        m_tailNacks = std::min(m_tailNacks + 1, kTailAsks);
        for (int i = 1; i <= kTailPackets; ++i)
            nacks.push_back(uint16_t(m_highest + i));
    }
    if (!nacks.empty() && sendRtcp && m_ssrc) {
        for (size_t i = 0; i < nacks.size(); i += 64) {
            std::vector<uint16_t> part(nacks.begin() + long(i), nacks.begin() + long(std::min(nacks.size(), i + 64)));
            sendRtcp(rtp::nack(m_config.localSsrc, m_ssrc, part));
        }
    }

    if (gaveUp)
        assemble(nowUs);
    if (m_waitForKeyframe && m_ssrc) {
        const auto next = m_packets.find(m_next);
        const bool coming = next != m_packets.end() && startsKeyframe(next->second.payload);
        const int64_t patience = std::max(coming ? kKeyframeWholeUs : kKeyframeStartsUs, m_rttUs * 4);
        if (nowUs - m_lastKeyframeRequestUs > patience)
            m_keyframeDue = true;
    }
    if (m_keyframeDue)
        requestKeyframe(nowUs);

    if (m_ssrc && nowUs - m_lastReportUs >= 1000000)
        sendReport(nowUs);
}

void VideoReceiver::requestKeyframe(int64_t nowUs) {
    m_keyframeDue = nowUs - m_lastKeyframeRequestUs < std::max<int64_t>(m_rttUs * 2, 200000);
    if (m_keyframeDue)
        return;
    m_lastKeyframeRequestUs = nowUs;
    m_stats.keyframeRequests++;
    if (sendRtcp && m_ssrc)
        sendRtcp(rtp::pictureLossIndication(m_config.localSsrc, m_ssrc));
}

void VideoReceiver::sendReport(int64_t nowUs) {
    m_lastReportUs = nowUs;
    if (m_highest < m_first || !sendRtcp)
        return;
    const int64_t expected = m_highest - m_first + 1;
    const int64_t expectedInterval = expected - m_expectedPrior;
    const int64_t receivedInterval = int64_t(m_received - m_receivedPrior);
    m_expectedPrior = expected;
    m_receivedPrior = m_received;
    const int64_t lostInterval = expectedInterval - receivedInterval;

    rtp::ReportBlock block;
    block.ssrc = m_ssrc;
    block.fractionLost = expectedInterval > 0 && lostInterval > 0 ? uint8_t((lostInterval << 8) / expectedInterval) : 0;
    block.cumulativeLost = int32_t(expected - int64_t(m_received));
    block.highestSequence = uint32_t(m_highest);
    block.jitter = uint32_t(m_jitter);
    if (m_lastSenderReportUs) {
        block.lastSenderReport = m_lastSenderReport;
        block.delaySinceLastSenderReport = uint32_t((nowUs - m_lastSenderReportUs) * 65536 / 1000000);
    }
    sendRtcp(rtp::receiverReport(m_config.localSsrc, block));
}
