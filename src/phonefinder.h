#pragma once

// Finds the way to an Android device and has the adb server connect to it.
// Android's wireless debugging listens on a port it picks anew every time it
// is turned on, and tells of it only on the local network, where a tailnet
// can't hear it. So this knocks: on 5555, where adb listens when told to, on
// the port that worked last, and then on all those Android picks from. A new
// computer pairs with the code the device shows; the port that takes the code
// is among those that answer.

#include <QDeadlineTimer>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>
#include <memory>

class PhoneFinder : public QObject {
    Q_OBJECT

public:
    enum class Trouble {
        // The device itself doesn't answer.
        NoAnswer,
        // It answers, but nothing there takes adb.
        Closed,
        // Wireless debugging is on, and doesn't know this computer.
        Unpaired,
        // It is asking its owner whether to let this computer in.
        Asking,
        // Nothing there took the code.
        WrongCode,
    };
    Q_ENUM(Trouble)

    // Where adb listens once told to with tcpip().
    static constexpr int kFixedPort = 5555;

    explicit PhoneFinder(QObject *parent = nullptr);

    // The port is the one to use, or -1 to look for it, lastPort first. With
    // a code this computer is paired with the device before.
    void find(const QString &address, int port, int lastPort, const QString &code = {});
    void cancel();
    static QString serialFor(const QString &address, int port);

signals:
    // Connected; ours when it wasn't before, so it is this app's to undo.
    void found(const QString &serial, int port, bool ours);
    void failed(PhoneFinder::Trouble trouble);
    // A line for the log.
    void note(const QString &line);

private:
    struct Knocking;
    using Knocked = std::function<void(const QList<int> &open, bool answered)>;
    // Whether anything takes a connection on these ports, a few hundred at a
    // time.
    void knock(const QList<int> &ports, Knocked done);
    void knockNext(const std::shared_ptr<Knocking> &knocking);
    void look(int port, int lastPort);
    void lookEverywhere(Knocked done);
    // Tries them all at once; done hears of the first that works or of the
    // likeliest trouble when none does.
    void connectAny(const QList<int> &ports, std::function<void(Trouble trouble)> none);
    void connectOne(int port, bool again, std::function<void(bool connected, bool ours, Trouble trouble)> done);
    void pairAny(const QList<int> &ports, const QString &code);
    void connectPaired(const QList<int> &ports, QDeadlineTimer until);
    void fail(Trouble trouble);

    // Everything on its way belongs to this, and goes with it.
    QObject *m_errands = nullptr;
    QString m_address;
    QHostAddress m_at;
    // Devices adb is connected to because of this, whose owners were asked.
    QSet<QByteArray> m_asked;
};
