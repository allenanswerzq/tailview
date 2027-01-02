#pragma once

// How much of the computer's memory the app keeps once it has used it.

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

class QObject;

namespace heap {

// First thing in main(), before there are threads: those that allocate share
// two heaps. glibc would give each its own, up to eight for each of the CPU's
// threads, and every one keeps what was once needed in it. Large blocks stay
// off them.
void share();
// Something big is done: the program or a session started, or one ended. Once
// that has settled, what is free goes back to the system, where glibc would
// keep it for the next time, and so does the program's and its libraries' code.
// Most of that ran once, a shader compiler's say, and what runs again the
// system has at hand.
void giveBackSoon(QObject *context);
// The same, at once. Only while nothing loads a library.
void giveBack();
// How much memory of its own the process has in use, in bytes, its libraries'
// included; 0 when the system doesn't say.
size_t used();

// Where the process has blocks of several megabytes, each from and to.
using Blocks = std::vector<std::pair<uintptr_t, uintptr_t>>;
Blocks blocks();
// A driver may clear tables for every slice a picture could have, and then use
// one: Intel's takes 75 MB that way for an encoder. In the blocks that came
// since these were listed, gives back what holds nothing but zeros. It still
// reads as zeros, and takes memory once something is written to it. Only for
// blocks that nothing writes to just now.
void giveBackZeros(const Blocks &before);

} // namespace heap

