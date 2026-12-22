#include "transportfeedback.h"

#include <algorithm>
#include <cmath>

namespace {

// One feedback packet covers at most this many sequence numbers, which keeps
// it well under the MTU even when every delta needs two bytes.
constexpr int64_t kMaxStatuses = 400;

} // namespace

void TransportFeedback::received(uint16_t transportSequence, int64_t arrivalUs) {
    const int64_t sequence = m_unwrapper.unwrap(transportSequence);
    // A packet older than what was already reported is late; the host has
    // counted it lost, and reporting it again would confuse its estimate.
    if (m_nextBase >= 0 && sequence < m_nextBase)
        return;
    m_arrivals.emplace(sequence, arrivalUs);
}

std::vector<std::vector<uint8_t>> TransportFeedback::build(uint32_t sender, uint32_t media) {
    std::vector<std::vector<uint8_t>> packets;
    // After a long silence, start over at what arrived rather than report
    // thousands of packets lost one feedback at a time.
    if (!m_arrivals.empty() && m_nextBase >= 0 && m_arrivals.begin()->first - m_nextBase > kMaxStatuses)
        m_nextBase = m_arrivals.begin()->first;
    while (!m_arrivals.empty()) {
        const int64_t base = m_nextBase >= 0 ? std::min(m_nextBase, m_arrivals.begin()->first)
                                             : m_arrivals.begin()->first;
        const int64_t last = std::min(m_arrivals.rbegin()->first, base + kMaxStatuses - 1);
        const int64_t count = last - base + 1;

        // The reference time is the first arrival, in 64 ms units; every
        // delta after it is relative to the packet before, in 250 us units.
        const int64_t firstArrival = m_arrivals.lower_bound(base)->second;
        const int64_t referenceTime = firstArrival / 64000;
        int64_t previous = referenceTime * 64000;

        std::vector<uint8_t> symbols;
        std::vector<uint8_t> deltas;
        symbols.reserve(size_t(count));
        for (int64_t sequence = base; sequence <= last; ++sequence) {
            const auto found = m_arrivals.find(sequence);
            if (found == m_arrivals.end()) {
                symbols.push_back(0);
                continue;
            }
            int64_t delta = int64_t(std::llround(double(found->second - previous) / 250.0));
            previous += delta * 250;
            if (delta >= 0 && delta <= 255) {
                symbols.push_back(1);
                deltas.push_back(uint8_t(delta));
            } else {
                delta = std::clamp<int64_t>(delta, INT16_MIN, INT16_MAX);
                symbols.push_back(2);
                deltas.push_back(uint8_t(uint16_t(delta) >> 8));
                deltas.push_back(uint8_t(delta));
            }
        }

        std::vector<uint8_t> out{0x8f, 205, 0, 0};
        rtp::appendU32(out, sender);
        rtp::appendU32(out, media);
        rtp::appendU16(out, uint16_t(base));
        rtp::appendU16(out, uint16_t(count));
        rtp::appendU32(out, uint32_t(referenceTime & 0xffffff) << 8 | m_feedbackCount++);
        // Status vector chunks of seven two-bit symbols each.
        for (size_t i = 0; i < symbols.size(); i += 7) {
            uint16_t chunk = 0xc000;
            for (size_t j = 0; j < 7 && i + j < symbols.size(); ++j)
                chunk |= uint16_t(symbols[i + j] << (12 - 2 * j));
            rtp::appendU16(out, chunk);
        }
        out.insert(out.end(), deltas.begin(), deltas.end());
        const size_t padding = (4 - out.size() % 4) % 4;
        if (padding) {
            out.resize(out.size() + padding, 0);
            out.back() = uint8_t(padding);
            out[0] |= 0x20;
        }
        const uint16_t words = uint16_t(out.size() / 4 - 1);
        out[2] = uint8_t(words >> 8);
        out[3] = uint8_t(words);
        packets.push_back(std::move(out));

        m_arrivals.erase(m_arrivals.begin(), m_arrivals.upper_bound(last));
        m_nextBase = last + 1;
    }
    return packets;
}
