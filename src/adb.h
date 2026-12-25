#pragma once

// Android devices, through the adb server on this computer: the one program
// that holds the connections to them, which adb's own commands talk to as
// well. Its protocol is spoken to it directly, so a video stream goes from the
// phone to here with no process in between; the adb command is only run to
// start the server when it isn't up.

#include <QByteArray>
#include <QObject>
#include <QString>

#include <functional>

class QTcpSocket;

namespace adb {

// Whether the adb command is on this computer.
bool installed();

// One conversation: with the server itself when serial is empty, and with
// a service on that device otherwise.
class Stream : public QObject {
    Q_OBJECT

public:
    Stream(const QString &serial, const QByteArray &service, QObject *parent = nullptr);
    ~Stream() override;

    bool isOpen() const { return m_open; }
    void write(const QByteArray &data);
    QByteArray readAll();
    // Sends what was written before it closes; closed() doesn't come.
    void close();

signals:
    // The service is there, and what is written now goes to it.
    void opened();
    void arrived();
    // It ended, or never opened, and then the server says why.
    void closed(const QString &error);

private:
    void connectToServer();
    void startServer();
    void sendNext();
    void read();
    void end(const QString &error);

    QTcpSocket *m_socket;
    // What to ask for, one after the other, each once the one before is granted.
    QList<QByteArray> m_asks;
    bool m_serverStarted = false;
    bool m_open = false;
    bool m_ended = false;
};

struct Answer {
    QByteArray text;
    QString error;
    bool ok() const { return error.isEmpty(); }
};
using Done = std::function<void(const Answer &answer)>;

// Everything the service says until it ends, after it was given input.
void run(QObject *context, const QString &serial, const QByteArray &service, const QByteArray &input, int timeoutMs,
         Done done);
// The server's own answer to a request about its devices.
void ask(QObject *context, const QByteArray &service, int timeoutMs, Done done);
// Such an answer, out of its frame: a length in four hex digits and the text,
// with FAIL before it when the server says it didn't work.
Answer readAnswer(const QByteArray &raw);
// Has the server let go of a device, by a process of its own: this one may be
// about to quit.
void disconnectSoon(const QString &serial);

} // namespace adb
