#include "heap.h"

#include <QTimer>

#include <malloc.h>

namespace heap {

void share() {
    mallopt(M_ARENA_MAX, 2);
}

void giveBackSoon(QObject *context) {
    QTimer::singleShot(1000, context, [] { malloc_trim(0); });
}

} // namespace heap

