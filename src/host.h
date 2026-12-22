#pragma once

#include <QStringList>

// tailview host: shares this computer's screens with tailview viewers on the
// same Tailscale account, until the desktop goes away or it is told to stop.
int runHost(const QStringList &arguments);
