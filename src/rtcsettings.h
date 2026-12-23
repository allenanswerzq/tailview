#pragma once

// libdatachannel's settings, the same on the viewer and the host.
//
// Its errors go in the log, and more with TAILVIEW_RTC_LOG set to warning,
// info or debug.
//
// Keys, and the host's beats, go on a reliable data channel, whose resends
// wait twice as long each time nothing answers: after a few seconds without
// a network they wait seconds more once it is back, while the picture,
// which goes another way, moves again at once. So the wait stops growing at
// a second, and the tries are as many as make about the same time before
// the channel gives up as libdatachannel's own settings.

namespace rtcsettings {

// Before the first connection; any later call does nothing.
void apply();

} // namespace rtcsettings
