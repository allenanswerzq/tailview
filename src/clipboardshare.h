#pragma once

// One clipboard for computers that watch one another: what is copied on any of
// them can be pasted on all. Each side says when something is copied, and the
// other asks for it if its own is older, so the newest copy wins, also after
// the connection was gone for a while.

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QString>

#include <functional>
#include <memory>
#include <optional>

#include "clipboard.h"

class QJsonObject;

// The way to one window or device, as long as it is open.
class ClipboardLink : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // The computer at the other end: with several windows open there, one of
    // them does for all.
    virtual QString peer() const = 0;
    // Something is on the clipboard here, since this long.
    virtual void tell(const QByteArray &id, qint64 ageMs) = 0;
    virtual void ask(const QByteArray &id) = 0;
    virtual void give(const Clip &clip) = 0;
    // A password that was taken off the clipboard.
    virtual void takeBack(const QByteArray &id) = 0;

signals:
    // The same from there.
    void told(const QByteArray &id, qint64 ageMs);
    void asked(const QByteArray &id);
    void given(const Clip &clip);
    void takenBack(const QByteArray &id);
};

class ClipboardShare : public QObject {
    Q_OBJECT

public:
    explicit ClipboardShare(std::unique_ptr<Clipboard> clipboard, QObject *parent = nullptr);
    ~ClipboardShare() override;

    // The desktop's clipboard, to share, or null, which the log hears of.
    static std::unique_ptr<ClipboardShare> ofDesktop();

    // Opens a link, or closes it.
    void add(ClipboardLink *link);
    void remove(ClipboardLink *link);
    // While the desktop here is locked, what is on its clipboard stays here.
    void setLocked(bool locked);
    // What came from elsewhere and is on the clipboard now: it goes with this
    // program unless another one takes it over. Not a password, which the
    // computer it came from can't take back any more then.
    Clip toLeaveBehind() const;

private:
    // What is known of the clip on the clipboard.
    struct Current {
        // Once it was read or came here.
        std::optional<size_t> hash;
        bool secret = false;
        QPointer<ClipboardLink> from;
    };
    struct Asked {
        QByteArray id;
        qint64 copiedAt = 0;
    };

    void changed();
    void greet(ClipboardLink *link);
    void tellOthers(const ClipboardLink *from);
    void told(ClipboardLink *link, const QByteArray &id, qint64 ageMs);
    void asked(ClipboardLink *link, const QByteArray &id);
    void given(ClipboardLink *link, const Clip &clip);
    void takenBack(ClipboardLink *link, const QByteArray &id);
    // Than what is on the clipboard here, as far as that can be told.
    bool isNewer(qint64 copiedAt) const;
    void know(const QByteArray &id);

    std::unique_ptr<Clipboard> m_clipboard;
    QList<ClipboardLink *> m_links;
    QHash<const ClipboardLink *, Asked> m_asked;
    Current m_current;
    // The last ones that were on the clipboard here, or on their way: one of
    // them coming back is no news.
    QList<QByteArray> m_known;
    // The password that is on the clipboard, to take it back everywhere when
    // it goes.
    QByteArray m_secret;
    bool m_locked = false;
};

// A link over a data channel of its own. What is said goes as JSON; a clip
// follows its JSON in pieces, and the next ones only go as the others say they
// came. How many are on the way at once goes by how soon they say so, so the
// keys and the picture, which share the connection, never wait behind much.
class ClipboardChannel : public ClipboardLink {
    Q_OBJECT

public:
    // Sends a message on the channel, as text or not.
    using Send = std::function<void(const QByteArray &data, bool text)>;
    ClipboardChannel(const QString &peer, Send send, QObject *parent = nullptr);

    // A message came on it.
    void arrived(const QByteArray &data, bool text);

    QString peer() const override { return m_peer; }
    void tell(const QByteArray &id, qint64 ageMs) override;
    void ask(const QByteArray &id) override;
    void give(const Clip &clip) override;
    void takeBack(const QByteArray &id) override;

    // A piece, and how much is on the way at once: at first, and at most.
    static constexpr qsizetype kPiece = 16 * 1024;
    static constexpr qsizetype kAtFirst = 2 * kPiece;
    static constexpr qsizetype kAtMost = 8 * kPiece;
    // Pieces wait behind one another this long at most, more or less.
    static constexpr int kWaitMs = 10;

private:
    void say(const QJsonObject &message);
    void begin(const QJsonObject &message);
    void piece(const QByteArray &data);
    void sendMore();
    void came();

    struct Sent {
        qsizetype size = 0;
        qint64 atMs = 0;
    };

    QString m_peer;
    Send m_send;
    // Going out: the part under way, and how much of it went.
    Clip m_out;
    qsizetype m_outPart = 0;
    qsizetype m_outAt = 0;
    QQueue<Sent> m_sent;
    qsizetype m_onTheWay = 0;
    qsizetype m_room = kAtFirst;
    // How soon a piece with none before it is known to have come, or -1.
    qint64 m_quickestMs = -1;
    QElapsedTimer m_clock;
    // Coming in: its parts as they fill up, and how big each will be.
    Clip m_in;
    QList<qsizetype> m_inSizes;
    qsizetype m_inPart = 0;
};
