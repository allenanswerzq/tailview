#pragma once

// How much of the computer's memory the app keeps once it has used it.

class QObject;

namespace heap {

// First thing in main(), before there are threads: those that allocate share
// two heaps. glibc would give each its own, up to eight for each of the CPU's
// threads, and every one keeps what was once needed in it.
void share();
// A session ended. Once it has let go of its memory, in a moment, what is free
// goes back to the system: glibc would keep it for the next one.
void giveBackSoon(QObject *context);

} // namespace heap

