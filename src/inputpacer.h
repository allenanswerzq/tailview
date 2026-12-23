#pragma once

// Keys and clicks handed to the desktop as soon as they come, in the order
// they came, and keys and buttons a millisecond apart at least, as a 1000 Hz
// keyboard reports them. A connection that stalls delivers what was typed
// meanwhile all at once, faster than a key remapper reads it (Kanata drops
// such keys, and stops); a millisecond apart, it keeps up.
//
// Nothing else waits. Replaying the gaps the viewer saw between events held
// every event behind the one before, so any push, a key moved a millisecond
// on or a move the viewer adds without a time, was carried by everything
// after it until the person stopped for over a second: about a second late
// in a minute of shortcuts. When the viewer says an event happened only
// measures how late messages come, for the log.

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
    };
    InputPacing() = default;
    explicit InputPacing(Limits limits) : m_limits(limits) {}

    // When the event goes on, on the clock arrivalUs is on: when it came, or
    // after the one scheduled before it, or a millisecond after the last key
    // or button if it is one.
    int64_t schedule(const protocol::InputEvent &event, int64_t arrivalUs);
    void reset();
    const Limits &limits() const { return m_limits; }
    static bool isPress(const protocol::InputEvent &event);

private:
    Limits m_limits;
    bool m_started = false;
    int64_t m_lastUs = 0;
    bool m_pressed = false;
    int64_t m_lastPressUs = 0;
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
