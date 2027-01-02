#include "clipboardshare.h"

#include <QDateTime>
#include <QHashFunctions>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <utility>

#include "heap.h"
#include "log.h"

namespace {

constexpr qsizetype kKnown = 64;
// More than typesToTake() ever takes.
constexpr qsizetype kMostParts = 8;
constexpr qsizetype kLongestType = 128;
// Something this big leaves a hole in the heap when it goes.
constexpr qsizetype kBig = 1024 * 1024;

qint64 nowMs() {
    return QDateTime::currentMSecsSinceEpoch();
}

size_t hashOf(const Clip &clip) {
    size_t hash = clip.secret;
    for (const Clip::Part &part : clip.parts)
        hash = qHashMulti(hash, part.type, part.data);
    return hash;
}

// What a program could have called a type: it is offered to others as it is.
bool isType(const QByteArray &type) {
    return !type.isEmpty() && type.size() <= kLongestType
           && std::all_of(type.begin(), type.end(), [](char c) { return c > ' ' && c < 127; });
}

} // namespace

ClipboardShare::ClipboardShare(std::unique_ptr<Clipboard> clipboard, QObject *parent)
    : QObject(parent), m_clipboard(std::move(clipboard)) {
    connect(m_clipboard.get(), &Clipboard::changed, this, &ClipboardShare::changed);
    if (const QByteArray id = m_clipboard->id(); !id.isEmpty())
        know(id);
}

ClipboardShare::~ClipboardShare() = default;

std::unique_ptr<ClipboardShare> ClipboardShare::ofDesktop() {
    QString error;
    auto clipboard = Clipboard::ofDesktop(&error);
    if (!clipboard) {
        Log::line(QStringLiteral("The clipboard isn't shared: %1").arg(error));
        return nullptr;
    }
    return std::make_unique<ClipboardShare>(std::move(clipboard));
}

void ClipboardShare::know(const QByteArray &id) {
    m_known.removeOne(id);
    m_known.append(id);
    if (m_known.size() > kKnown)
        m_known.removeFirst();
}

bool ClipboardShare::isNewer(qint64 copiedAt) const {
    return m_clipboard->isEmpty() || copiedAt >= m_clipboard->copiedAt();
}

void ClipboardShare::add(ClipboardLink *link) {
    m_links.append(link);
    connect(link, &ClipboardLink::told, this, [this, link](const QByteArray &id, qint64 ageMs) { told(link, id, ageMs); });
    connect(link, &ClipboardLink::asked, this, [this, link](const QByteArray &id) { asked(link, id); });
    connect(link, &ClipboardLink::given, this, [this, link](const Clip &clip) { given(link, clip); });
    connect(link, &ClipboardLink::takenBack, this, [this, link](const QByteArray &id) { takenBack(link, id); });
    greet(link);
}

void ClipboardShare::remove(ClipboardLink *link) {
    if (!m_links.removeOne(link))
        return;
    link->disconnect(this);
    m_asked.remove(link);
    // The computer it came from can't take this password back any more.
    if (m_current.secret && m_current.from == link) {
        const QByteArray id = m_clipboard->id();
        m_known.removeOne(id);
        m_clipboard->drop(id);
    }
    // Another window of that computer may have left it to this one.
    for (ClipboardLink *other : std::as_const(m_links)) {
        if (other->peer() == link->peer()) {
            greet(other);
            break;
        }
    }
}

void ClipboardShare::setLocked(bool locked) {
    if (locked == m_locked)
        return;
    m_locked = locked;
    if (!locked)
        tellOthers(nullptr);
}

void ClipboardShare::greet(ClipboardLink *link) {
    if (const QByteArray id = m_clipboard->id(); !m_locked && !id.isEmpty())
        link->tell(id, std::max<qint64>(0, nowMs() - m_clipboard->copiedAt()));
}

void ClipboardShare::tellOthers(const ClipboardLink *from) {
    QStringList peers;
    if (from)
        peers << from->peer();
    for (ClipboardLink *link : QList<ClipboardLink *>(m_links)) {
        if (peers.contains(link->peer()))
            continue;
        peers << link->peer();
        greet(link);
    }
}

void ClipboardShare::changed() {
    const QByteArray id = m_clipboard->id();
    const QByteArray secret = std::exchange(m_secret, {});
    m_current = {};
    // Programs take their copies along as they close, and those stay where
    // they went. A password is taken off on purpose.
    if (!secret.isEmpty() && (id.isEmpty() || m_locked))
        for (ClipboardLink *link : QList<ClipboardLink *>(m_links))
            link->takeBack(secret);
    if (id.isEmpty() || m_known.contains(id))
        return;
    know(id);
    tellOthers(nullptr);
}

void ClipboardShare::told(ClipboardLink *link, const QByteArray &id, qint64 ageMs) {
    const qint64 copiedAt = nowMs() - std::max<qint64>(ageMs, 0);
    if (m_known.contains(id) || !isNewer(copiedAt))
        return;
    m_asked.insert(link, {id, copiedAt});
    link->ask(id);
}

void ClipboardShare::asked(ClipboardLink *link, const QByteArray &id) {
    if (m_locked || id != m_clipboard->id())
        return;
    // Its word of a copy takes a moment to come, and the copy looks that much
    // newer: of two made at the same time each side asks for the other's. One
    // of them has to win on both.
    if (const auto theirs = m_asked.constFind(link); theirs != m_asked.cend()) {
        if (isNewer(theirs->copiedAt) && theirs->id > id)
            return;
        m_asked.erase(theirs);
    }
    m_clipboard->read([this, guard = QPointer<ClipboardLink>(link), id](const Clip &clip) {
        if (clip.parts.isEmpty()) {
            Log::line(QStringLiteral("Clipboard: what was copied here can't be had"));
            return;
        }
        if (id == m_clipboard->id()) {
            m_current.hash = hashOf(clip);
            m_current.secret = clip.secret;
            if (clip.secret)
                m_secret = id;
        }
        if (!guard || !m_links.contains(guard))
            return;
        Log::line(QStringLiteral("Clipboard: to %1, %2").arg(guard->peer(), clip.describe()));
        guard->give(clip);
        if (clip.size() > kBig)
            heap::giveBackSoon(this);
    });
}

void ClipboardShare::given(ClipboardLink *link, const Clip &clip) {
    const Asked asked = m_asked.value(link);
    if (clip.parts.isEmpty() || asked.id != clip.id)
        return;
    m_asked.remove(link);
    if (m_known.contains(clip.id))
        return;
    know(clip.id);
    // Something was copied here while it came.
    if (!isNewer(asked.copiedAt))
        return;
    const size_t hash = hashOf(clip);
    if (!m_clipboard->isEmpty() && m_current.hash == hash)
        return;
    Log::line(QStringLiteral("Clipboard: from %1, %2").arg(link->peer(), clip.describe()));
    Clip ours = clip;
    ours.copiedAt = asked.copiedAt;
    m_clipboard->put(ours);
    m_current = {hash, clip.secret, link};
    m_secret = clip.secret ? clip.id : QByteArray();
    tellOthers(link);
    if (clip.size() > kBig)
        heap::giveBackSoon(this);
}

void ClipboardShare::takenBack(ClipboardLink *link, const QByteArray &id) {
    if (const auto asked = m_asked.constFind(link); asked != m_asked.cend() && asked->id == id)
        m_asked.erase(asked);
    if (id == m_secret)
        m_clipboard->drop(id);
}

Clip ClipboardShare::toLeaveBehind() const {
    const Clip own = m_clipboard->own();
    return own.secret ? Clip() : own;
}

ClipboardChannel::ClipboardChannel(const QString &peer, Send send, QObject *parent)
    : ClipboardLink(parent), m_peer(peer), m_send(std::move(send)) {
    m_clock.start();
}

void ClipboardChannel::say(const QJsonObject &message) {
    m_send(QJsonDocument(message).toJson(QJsonDocument::Compact), true);
}

void ClipboardChannel::tell(const QByteArray &id, qint64 ageMs) {
    say({{"type", "have"}, {"id", QString::fromLatin1(id)}, {"age", ageMs}});
}

void ClipboardChannel::ask(const QByteArray &id) {
    say({{"type", "want"}, {"id", QString::fromLatin1(id)}});
}

void ClipboardChannel::takeBack(const QByteArray &id) {
    say({{"type", "gone"}, {"id", QString::fromLatin1(id)}});
}

void ClipboardChannel::give(const Clip &clip) {
    // It takes the place of one still on its way, here as at the other end.
    QJsonArray parts;
    for (const Clip::Part &part : clip.parts)
        parts.append(QJsonObject{{"type", QString::fromLatin1(part.type)}, {"size", qint64(part.data.size())}});
    say({{"type", "clip"}, {"id", QString::fromLatin1(clip.id)}, {"secret", clip.secret}, {"parts", parts}});
    m_out = clip;
    m_outPart = 0;
    m_outAt = 0;
    // The way there may be another one by now.
    if (m_sent.isEmpty())
        m_quickestMs = -1;
    sendMore();
}

void ClipboardChannel::sendMore() {
    while (m_outPart < m_out.parts.size() && m_onTheWay < m_room) {
        const QByteArray &data = m_out.parts[m_outPart].data;
        const QByteArray piece = data.mid(m_outAt, kPiece);
        m_outAt += piece.size();
        if (m_outAt >= data.size()) {
            ++m_outPart;
            m_outAt = 0;
        }
        if (piece.isEmpty())
            continue;
        m_onTheWay += piece.size();
        m_sent.enqueue({piece.size(), m_clock.elapsed()});
        m_send(piece, false);
    }
    if (m_outPart >= m_out.parts.size())
        m_out = {};
}

void ClipboardChannel::came() {
    if (m_sent.isEmpty())
        return;
    const Sent sent = m_sent.dequeue();
    m_onTheWay -= sent.size;
    const qint64 took = m_clock.elapsed() - sent.atMs;
    m_quickestMs = m_quickestMs < 0 ? took : std::min(m_quickestMs, took);
    // Each round about a piece more, or a good part less.
    if (took > m_quickestMs + kWaitMs)
        m_room = std::max(kPiece, m_room - m_room / 8);
    else
        m_room = std::min(kAtMost, m_room + kPiece / 4);
    sendMore();
}

void ClipboardChannel::arrived(const QByteArray &data, bool text) {
    if (!text) {
        piece(data);
        return;
    }
    const QJsonObject message = QJsonDocument::fromJson(data).object();
    const QString type = message.value("type").toString();
    if (type == QLatin1String("got")) {
        came();
        return;
    }
    const QByteArray id = message.value("id").toString().toLatin1();
    if (!Clip::isId(id))
        return;
    if (type == QLatin1String("have"))
        emit told(id, message.value("age").toInteger());
    else if (type == QLatin1String("want"))
        emit asked(id);
    else if (type == QLatin1String("gone"))
        emit takenBack(id);
    else if (type == QLatin1String("clip"))
        begin(message);
}

void ClipboardChannel::begin(const QJsonObject &message) {
    m_in = {};
    m_inSizes.clear();
    m_inPart = 0;
    Clip clip;
    clip.id = message.value("id").toString().toLatin1();
    clip.secret = message.value("secret").toBool();
    QList<qsizetype> sizes;
    qsizetype left = Clip::kMaxSize;
    const QJsonArray parts = message.value("parts").toArray();
    if (parts.size() > kMostParts)
        return;
    for (const QJsonValue &part : parts) {
        const QByteArray type = part.toObject().value("type").toString().toLatin1();
        const qint64 size = part.toObject().value("size").toInteger();
        if (!isType(type) || size <= 0 || size > left)
            return;
        left -= size;
        clip.parts.append({type, {}});
        sizes.append(size);
    }
    for (qsizetype i = 0; i < sizes.size(); ++i)
        clip.parts[i].data.reserve(sizes[i]);
    m_in = clip;
    m_inSizes = sizes;
}

void ClipboardChannel::piece(const QByteArray &data) {
    say({{"type", "got"}});
    // Of one that isn't wanted any more, or made no sense.
    if (m_inPart >= m_inSizes.size())
        return;
    // A piece never goes past the end of its part.
    QByteArray &part = m_in.parts[m_inPart].data;
    if (part.size() + data.size() > m_inSizes[m_inPart]) {
        m_in = {};
        m_inSizes.clear();
        return;
    }
    part += data;
    if (part.size() < m_inSizes[m_inPart] || ++m_inPart < m_inSizes.size())
        return;
    const Clip clip = std::exchange(m_in, {});
    m_inSizes.clear();
    m_inPart = 0;
    emit given(clip);
}

#include "moc_clipboardshare.cpp"
