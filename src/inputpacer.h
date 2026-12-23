#pragma once

// Keys and clicks handed to the desktop as soon as they come, in the order
// they came. A connection that hiccups delivers what was typed meanwhile all
// at once, faster than a key remapper reads it (Kanata drops such keys, and
// stops) or tells one key from the next: one that opens a sequence with a
// first key takes some 10 ms to do it, and a second key sooner than that is
// lost, with those after it. So keys and buttons that come late keep the
// time between them, as the viewer says they were pressed, up to 20 ms. Any
// longer gap catches up, so a late key makes the next few late and no more.
// Without times, or pressed together, they go a millisecond apart, as a
// 1000 Hz keyboard reports them.
//
// A key goes through that remapper and the pointer doesn't, so the pointer
// gets there first: a click right behind a key would act before the key, on
// another window or without its Alt. So the pointer waits a few milliseconds
// after a key, which only a burst ever brings that close.
//
// Nothing else waits. Replaying every gap whole held every event behind the
// one before, so any push, a key moved a millisecond on or a move the viewer
// adds without a time, was carried by everything after it until the person
// stopped for over a second: about a second late in a minute of shortcuts.
//
// The pointer follows the viewer's only when the viewer's moves. A shortcut
// that gives another window the keys takes this desktop's pointer along, and
// a viewer that says again where its own rests would bring it back, and with
// it the keys, on a desktop where they follow the pointer.

#include <QObject>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>

#include "hostparts.h"

class InputPacing {
public:
    struct Limits {
        // Between two keys or buttons, at the least.
        int64_t minGapUs = 1000;
        // As much of the time between the two on the viewer as is kept.
        int64_t keptGapUs = 20000;
        // From a key to the pointer's next move, button, or wheel turn: what
        // a remapper takes to pass the key on, and some.
        int64_t keyLeadUs = 5000;
    };
    // When keys and buttons last went, which says how soon others may.
    struct Last {
        std::optional<int64_t> pressUs;
        // When the viewer says that one was pressed, on its own clock.
        protocol::Time pressTime;
        std::optional<int64_t> keyUs;
    };
    InputPacing() = default;
    explicit InputPacing(Limits limits) : m_limits(limits) {}

    // When the event goes on, on the clock arrivalUs is on: when it came, or
    // after the one scheduled before it, or as long after the last key or
    // button as it has to be.
    int64_t schedule(const protocol::InputEvent &event, int64_t arrivalUs);
    void reset();
    // The soonest the event may go after those that went last, atUs or later.
    int64_t after(const Last &last, const protocol::InputEvent &event, int64_t atUs) const;
    static void went(Last &last, const protocol::InputEvent &event, int64_t atUs);

private:
    Limits m_limits;
    std::optional<int64_t> m_lastUs;
    Last m_last;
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

    // Where the viewer has its pointer, as the last message to move it said.
    struct Pointer {
        double x = 0;
        double y = 0;
        // The viewer's last move or click, which may have said it again.
        uint32_t sequence = 0;
        int64_t atUs = 0;
    };

    explicit PacedInput(std::unique_ptr<InputSink> input, QObject *parent = nullptr);
    ~PacedInput() override;

    void handle(const protocol::InputEvent &event) override;
    // arrivalUs is when the message came in, on the steady clock.
    void handle(const protocol::InputEvent &event, int64_t arrivalUs);
    void releaseAll() override;

    // Nothing until the viewer moves the pointer, once another one did, and
    // once the desktop took it elsewhere.
    std::optional<Pointer> pointer() const;
    // Puts the desktop's pointer where the viewer's is again.
    void placePointer();
    // The desktop took its pointer off the viewer's screen: the viewer's next
    // click brings it back, even where its own pointer rested all along.
    void pointerWentAway();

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
    // When the event may go: as scheduled, and as long as it has to be after
    // the last key or button really went, should a timer fire late.
    int64_t due(const protocol::InputEvent &event, int64_t atUs) const;
    void handOn(protocol::InputEvent event, int64_t nowUs);

    std::unique_ptr<InputSink> m_input;
    InputPacing m_pacing;
    std::deque<Queued> m_queue;
    QTimer m_timer;
    Numbers m_numbers;
    InputPacing::Last m_last;
    std::optional<Pointer> m_pointer;
    // How late the viewer's messages come, against its own clock: the
    // quickest so far, which only the difference to says anything.
    bool m_haveOffset = false;
    uint32_t m_bestOffset = 0;
    bool m_haveWindow = false;
    uint32_t m_windowBest = 0;
};
