#pragma once

// A record of what happened, for finding out later why something went wrong:
// timestamped lines in $XDG_STATE_HOME/tailview/<name>.log (the viewer's and
// the host's), kept to a few megabytes, and on stderr, which a host running as
// a service has in its journal. Qt's own warnings, and libdatachannel's, go in
// too. Until open() lines go nowhere, so the tests write no file.

#include <QString>

#include <functional>

namespace Log {

// Starts the record; name is "viewer" or "host".
void open(const QString &name);
// Hands every line to someone else instead, for a process of the host's.
void pass(std::function<void(const QString &text)> to);
// One line. From any thread.
void line(const QString &text);
// Where the record is, or empty before open().
QString path();

} // namespace Log
