#include "clipboard.h"

#include <QAbstractEventDispatcher>
#include <QDataStream>
#include <QDateTime>
#include <QIODevice>
#include <QPointer>
#include <QRandomGenerator>
#include <QSocketNotifier>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-data-control-v1-client-protocol.h"

namespace {

// Beside what it holds, each clip put on a clipboard says which one it is, so
// it isn't sent back, and when it was copied, for the Tailview that finds it.
constexpr char kMark[] = "application/x-tailview-clip";
// How desktops say that a password was copied, and what it says then.
constexpr char kSecretHint[] = "x-kde-passwordManagerHint";
constexpr char kSecret[] = "secret";
// A program that gives, or takes, nothing for this long won't any more.
constexpr int kStuckMs = 5000;
constexpr qsizetype kPipeStep = 64 * 1024;

const QList<QByteArray> &textTypes() {
    static const QList<QByteArray> types{Clip::kText, "text/plain", "UTF8_STRING", "STRING", "TEXT"};
    return types;
}

bool isText(const QByteArray &type) {
    return std::any_of(textTypes().begin(), textTypes().end(),
                       [&type](const QByteArray &text) { return text.compare(type, Qt::CaseInsensitive) == 0; });
}

} // namespace

QByteArray Clip::newId() {
    quint32 words[4];
    QRandomGenerator::global()->fillRange(words);
    return QByteArray(reinterpret_cast<const char *>(words), sizeof words).toHex();
}

bool Clip::isId(const QByteArray &id) {
    return id.size() == 32
           && std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

qsizetype Clip::size() const {
    qsizetype size = 0;
    for (const Part &part : parts)
        size += part.data.size();
    return size;
}

QByteArray Clip::text() const {
    for (const Part &part : parts)
        if (part.type == kText)
            return part.data;
    return {};
}

QString Clip::describe() const {
    if (secret)
        return QStringLiteral("a password");
    QStringList kinds;
    for (const Part &part : parts)
        kinds << QStringLiteral("%1 (%2 bytes)").arg(QString::fromLatin1(part.type.split(';').first())).arg(part.data.size());
    return kinds.join(QStringLiteral(", "));
}

QByteArray Clip::packed() const {
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out << id << secret << copiedAt << qint32(parts.size());
    for (const Part &part : parts)
        out << part.type << part.data;
    return data;
}

Clip Clip::unpacked(const QByteArray &data) {
    QDataStream in(data);
    Clip clip;
    qint32 count = 0;
    in >> clip.id >> clip.secret >> clip.copiedAt >> count;
    for (; count > 0 && in.status() == QDataStream::Ok; --count) {
        Part part;
        in >> part.type >> part.data;
        clip.parts.append(part);
    }
    return in.status() == QDataStream::Ok ? clip : Clip();
}

QList<QByteArray> typesToTake(const QList<QByteArray> &offered) {
    QList<QByteArray> take;
    for (const QByteArray &type : textTypes()) {
        const auto same = [&type](const QByteArray &other) { return other.compare(type, Qt::CaseInsensitive) == 0; };
        if (const auto found = std::find_if(offered.begin(), offered.end(), same); found != offered.end()) {
            take << *found;
            break;
        }
    }
    if (offered.contains("text/html"))
        take << "text/html";
    if (offered.contains("image/png")) {
        take << "image/png";
    } else {
        const auto picture = [](const QByteArray &type) { return type.startsWith("image/"); };
        if (const auto found = std::find_if(offered.begin(), offered.end(), picture); found != offered.end())
            take << *found;
    }
    return take;
}

namespace {

class DesktopClipboard : public Clipboard {
public:
    ~DesktopClipboard() override { release(); }

    bool open(QString *error);

    bool isEmpty() const override { return !m_offer; }
    QByteArray id() const override { return m_id; }
    qint64 copiedAt() const override { return m_copiedAt; }
    void read(std::function<void(const Clip &clip)> done) override;
    void put(const Clip &clip) override;
    void drop(const QByteArray &id) override;
    Clip own() const override { return m_own ? m_own->clip : Clip(); }

private:
    // What another program has to give, or this one, as every program sees it.
    struct Offer {
        ext_data_control_offer_v1 *offer = nullptr;
        QList<QByteArray> types;
    };
    // What this one gave the desktop, until the desktop is done with it.
    struct Source {
        DesktopClipboard *owner = nullptr;
        ext_data_control_source_v1 *source = nullptr;
        Clip clip;
    };

    // A pipe with a program at its other end, until it is through or stuck.
    class Pipe : public QObject {
    public:
        Pipe(int fd, QSocketNotifier::Type way, QObject *parent)
            : QObject(parent), m_fd(fd), m_notifier(fd, way) {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            m_stuck.setSingleShot(true);
            m_stuck.start(kStuckMs);
        }
        ~Pipe() override {
            m_notifier.setEnabled(false);
            ::close(m_fd);
        }

    protected:
        int m_fd;
        QSocketNotifier m_notifier;
        QTimer m_stuck;
    };
    class Taking;
    class Giving;

    static void global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
        auto *self = static_cast<DesktopClipboard *>(data);
        if (!std::strcmp(interface, ext_data_control_manager_v1_interface.name))
            self->m_manager = static_cast<ext_data_control_manager_v1 *>(
                wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1));
        else if (!std::strcmp(interface, wl_seat_interface.name) && !self->m_seat)
            self->m_seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
    }
    static void globalRemove(void *, wl_registry *, uint32_t) {}
    static constexpr wl_registry_listener kRegistry = {global, globalRemove};

    static void dataOffer(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer) {
        auto *self = static_cast<DesktopClipboard *>(data);
        self->m_offers.push_back(std::make_unique<Offer>(Offer{offer, {}}));
        ext_data_control_offer_v1_add_listener(offer, &kOffer, self->m_offers.back().get());
    }
    static void selection(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer) {
        static_cast<DesktopClipboard *>(data)->selected(offer);
    }
    static void finished(void *data, ext_data_control_device_v1 *) {
        // The seat went away, and the clipboard with it.
        auto *self = static_cast<DesktopClipboard *>(data);
        self->selected(nullptr);
        ext_data_control_device_v1_destroy(std::exchange(self->m_device, nullptr));
    }
    static void primarySelection(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer) {
        // What is merely selected changes with every drag, and stays here.
        static_cast<DesktopClipboard *>(data)->forget(offer);
    }
    static constexpr ext_data_control_device_v1_listener kDevice = {dataOffer, selection, finished, primarySelection};

    static void offered(void *data, ext_data_control_offer_v1 *, const char *type) {
        static_cast<Offer *>(data)->types << type;
    }
    static constexpr ext_data_control_offer_v1_listener kOffer = {offered};

    static void wanted(void *data, ext_data_control_source_v1 *, const char *type, int32_t fd) {
        auto *source = static_cast<Source *>(data);
        source->owner->give(source->clip, type, fd);
    }
    static void cancelled(void *data, ext_data_control_source_v1 *) {
        auto *source = static_cast<Source *>(data);
        source->owner->letGo(source);
    }
    static constexpr ext_data_control_source_v1_listener kSource = {wanted, cancelled};

    void selected(ext_data_control_offer_v1 *offer);
    // Settles which one is on the clipboard now.
    void settle(const QByteArray &id, qint64 copiedAt);
    void forget(ext_data_control_offer_v1 *offer);
    // Reads what this offer has of a type, no more than limit; done runs
    // later, with nothing if there was more or the program got stuck. It hangs
    // off all.
    void take(const Offer &offer, const QByteArray &type, qsizetype limit, QObject *all,
              std::function<void(const QByteArray &data)> done);
    void give(const Clip &clip, const QByteArray &type, int fd);
    void letGo(Source *source);
    void release();

    wl_display *m_display = nullptr;
    wl_registry *m_registry = nullptr;
    wl_seat *m_seat = nullptr;
    ext_data_control_manager_v1 *m_manager = nullptr;
    ext_data_control_device_v1 *m_device = nullptr;
    QSocketNotifier *m_notifier = nullptr;
    QMetaObject::Connection m_beforeSleep;
    std::vector<std::unique_ptr<Offer>> m_offers;
    Offer *m_offer = nullptr;
    std::vector<std::unique_ptr<Source>> m_sources;
    // The one of those that is on the clipboard.
    Source *m_own = nullptr;
    QByteArray m_id;
    qint64 m_copiedAt = 0;
    // It may be another one, and is yet to say which.
    bool m_unsettled = false;
    // Everything being read hangs off this, and goes when something else is
    // copied.
    QPointer<QObject> m_reads;
};

class DesktopClipboard::Taking : public Pipe {
public:
    Taking(int fd, qsizetype limit, QObject *parent, std::function<void(const QByteArray &data)> done)
        : Pipe(fd, QSocketNotifier::Read, parent), m_limit(limit), m_done(std::move(done)) {
        connect(&m_notifier, &QSocketNotifier::activated, this, &Taking::step);
        connect(&m_stuck, &QTimer::timeout, this, [this] { finish({}); });
    }

private:
    void step() {
        const qsizetype had = m_data.size();
        m_data.resize(had + kPipeStep);
        const ssize_t got = ::read(m_fd, m_data.data() + had, size_t(kPipeStep));
        m_data.resize(had + std::max<ssize_t>(got, 0));
        if (got < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (got < 0 || m_data.size() > m_limit)
            finish({});
        else if (got == 0)
            finish(m_data);
        else
            m_stuck.start();
    }
    void finish(QByteArray data) {
        m_notifier.setEnabled(false);
        m_stuck.stop();
        m_data.clear();
        deleteLater();
        data.squeeze();
        m_done(data);
    }

    qsizetype m_limit;
    QByteArray m_data;
    std::function<void(const QByteArray &data)> m_done;
};

class DesktopClipboard::Giving : public Pipe {
public:
    Giving(int fd, const QByteArray &data, QObject *parent) : Pipe(fd, QSocketNotifier::Write, parent), m_data(data) {
        connect(&m_notifier, &QSocketNotifier::activated, this, &Giving::step);
        connect(&m_stuck, &QTimer::timeout, this, [this] { finish(); });
    }

private:
    void step() {
        const ssize_t put = ::write(m_fd, m_data.constData() + m_at, size_t(m_data.size() - m_at));
        if (put < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        m_at += std::max<ssize_t>(put, 0);
        if (put < 0 || m_at >= m_data.size())
            finish();
        else
            m_stuck.start();
    }
    void finish() {
        m_notifier.setEnabled(false);
        m_stuck.stop();
        deleteLater();
    }

    QByteArray m_data;
    qsizetype m_at = 0;
};

bool DesktopClipboard::open(QString *error) {
    const auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        release();
        return false;
    };
    // A program that closes its end before it has read everything.
    std::signal(SIGPIPE, SIG_IGN);
    m_display = wl_display_connect(nullptr);
    if (!m_display)
        return fail(QStringLiteral("no Wayland compositor answers"));
    m_registry = wl_display_get_registry(m_display);
    wl_registry_add_listener(m_registry, &kRegistry, this);
    wl_display_roundtrip(m_display);
    if (!m_manager || !m_seat)
        return fail(QStringLiteral("the desktop lacks ext-data-control"));
    m_device = ext_data_control_manager_v1_get_data_device(m_manager, m_seat);
    ext_data_control_device_v1_add_listener(m_device, &kDevice, this);
    // What is on it already.
    wl_display_roundtrip(m_display);

    m_notifier = new QSocketNotifier(wl_display_get_fd(m_display), QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, [this] {
        if (wl_display_dispatch(m_display) < 0)
            m_notifier->setEnabled(false);
    });
    m_beforeSleep = connect(QThread::currentThread()->eventDispatcher(), &QAbstractEventDispatcher::aboutToBlock, this,
                            [this] {
                                if (m_notifier->isEnabled()) {
                                    wl_display_dispatch_pending(m_display);
                                    wl_display_flush(m_display);
                                }
                            });
    return true;
}

void DesktopClipboard::release() {
    disconnect(m_beforeSleep);
    delete m_reads;
    delete std::exchange(m_notifier, nullptr);
    m_own = nullptr;
    for (const auto &source : m_sources)
        ext_data_control_source_v1_destroy(source->source);
    m_sources.clear();
    for (const auto &offer : m_offers)
        ext_data_control_offer_v1_destroy(offer->offer);
    m_offers.clear();
    m_offer = nullptr;
    if (m_device)
        ext_data_control_device_v1_destroy(std::exchange(m_device, nullptr));
    if (m_manager)
        ext_data_control_manager_v1_destroy(std::exchange(m_manager, nullptr));
    if (m_seat)
        wl_seat_destroy(std::exchange(m_seat, nullptr));
    if (m_registry)
        wl_registry_destroy(std::exchange(m_registry, nullptr));
    if (m_display)
        wl_display_disconnect(std::exchange(m_display, nullptr));
}

void DesktopClipboard::selected(ext_data_control_offer_v1 *offer) {
    delete m_reads;
    if (m_offer)
        forget(m_offer->offer);
    const auto found = std::find_if(m_offers.begin(), m_offers.end(),
                                    [offer](const auto &one) { return one->offer == offer; });
    m_offer = offer && found != m_offers.end() ? found->get() : nullptr;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_offer || !m_offer->types.contains(kMark)) {
        settle(m_offer && !typesToTake(m_offer->types).isEmpty() ? Clip::newId() : QByteArray(), now);
        return;
    }
    // One that Tailview put there, this one or another. It says which in a
    // moment, and is no news if it is the one put there last.
    m_unsettled = true;
    m_reads = new QObject(this);
    take(*m_offer, kMark, 64, m_reads, [this, now](const QByteArray &mark) {
        const QList<QByteArray> words = mark.split(' ');
        const qint64 copiedAt = words.value(1).toLongLong();
        if (Clip::isId(words.first()))
            settle(words.first(), copiedAt > 0 ? std::min(copiedAt, now) : now);
        else
            settle(Clip::newId(), now);
    });
}

void DesktopClipboard::settle(const QByteArray &id, qint64 copiedAt) {
    m_unsettled = false;
    if (!id.isEmpty() && id == m_id)
        return;
    m_id = id;
    m_copiedAt = copiedAt;
    emit changed();
}

void DesktopClipboard::forget(ext_data_control_offer_v1 *offer) {
    if (m_offer && m_offer->offer == offer)
        m_offer = nullptr;
    const auto gone = std::find_if(m_offers.begin(), m_offers.end(),
                                   [offer](const auto &one) { return one->offer == offer; });
    if (gone == m_offers.end())
        return;
    ext_data_control_offer_v1_destroy(offer);
    m_offers.erase(gone);
}

void DesktopClipboard::take(const Offer &offer, const QByteArray &type, qsizetype limit, QObject *all,
                            std::function<void(const QByteArray &data)> done) {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) {
        QTimer::singleShot(0, all, [done = std::move(done)] { done({}); });
        return;
    }
    ext_data_control_offer_v1_receive(offer.offer, type.constData(), ends[1]);
    ::close(ends[1]);
    wl_display_flush(m_display);
    new Taking(ends[0], limit, all, std::move(done));
}

void DesktopClipboard::read(std::function<void(const Clip &clip)> done) {
    if (m_id.isEmpty())
        return;
    if (m_own && m_own->clip.id == m_id) {
        done(m_own->clip);
        return;
    }
    // What is there by now may be something else, which is told of then.
    if (!m_offer || m_unsettled)
        return;
    if (!m_reads)
        m_reads = new QObject(this);

    // One type after the other, the text first, as long as it fits.
    struct Read {
        Clip clip;
        QList<QByteArray> types;
        std::function<void(const Clip &clip)> done;
    };
    auto read = std::make_shared<Read>();
    read->clip.id = m_id;
    read->clip.copiedAt = m_copiedAt;
    read->types = typesToTake(m_offer->types);
    read->done = std::move(done);
    auto next = std::make_shared<std::function<void()>>();
    *next = [this, read, again = std::weak_ptr(next)] {
        if (read->types.isEmpty()) {
            read->done(read->clip);
            return;
        }
        const QByteArray type = read->types.takeFirst();
        take(*m_offer, type, Clip::kMaxSize - read->clip.size(), m_reads,
             [read, type, next = again.lock()](const QByteArray &data) {
                 if (!data.isEmpty())
                     read->clip.parts.append({isText(type) ? QByteArray(Clip::kText) : type, data});
                 (*next)();
             });
    };
    if (!m_offer->types.contains(kSecretHint)) {
        (*next)();
        return;
    }
    take(*m_offer, kSecretHint, 64, m_reads, [read, next](const QByteArray &hint) {
        read->clip.secret = hint == kSecret;
        (*next)();
    });
}

void DesktopClipboard::put(const Clip &clip) {
    if (!m_device)
        return;
    auto source = std::make_unique<Source>();
    source->owner = this;
    source->clip = clip;
    source->source = ext_data_control_manager_v1_create_data_source(m_manager);
    ext_data_control_source_v1_add_listener(source->source, &kSource, source.get());
    const auto offer = [&source](const QByteArray &type) {
        ext_data_control_source_v1_offer(source->source, type.constData());
    };
    for (const Clip::Part &part : clip.parts) {
        if (part.type == Clip::kText)
            std::for_each(textTypes().begin(), textTypes().end(), offer);
        else
            offer(part.type);
    }
    if (clip.secret)
        offer(kSecretHint);
    offer(kMark);
    // The desktop says when it is done with the one before.
    m_own = source.get();
    m_id = clip.id;
    m_copiedAt = clip.copiedAt;
    ext_data_control_device_v1_set_selection(m_device, source->source);
    m_sources.push_back(std::move(source));
    wl_display_flush(m_display);
}

void DesktopClipboard::drop(const QByteArray &id) {
    // The desktop clears the clipboard only if this is still what is on it.
    if (m_own && m_own->clip.id == id)
        letGo(m_own);
}

void DesktopClipboard::give(const Clip &clip, const QByteArray &type, int fd) {
    QByteArray data;
    if (type == kMark)
        data = clip.id + ' ' + QByteArray::number(clip.copiedAt);
    else if (type == kSecretHint)
        data = clip.secret ? kSecret : "";
    else if (isText(type))
        data = clip.text();
    else
        for (const Clip::Part &part : clip.parts)
            if (part.type == type)
                data = part.data;
    if (data.isEmpty())
        ::close(fd);
    else
        new Giving(fd, data, this);
}

void DesktopClipboard::letGo(Source *source) {
    const bool current = source == m_own;
    if (current)
        m_own = nullptr;
    ext_data_control_source_v1_destroy(source->source);
    const auto gone = std::find_if(m_sources.begin(), m_sources.end(),
                                   [source](const auto &one) { return one.get() == source; });
    if (gone != m_sources.end())
        m_sources.erase(gone);
    if (m_display)
        wl_display_flush(m_display);
    if (current)
        emit replaced();
}

} // namespace

std::unique_ptr<Clipboard> Clipboard::ofDesktop(QString *error) {
    auto clipboard = std::make_unique<DesktopClipboard>();
    if (!clipboard->open(error))
        return nullptr;
    return clipboard;
}

#include "moc_clipboard.cpp"
