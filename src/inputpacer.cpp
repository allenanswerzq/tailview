#include "inputpacer.h"

#include <algorithm>
#include <chrono>

namespace {

// The desktop has one pointer for every viewer: whose messages moved it last.
const PacedInput *lastToPoint = nullptr;

bool isKey(const protocol::InputEvent &event) {
    using Type = protocol::InputEvent::Type;
    return event.type == Type::KeyDown || event.type == Type::KeyUp;
}

bool isPress(const protocol::InputEvent &event) {
    using Type = protocol::InputEvent::Type;
    return isKey(event) || event.type == Type::ButtonDown || event.type == Type::ButtonUp;
}

} // namespace

int64_t InputPacing::after(const Last &last, const protocol::InputEvent &event, int64_t atUs) const {
    if (isPress(event) && last.pressUs) {
        int64_t gapUs = m_limits.minGapUs;
        if (event.time && last.pressTime) {
            const int32_t apartMs = int32_t(*event.time - *last.pressTime);
            gapUs = std::max(gapUs, std::min(int64_t(apartMs) * 1000, m_limits.keptGapUs));
        }
        atUs = std::max(atUs, *last.pressUs + gapUs);
    }
    if (!isKey(event) && last.keyUs)
        atUs = std::max(atUs, *last.keyUs + m_limits.keyLeadUs);
    return atUs;
}

void InputPacing::went(Last &last, const protocol::InputEvent &event, int64_t atUs) {
    if (isPress(event)) {
        last.pressUs = atUs;
        last.pressTime = event.time;
    }
    if (isKey(event))
        last.keyUs = atUs;
}

int64_t InputPacing::schedule(const protocol::InputEvent &event, int64_t arrivalUs) {
    const int64_t at = after(m_last, event, m_lastUs ? std::max(arrivalUs, *m_lastUs) : arrivalUs);
    went(m_last, event, at);
    m_lastUs = at;
    return at;
}

void InputPacing::reset() {
    m_lastUs.reset();
    m_last = {};
}

PacedInput::PacedInput(std::unique_ptr<InputSink> input, QObject *parent)
    : QObject(parent), m_input(std::move(input)) {
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &PacedInput::deliver);
}

PacedInput::~PacedInput() {
    if (lastToPoint == this)
        lastToPoint = nullptr;
}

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
    return m_pacing.after(m_last, event, atUs);
}

void PacedInput::handOn(protocol::InputEvent event, int64_t nowUs) {
    using Type = protocol::InputEvent::Type;
    InputPacing::went(m_last, event, nowUs);
    if (!isKey(event) && event.hasPosition) {
        const uint32_t sequence = event.type == Type::Wheel ? (m_pointer ? m_pointer->sequence : 0) : event.sequence;
        if (m_pointer && event.x == m_pointer->x && event.y == m_pointer->y) {
            // It rests there, whoever moved the desktop's since.
            m_pointer->sequence = sequence;
            if (event.type == Type::Move)
                return;
            // A click goes where the desktop has its pointer now, which is
            // where the viewer sees it, unless that is off the viewer's
            // screen or where another viewer put it.
            event.hasPosition = lastToPoint != this;
            if (event.hasPosition)
                m_pointer->atUs = nowUs;
            lastToPoint = this;
        } else {
            m_pointer = Pointer{event.x, event.y, sequence, nowUs};
            lastToPoint = this;
        }
    }
    if (m_input)
        m_input->handle(event);
}

std::optional<PacedInput::Pointer> PacedInput::pointer() const {
    return lastToPoint == this ? m_pointer : std::nullopt;
}

void PacedInput::placePointer() {
    if (!pointer() || !m_input)
        return;
    protocol::InputEvent move;
    move.x = m_pointer->x;
    move.y = m_pointer->y;
    m_input->handle(move);
}

void PacedInput::pointerWentAway() {
    if (lastToPoint == this)
        lastToPoint = nullptr;
}

void PacedInput::releaseAll() {
    m_timer.stop();
    m_queue.clear();
    m_pacing.reset();
    m_last = {};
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

#include "moc_inputpacer.cpp"
