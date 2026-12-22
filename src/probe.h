#pragma once

// tailview probe: watches a host's display without a window for a few
// seconds and prints what came through as JSON, to check a host, the
// network and the decoder from a terminal.

#include <QStringList>

int runProbe(const QStringList &arguments);
