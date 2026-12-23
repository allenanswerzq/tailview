#include "inputpacer.h"

#include <algorithm>
#include <chrono>

bool InputPacing::isPress(const protocol::InputEvent &event) {
    using Type = protocol::InputEvent::Type;
    return event.type == Type::KeyDown || event.type == Type::KeyUp || event.type == Type::ButtonDown
           || event.type == Type::ButtonUp;
}

int64_t InputPacing::schedule(const protocol::InputEvent &event, int64_t arrivalUs) {
    int64_t gapUs = 0;
    if (event.time) {
        if (m_lastTime) {
            // Wrapping, and unordered moves that come after newer events.
            const int32_t ms = int32_t(*event.time - *m_lastTime);
            gapUs = std::clamp<int64_t>(int64_t(ms) * 1000, 0, m_limits.maxGapUs);
            if (ms > 0)
                m_lastTime = event.time;
        } else {
            m_lastTime = event.time;
        }
    }
    const int64_t least = isPress(event) ? m_limits.minGapUs : 0;
    gapUs = std::max(gapUs, least);
    if (!m_started) {
        m_started = true;
        m_lastUs = arrivalUs;
        return arrivalUs;
    }
    int64_t at = std::max(arrivalUs, m_lastUs + gapUs);
    at = std::min(at, arrivalUs + m_limits.maxLagUs);
    at = std::max(at, m_lastUs + least);
    m_lastUs = at;
    return at;
}

void InputPacing::reset() {
    m_started = false;
    m_lastUs = 0;
    m_lastTime.reset();
}

PacedInput::PacedInput(std::unique_ptr<InputSink> input, QObject *parent)
    : QObject(parent), m_input(std::move(input)) {
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &PacedInput::deliver);
}

PacedInput::~PacedInput() = default;

int64_t PacedInput::nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void PacedInput::handle(const protocol::InputEvent &event) {
    handle(event, nowUs());
}

void PacedInput::handle(const protocol::InputEvent &event, int64_t arrivalUs) {
    ++m_numbers.events;
    if (event.time) {
        // Against the viewer's clock, whose start says nothing: only how much
        // later than the quickest one a message took does.
        const uint32_t offset = uint32_t(arrivalUs / 1000) - *event.time;
        if (!m_haveOffset) {
            m_haveOffset = true;
            m_bestOffset = offset;
        }
        if (int32_t(offset - m_bestOffset) < 0)
            m_bestOffset = offset;
        if (!m_haveWindow || int32_t(offset - m_windowBest) < 0)
            m_windowBest = offset;
        m_haveWindow = true;
        m_numbers.worstLateMs = std::max<int64_t>(m_numbers.worstLateMs, int32_t(offset - m_bestOffset));
    }
    const int64_t at = m_pacing.schedule(event, arrivalUs);
    const int64_t now = nowUs();
    if (m_queue.empty() && due(event, at) <= now) {
        handOn(event, now);
        return;
    }
    ++m_numbers.paced;
    m_queue.push_back({event, at, arrivalUs});
    m_numbers.deepest = std::max(m_numbers.deepest, int(m_queue.size()));
    if (!m_timer.isActive())
        deliver();
}

void PacedInput::deliver() {
    while (!m_queue.empty()) {
        const int64_t now = nowUs();
        const Queued &next = m_queue.front();
        if (const int64_t at = due(next.event, next.atUs); at > now) {
            m_timer.start(int((at - now + 999) / 1000));
            return;
        }
        m_numbers.longestHoldUs = std::max(m_numbers.longestHoldUs, now - next.arrivalUs);
        const protocol::InputEvent event = next.event;
        m_queue.pop_front();
        handOn(event, now);
    }
}

int64_t PacedInput::due(const protocol::InputEvent &event, int64_t atUs) const {
    if (!InputPacing::isPress(event) || m_lastPressUs < 0)
        return atUs;
    return std::max(atUs, m_lastPressUs + m_pacing.limits().minGapUs);
}

void PacedInput::handOn(const protocol::InputEvent &event, int64_t nowUs) {
    if (InputPacing::isPress(event))
        m_lastPressUs = nowUs;
    if (m_input)
        m_input->handle(event);
}

void PacedInput::releaseAll() {
    m_timer.stop();
    m_queue.clear();
    m_pacing.reset();
    m_lastPressUs = -1;
    if (m_input)
        m_input->releaseAll();
}

PacedInput::Numbers PacedInput::takeNumbers() {
    Numbers numbers = m_numbers;
    m_numbers = {};
    if (m_input)
        numbers.writeFailures = m_input->takeFailures();
    // The clocks drift apart slowly: the best of the last stretch is the
    // next one's measure.
    if (m_haveWindow)
        m_bestOffset = m_windowBest;
    m_haveWindow = false;
    return numbers;
}
