#pragma once

// The computer's GPUs. One with several, like a processor's own next to a
// card's, numbers them in any order, and a new card can take the first number.

#include <QStringList>

namespace gpus {

// The render node of the GPU the desktop draws on, like /dev/dri/renderD128.
// Empty when there are several and the desktop doesn't say. Asked once.
QString desktop();
// Every GPU's render node, the desktop's first: it shares pictures with the
// desktop as they are, where another GPU's may have to be copied.
QStringList all();

} // namespace gpus
