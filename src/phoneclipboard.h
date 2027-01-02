#pragma once

// The clipboard of an Android device, as scrcpy's server hands it on: text
// only, and without an id of its own.

#include <QElapsedTimer>

#include <functional>

#include "clipboardshare.h"
#include "scrcpy.h"

class PhoneClipboard : public ClipboardLink {
    Q_OBJECT

public:
    // Sends a message on the server's control socket.
    using Write = std::function<void(const QByteArray &message)>;
    PhoneClipboard(const QString &peer, Write write, QObject *parent = nullptr);

    // What came on that socket.
    void arrived(const QByteArray &data) { m_reader.read(data); }
    // Whether the window that shows the device is in use. Android shows on its
    // screen what is put on its clipboard, so it only gets what is there then.
    void setInUse(bool inUse);

    QString peer() const override { return m_peer; }
    void tell(const QByteArray &id, qint64 ageMs) override;
    void ask(const QByteArray &id) override;
    void give(const Clip &clip) override;
    void takeBack(const QByteArray &id) override;

private:
    void copied(const QByteArray &text);

    QString m_peer;
    Write m_write;
    scrcpy::DeviceReader m_reader;
    bool m_inUse = false;
    // Told of, and not asked for yet.
    QByteArray m_waiting;
    // Copied there last, until someone asks for it.
    Clip m_copied;
    // What it was given and still has; it may say that was copied there.
    QByteArray m_givenId;
    QByteArray m_givenText;
    QElapsedTimer m_givenAgo;
};
