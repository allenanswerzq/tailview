#include "phoneclipboard.h"

#include <utility>

#include "log.h"

namespace {

// The device tells of what it was just given this much later at most.
constexpr int kEchoMs = 2000;

} // namespace

PhoneClipboard::PhoneClipboard(const QString &peer, Write write, QObject *parent)
    : ClipboardLink(parent), m_peer(peer), m_write(std::move(write)) {
    m_reader.onCopied = [this](const QByteArray &text) { copied(text); };
}

void PhoneClipboard::setInUse(bool inUse) {
    m_inUse = inUse;
    if (inUse && !m_waiting.isEmpty())
        emit asked(std::exchange(m_waiting, {}));
}

void PhoneClipboard::tell(const QByteArray &id, qint64) {
    m_waiting = id;
    setInUse(m_inUse);
}

void PhoneClipboard::ask(const QByteArray &id) {
    if (id == m_copied.id)
        emit given(std::exchange(m_copied, {}));
}

void PhoneClipboard::give(const Clip &clip) {
    const QByteArray text = clip.text();
    if (text.isEmpty())
        return;
    if (text.size() > scrcpy::kLongestText) {
        Log::line(QStringLiteral("Clipboard: %1 takes no text that long").arg(m_peer));
        return;
    }
    m_givenId = clip.id;
    m_givenText = text;
    m_givenAgo.start();
    m_write(scrcpy::setClipboard(text));
}

void PhoneClipboard::takeBack(const QByteArray &id) {
    if (m_waiting == id)
        m_waiting.clear();
    if (m_givenId != id)
        return;
    m_givenId.clear();
    m_givenText.clear();
    m_givenAgo.start();
    m_write(scrcpy::setClipboard({}));
}

void PhoneClipboard::copied(const QByteArray &text) {
    if (text == m_givenText && m_givenAgo.isValid() && m_givenAgo.elapsed() < kEchoMs)
        return;
    m_givenId.clear();
    m_givenText.clear();
    // Newer than what waits to go there.
    m_waiting.clear();
    m_copied = {};
    m_copied.id = Clip::newId();
    m_copied.parts.append({Clip::kText, text});
    emit told(QByteArray(m_copied.id), 0);
}

#include "moc_phoneclipboard.cpp"
