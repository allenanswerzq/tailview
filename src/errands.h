#pragma once

// Things under way that belong together and may be dropped all at once: they
// are children of one object, and nothing of theirs is heard after letGo().

#include <QObject>
#include <QTimer>

#include <utility>

namespace errands {

// Ends all that hangs off this object, and forgets it. One of them may be what
// is calling, so they go once it returns.
inline void letGo(QObject *&all) {
    QObject *old = std::exchange(all, nullptr);
    if (!old)
        return;
    const QObjectList children = old->findChildren<QObject *>();
    for (QObject *child : children)
        child->disconnect();
    old->deleteLater();
}

// QTimer::singleShot, as an errand: letGo() stops it.
template<typename Then>
void later(QObject *all, int ms, Then then) {
    auto *timer = new QTimer(all);
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [timer, then = std::move(then)] {
        timer->deleteLater();
        then();
    });
    timer->start(ms);
}

} // namespace errands
