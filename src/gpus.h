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
// The same, those on a card of their own before the ones built into a
// processor: a card has work to spare where a processor's GPU, which draws the
// desktop too, soon hasn't.
QStringList cardsFirst();
// What the GPU at this render node calls itself, where there are several.
QString name(const QString &node);

} // namespace gpus
