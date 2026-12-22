#pragma once

// Transport-wide congestion control feedback: when each packet arrived, sent
// back to the host so its bandwidth estimator can follow the link. Without it
// the host holds the bitrate it started at.

#include <cstdint>
#include <map>
#include <vector>

#include "rtp.h"

class TransportFeedback {
public:
    void received(uint16_t transportSequence, int64_t arrivalUs);
    // The feedback packets for everything received since the last call, or
    // none when nothing new arrived.
    std::vector<std::vector<uint8_t>> build(uint32_t sender, uint32_t media);

private:
    rtp::SequenceUnwrapper m_unwrapper;
    std::map<int64_t, int64_t> m_arrivals;
    int64_t m_nextBase = -1;
    uint8_t m_feedbackCount = 0;
};
