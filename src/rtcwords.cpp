#include "rtcwords.h"

#include <rtc/rtc.hpp>

namespace rtcwords {

QString state(int value) {
    using State = rtc::PeerConnection::State;
    switch (State(value)) {
    case State::New: return QStringLiteral("new");
    case State::Connecting: return QStringLiteral("connecting");
    case State::Connected: return QStringLiteral("connected");
    case State::Disconnected: return QStringLiteral("disconnected");
    case State::Failed: return QStringLiteral("failed");
    case State::Closed: return QStringLiteral("closed");
    }
    return QStringLiteral("unknown");
}

QString ice(int value) {
    using State = rtc::PeerConnection::IceState;
    switch (State(value)) {
    case State::New: return QStringLiteral("new");
    case State::Checking: return QStringLiteral("checking");
    case State::Connected: return QStringLiteral("connected");
    case State::Completed: return QStringLiteral("completed");
    case State::Failed: return QStringLiteral("failed");
    case State::Disconnected: return QStringLiteral("disconnected");
    case State::Closed: return QStringLiteral("closed");
    }
    return QStringLiteral("unknown");
}

namespace {

QString candidate(const rtc::Candidate &candidate) {
    const char *kind = "unknown";
    switch (candidate.type()) {
    case rtc::Candidate::Type::Host: kind = "host"; break;
    case rtc::Candidate::Type::ServerReflexive: kind = "server reflexive"; break;
    case rtc::Candidate::Type::PeerReflexive: kind = "peer reflexive"; break;
    case rtc::Candidate::Type::Relayed: kind = "relayed"; break;
    default: break;
    }
    return QStringLiteral("%1:%2 (%3)")
        .arg(QString::fromStdString(candidate.address().value_or("?")))
        .arg(candidate.port().value_or(0))
        .arg(QLatin1String(kind));
}

} // namespace

QString path(rtc::PeerConnection &pc) {
    try {
        rtc::Candidate local, remote;
        if (pc.getSelectedCandidatePair(&local, &remote))
            return candidate(local) + QStringLiteral(" to ") + candidate(remote);
    } catch (const std::exception &) {
    }
    return {};
}

} // namespace rtcwords
