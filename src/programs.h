#pragma once

// Tailview is four programs, so that none loads what only another needs: the
// viewer, which people start; the host, without a window or a codec; the one
// that encodes a screen for it, without a network; and one that keeps what was
// copied once the viewer is closed. tailview host starts the second, and that
// one the third.

#include <QByteArray>
#include <QString>

namespace programs {

// Becomes the host, or the one that encodes, with the same arguments. Returns
// only when it can't.
int becomeHost(char **arguments);
int becomeScreen(char **arguments);
// What a host starts to try the GPUs and to encode a screen: the one that was
// there when it was first asked for, so a host that an update passes by goes on
// with the one that speaks as it does.
QString screen();
// Starts the one for the clipboard, which goes on by itself, with this clip.
bool keepCopied(const QByteArray &clip);

} // namespace programs
