#pragma once

// The sound of a watched computer: what the host makes of it (SoundEncoder),
// what the viewer makes of that again (SoundReceiver), and where both leave
// it to the desktop (SoundSink, SoundPlayer).

namespace sound {

constexpr int kRate = 48000;
constexpr int kChannels = 2;
// What one packet plays: 10 ms.
constexpr int kFrame = 480;
constexpr int kFrameUs = 10000;
// How WebRTC numbers Opus, and Opus that carries the packet before it too.
constexpr int kOpusType = 111;
constexpr int kRedundantType = 63;
// The name of the host's speaker in PipeWire.
inline constexpr char kSpeaker[] = "tailview";

} // namespace sound
