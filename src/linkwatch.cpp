#include "linkwatch.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

// The best round trip is the best of this long, so a route that changed for
// good stops counting as slow once it is all there is.
constexpr qint64 kBestOfMs = 120000;
// Slow stays up this long past its last sign, so it doesn't blink.
constexpr qint64 kSlowHoldMs = 3000;
// Pictures sent over this long that none of came are lost.
constexpr qint64 kPictureWindowMs = 1500;
constexpr qint64 kLossWindowMs = 3000;
// Loss that counts: this share of packets, and three times the usual, and
// this many at the least.
constexpr double kLossFloor = 0.03;
constexpr quint64 kLossLeast = 5;

int flag(const QJsonObject &message, const char *key) {
    const QJsonValue value = message.value(QLatin1String(key));
    return value.isBool() ? int(value.toBool()) : -1;
}

} // namespace

std::optional<LinkWatch::Beat> LinkWatch::readBeat(const QJsonObject &message) {
    if (message.value("type").toString() != QLatin1String("beat"))
        return std::nullopt;
    Beat beat;
    beat.seq = message.value("seq").toInteger(-1);
    beat.everyMs = message.value("every").toInt();
    if (beat.everyMs <= 0)
        return std::nullopt;
    beat.frames = message.value("frames").toInteger(-1);
    beat.sinceFrameMs = message.value("sinceFrameMs").toInteger(-1);
    beat.locked = flag(message, "locked");
    beat.screenOn = flag(message, "screenOn");
    beat.resizing = flag(message, "resizing");
    beat.keys = flag(message, "keys");
    return beat;
}

const char *LinkWatch::name(Status status) {
    switch (status) {
    case Status::Fine: return "fine";
    case Status::Stalled: return "stalled";
    case Status::Resizing: return "resizing";
    case Status::PictureLost: return "pictureLost";
    case Status::Locked: return "locked";
    case Status::Asleep: return "asleep";
    case Status::Slow: return "slow";
    case Status::KeysElsewhere: return "keysElsewhere";
    }
    return "fine";
}

void LinkWatch::reset() {
    const bool typing = m_typing;
    *this = LinkWatch();
    m_typing = typing;
}

void LinkWatch::setTyping(bool typing) {
    m_typing = typing;
    m_keysGoneBeats = 0;
}

qint64 LinkWatch::beat(const Beat &beat, qint64 nowMs, quint64 pictures) {
    qint64 gap = -1;
    if (m_lastBeatMs >= 0) {
        gap = nowMs - m_lastBeatMs;
        // As RTP's interarrival jitter: a running average of how far each
        // gap is from the interval.
        const double off = std::abs(double(gap - beat.everyMs));
        m_jitterMs += (off - m_jitterMs) / 16.0;
    }
    m_lastBeatMs = nowMs;
    m_last = beat;
    m_keysGoneBeats = m_typing && beat.keys == 0 ? m_keysGoneBeats + 1 : 0;
    m_pictures = std::max(m_pictures, pictures);

    // Pictures the host had sent by the beat before this one have had a beat's
    // time to come at least.
    if (beat.frames >= 0 && !m_seen.empty()) {
        const qint64 sentBefore = m_seen.back().frames;
        const Seen *from = nullptr;
        for (const Seen &seen : m_seen)
            if (seen.atMs <= nowMs - kPictureWindowMs)
                from = &seen;
        if (from && from->frames >= 0 && sentBefore - from->frames >= 3 && pictures == from->pictures)
            m_pictureLost = true;
        else if (from && pictures > from->pictures)
            m_pictureLost = false;
    }
    m_seen.push_back({nowMs, beat.frames, pictures});
    while (m_seen.size() > 2 && m_seen[1].atMs <= nowMs - 2 * kPictureWindowMs)
        m_seen.pop_front();
    return gap;
}

void LinkWatch::roundTrip(int ms, qint64 nowMs) {
    if (ms < 0)
        return;
    m_roundTrips.push_back({nowMs, ms});
    while (!m_roundTrips.empty() && m_roundTrips.front().atMs < nowMs - kBestOfMs)
        m_roundTrips.pop_front();
    const int best = bestRoundTripMs();
    const int recent = roundTripMs();
    if (recent - best > std::max(kNoticeMs, best))
        m_slowUntilMs = nowMs + kSlowHoldMs;
}

void LinkWatch::video(quint64 pictures, quint64 packets, quint64 lost, qint64 nowMs) {
    if (pictures > m_pictures) {
        m_pictures = pictures;
        m_pictureLost = false;
    }
    // A new session's counts start over.
    if (!m_counts.empty() && (packets < m_counts.back().packets || lost < m_counts.back().lost))
        m_counts.clear();
    if (!m_counts.empty()) {
        const Count &last = m_counts.back();
        const quint64 came = packets - last.packets;
        const quint64 gone = lost - last.lost;
        if (came + gone > 0) {
            const double share = double(gone) / double(came + gone);
            m_usualLoss = m_haveLoss ? m_usualLoss + (share - m_usualLoss) / 200.0 : share;
            m_haveLoss = true;
        }
    }
    m_counts.push_back({nowMs, packets, lost});
    while (m_counts.size() > 2 && m_counts[1].atMs <= nowMs - kLossWindowMs)
        m_counts.pop_front();
    const Count &first = m_counts.front();
    const quint64 came = packets - first.packets;
    const quint64 gone = lost - first.lost;
    m_recentLoss = came + gone > 0 ? double(gone) / double(came + gone) : 0;
    if (gone >= kLossLeast && m_recentLoss > std::max(kLossFloor, 3 * m_usualLoss))
        m_slowUntilMs = nowMs + kSlowHoldMs;
}

int LinkWatch::stallAfterMs() const {
    const int every = std::max(1, m_last.everyMs);
    return std::clamp(int(2 * every + 4 * m_jitterMs), every + 250, std::max(5000, 2 * every));
}

bool LinkWatch::givesUp(qint64 nowMs) const {
    if (!active())
        return false;
    const qint64 silence = silenceMs(nowMs);
    return silence >= qint64(kGiveUpBeats) * std::max(1, m_last.everyMs) && silence >= stallAfterMs() + 3000;
}

LinkWatch::Status LinkWatch::status(qint64 nowMs) const {
    if (!active())
        return Status::Fine;
    if (silenceMs(nowMs) > stallAfterMs())
        return Status::Stalled;
    if (m_last.resizing == 1)
        return Status::Resizing;
    if (m_pictureLost)
        return Status::PictureLost;
    // A screen asleep is why the picture holds still, locked or not.
    if (m_last.screenOn == 0)
        return Status::Asleep;
    // A lock screen shows in the picture; slowness doesn't.
    if (nowMs < m_slowUntilMs)
        return Status::Slow;
    if (m_last.locked == 1)
        return Status::Locked;
    // One beat may have left just before the keys came.
    if (m_keysGoneBeats >= 2)
        return Status::KeysElsewhere;
    return Status::Fine;
}

int LinkWatch::roundTripMs() const {
    if (m_roundTrips.empty())
        return -1;
    std::vector<int> recent;
    for (auto it = m_roundTrips.rbegin(); it != m_roundTrips.rend() && recent.size() < 3; ++it)
        recent.push_back(it->ms);
    std::sort(recent.begin(), recent.end());
    return recent[recent.size() / 2];
}

int LinkWatch::bestRoundTripMs() const {
    if (m_roundTrips.empty())
        return -1;
    int best = m_roundTrips.front().ms;
    for (const Sample &sample : m_roundTrips)
        best = std::min(best, sample.ms);
    return best;
}
