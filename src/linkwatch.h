#pragma once

// How the connection to a host is doing, as the viewer can tell from what
// the host sends: a heartbeat every so often, which says how often itself
// and what the host is doing (pictures sent, its screen asleep, its session
// locked, a resize under way); the round trips of the viewer's pings; and
// the pictures that come. No beat for longer than they usually take is a
// stall; a round trip or a loss of packets well past what this connection
// usually has is slowness; pictures sent that never came are a lost picture.
// A host that sends no beat (one from before them) is never judged.

#include <QJsonObject>

#include <cstdint>
#include <deque>
#include <optional>

class LinkWatch {
public:
    // When more than one holds, the one listed first after Fine.
    enum class Status { Fine, Stalled, Resizing, PictureLost, Asleep, Slow, Locked, KeysElsewhere };

    struct Beat {
        qint64 seq = -1;
        int everyMs = 0;
        // Pictures the host has sent this session, and how long ago the last.
        qint64 frames = -1;
        qint64 sinceFrameMs = -1;
        // -1 where the host can't tell.
        int locked = -1;
        int screenOn = -1;
        int resizing = -1;
        // Whether a window on the screen watched has the desktop's keys.
        int keys = -1;
    };
    // Nothing when the message isn't a beat.
    static std::optional<Beat> readBeat(const QJsonObject &message);
    static const char *name(Status status);

    // A delay a person notices: slow is a round trip this much longer than
    // this connection's best, and longer than twice it.
    static constexpr int kNoticeMs = 100;
    // Beats missed before the viewer starts the session over.
    static constexpr int kGiveUpBeats = 12;

    void reset();
    // A beat came at nowMs, with this many pictures shown so far. The time
    // since the one before, or -1 for the first.
    qint64 beat(const Beat &beat, qint64 nowMs, quint64 pictures);
    void roundTrip(int ms, qint64 nowMs);
    // Whether the viewer's window is the one typed in. Where the host has the
    // keys matters only then, and only from then on: it moves them along.
    void setTyping(bool typing);
    // The counters as they stand: pictures shown, packets come and lost for good.
    void video(quint64 pictures, quint64 packets, quint64 lost, qint64 nowMs);

    bool active() const { return m_lastBeatMs >= 0; }
    Status status(qint64 nowMs) const;
    qint64 silenceMs(qint64 nowMs) const { return active() ? nowMs - m_lastBeatMs : 0; }
    // No beat for this long is a stall: twice the interval, and four times
    // how much the beats wander.
    int stallAfterMs() const;
    bool givesUp(qint64 nowMs) const;
    const Beat &lastBeat() const { return m_last; }
    int jitterMs() const { return int(m_jitterMs + 0.5); }
    // The latest round trips' middle one, and the best of the last minutes.
    int roundTripMs() const;
    int bestRoundTripMs() const;
    double recentLoss() const { return m_recentLoss; }
    double usualLoss() const { return m_usualLoss; }

private:
    struct Seen {
        qint64 atMs = 0;
        qint64 frames = -1;
        quint64 pictures = 0;
    };
    struct Sample {
        qint64 atMs = 0;
        int ms = 0;
    };
    struct Count {
        qint64 atMs = 0;
        quint64 packets = 0;
        quint64 lost = 0;
    };

    Beat m_last;
    qint64 m_lastBeatMs = -1;
    bool m_typing = true;
    // Beats in a row that had the keys on another screen, while typing.
    int m_keysGoneBeats = 0;
    double m_jitterMs = 0;
    std::deque<Seen> m_seen;
    bool m_pictureLost = false;
    quint64 m_pictures = 0;
    std::deque<Sample> m_roundTrips;
    std::deque<Count> m_counts;
    double m_recentLoss = 0;
    double m_usualLoss = 0;
    bool m_haveLoss = false;
    qint64 m_slowUntilMs = -1;
};
