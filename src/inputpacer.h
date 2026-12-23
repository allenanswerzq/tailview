#pragma once

// Keys and clicks handed to the desktop no faster than a person, or a
// keyboard, makes them. A connection that stalls delivers what was typed
// meanwhile all at once; typed on in a burst, keys come too close together
// for a key remapper's timing (a tap that was a hold), or faster than it
// reads them (Kanata drops them, and stops). So each event goes on after the
// one before by as long as the viewer saw between them, and keys and buttons
// a millisecond apart at least, as a 1000 Hz keyboard reports. Nothing waits
// that came in time: an event goes on no sooner than it arrives.

#include <QObject>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <memory>

#include "hostparts.h"

class InputPacing {
public:
    struct Limits {
        // Between two keys or buttons, at the least.
        int64_t minGapUs = 1000;
        // A pause kept as it was, at the most: a held key replayed late
        // stays held, but not for seconds.
        int64_t maxGapUs = 1000000;
        // How far behind its arrival an event may go; past it, gaps shrink.
        int64_t maxLagUs = 1500000;
    };
    InputPacing() = default;
    explicit InputPacing(Limits limits) : m_limits(limits) {}

    // When the event goes on, on the clock arrivalUs is on; never before the
    // one scheduled before it.
    int64_t schedule(const protocol::InputEvent &event, int64_t arrivalUs);
    void reset();
    const Limits &limits() const { return m_limits; }
    static bool isPress(const protocol::InputEvent &event);

private:
    Limits m_limits;
    bool m_started = false;
    int64_t m_lastUs = 0;
    protocol::Time m_lastTime;
};

class PacedInput : public QObject, public InputSink {
    Q_OBJECT

public:
    struct Numbers {
        int events = 0;
        int paced = 0;
        int deepest = 0;
        int64_t longestHoldUs = 0;
        // The longest an event took to come, past the quickest one did,
        // where the viewer says when it happened.
        int64_t worstLateMs = -1;
        int writeFailures = 0;
    };

    explicit PacedInput(std::unique_ptr<InputSink> input, QObject *parent = nullptr);
    ~PacedInput() override;

    void handle(const protocol::InputEvent &event) override;
    // arrivalUs is when the message came in, on the steady clock.
    void handle(const protocol::InputEvent &event, int64_t arrivalUs);
    void releaseAll() override;

    // The numbers since the last call, which starts them over.
    Numbers takeNumbers();
    static int64_t nowUs();

private:
    struct Queued {
        protocol::InputEvent event;
        int64_t atUs = 0;
        int64_t arrivalUs = 0;
    };
    void deliver();
    // When the event may go: as scheduled, and a key or button no sooner
    // than the least gap after the last one went, should a timer fire late.
    int64_t due(const protocol::InputEvent &event, int64_t atUs) const;
    void handOn(const protocol::InputEvent &event, int64_t nowUs);

    std::unique_ptr<InputSink> m_input;
    InputPacing m_pacing;
    std::deque<Queued> m_queue;
    QTimer m_timer;
    Numbers m_numbers;
    int64_t m_lastPressUs = -1;
    // How late the viewer's messages come, against its own clock: the
    // quickest so far, which only the difference to says anything.
    bool m_haveOffset = false;
    uint32_t m_bestOffset = 0;
    bool m_haveWindow = false;
    uint32_t m_windowBest = 0;
};
