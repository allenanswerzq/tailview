#pragma once

// WebRTC's states and the path it picked, in words for the log; the
// viewer's and the host's logs name them alike.

#include <QString>

namespace rtc {
class PeerConnection;
}

namespace rtcwords {

QString state(int peerConnectionState);
QString ice(int iceState);
// "100.64.0.1:51234 (host) to 100.64.0.2:40000 (host)", or empty before there is one.
QString path(rtc::PeerConnection &pc);

} // namespace rtcwords
