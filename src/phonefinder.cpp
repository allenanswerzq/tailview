#include "phonefinder.h"

#include <QHostInfo>
#include <QMetaEnum>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTimer>

#include <memory>

#include "adb.h"
#include "errands.h"

namespace {

// What Android gives a program that asks for any port (its
// ip_local_port_range), with some room below.
constexpr int kFirstPort = 30000;
constexpr int kLastPort = 61000;
// Knocks at once: each takes a file descriptor, of which a program has 1024.
constexpr int kAtOnce = 400;
constexpr int kKnockMs = 2500;
// Longer than the server itself waits for a device to answer.
constexpr int kConnectMs = 12000;
// A device that just took a code needs a moment to let the computer in: no
// new try starts after this long.
constexpr int kPairedMs = 10000;
constexpr int kPairedAgainMs = 500;

QString portList(const QList<int> &ports) {
    QStringList names;
    for (int port : ports)
        names << QString::number(port);
    return names.isEmpty() ? QStringLiteral("none") : names.join(", ");
}

} // namespace

struct PhoneFinder::Knocking {
    QList<int> waiting;
    int active = 0;
    QList<int> open;
    bool answered = false;
    Knocked done;
};

PhoneFinder::PhoneFinder(QObject *parent) : QObject(parent) {}

QString PhoneFinder::serialFor(const QString &address, int port) {
    return (address.contains(':') ? "[" + address + "]" : address) + ":" + QString::number(port);
}

void PhoneFinder::cancel() {
    errands::letGo(m_errands);
}

void PhoneFinder::find(const QString &address, int port, int lastPort, const QString &code) {
    cancel();
    m_errands = new QObject(this);
    m_address = address;
    // A name is looked up once for all the knocking.
    QHostInfo::lookupHost(address, m_errands, [this, all = m_errands, port, lastPort, code](const QHostInfo &info) {
        if (all != m_errands)
            return;
        if (info.addresses().isEmpty()) {
            emit note(QStringLiteral("%1 has no address: %2").arg(m_address, info.errorString()));
            fail(Trouble::NoAnswer);
            return;
        }
        m_at = info.addresses().constFirst();
        if (code.isEmpty()) {
            look(port, lastPort);
            return;
        }
        lookEverywhere([this, code](const QList<int> &open, bool answered) {
            if (open.isEmpty())
                fail(answered ? Trouble::Closed : Trouble::NoAnswer);
            else
                pairAny(open, code);
        });
    });
}

void PhoneFinder::look(int port, int lastPort) {
    QList<int> likely{port > 0 ? port : kFixedPort};
    if (port <= 0 && lastPort > 0 && lastPort != kFixedPort)
        likely << lastPort;
    knock(likely, [this, port](const QList<int> &open, bool answered) {
        if (!answered) {
            fail(Trouble::NoAnswer);
            return;
        }
        connectAny(open, [this, port, tried = open](Trouble trouble) {
            if (port > 0) {
                fail(trouble);
                return;
            }
            lookEverywhere([this, trouble, tried](QList<int> open, bool) {
                open.removeIf([&](int port) { return tried.contains(port); });
                connectAny(open, [this, trouble](Trouble there) { fail(std::max(trouble, there)); });
            });
        });
    });
}

void PhoneFinder::lookEverywhere(Knocked done) {
    QList<int> ports;
    for (int port = kLastPort; port >= kFirstPort; --port)
        ports << port;
    emit note(QStringLiteral("Looking for the port adb listens on, %1 to %2").arg(kFirstPort).arg(kLastPort));
    knock(ports, [this, done = std::move(done)](const QList<int> &open, bool answered) {
        emit note(QStringLiteral("Open there: %1").arg(portList(open)));
        done(open, answered);
    });
}

void PhoneFinder::knock(const QList<int> &ports, Knocked done) {
    auto knocking = std::make_shared<Knocking>();
    knocking->waiting = ports;
    knocking->done = std::move(done);
    const int first = int(std::min<qsizetype>(kAtOnce, ports.size()));
    knocking->active = first;
    for (int i = 0; i < first; ++i)
        knockNext(knocking);
}

void PhoneFinder::knockNext(const std::shared_ptr<Knocking> &knocking) {
    if (knocking->waiting.isEmpty()) {
        if (--knocking->active == 0)
            knocking->done(knocking->open, knocking->answered);
        return;
    }
    const int port = knocking->waiting.takeLast();
    auto *socket = new QTcpSocket(m_errands);
    socket->setProxy(QNetworkProxy::NoProxy);
    // Once for each knock, whichever comes first.
    auto over = [this, socket, knocking, port](bool open, bool answered) {
        socket->disconnect();
        socket->abort();
        socket->deleteLater();
        if (open)
            knocking->open << port;
        knocking->answered |= answered;
        knockNext(knocking);
    };
    connect(socket, &QTcpSocket::connected, socket, [over] { over(true, true); });
    connect(socket, &QTcpSocket::errorOccurred, socket, [over](QAbstractSocket::SocketError error) {
        // A refusal is an answer: the device is there.
        over(false, error == QAbstractSocket::ConnectionRefusedError);
    });
    auto *late = new QTimer(socket);
    late->setSingleShot(true);
    connect(late, &QTimer::timeout, socket, [over] { over(false, false); });
    late->start(kKnockMs);
    socket->connectToHost(m_at, quint16(port));
}

void PhoneFinder::connectAny(const QList<int> &ports, std::function<void(Trouble trouble)> none) {
    if (ports.isEmpty()) {
        none(Trouble::Closed);
        return;
    }
    struct Trying {
        qsizetype left;
        bool found = false;
        Trouble trouble = Trouble::Closed;
    };
    auto trying = std::make_shared<Trying>();
    trying->left = ports.size();
    for (int port : ports) {
        connectOne(port, false, [=, this](bool connected, bool ours, Trouble trouble) {
            if (trying->found)
                return;
            if (connected) {
                trying->found = true;
                // What the server still tries on the others comes to nothing.
                for (int other : ports)
                    if (other != port)
                        adb::ask(this, "host:disconnect:" + serialFor(m_address, other).toUtf8(), kConnectMs,
                                 [](const adb::Answer &) {});
                cancel();
                emit found(serialFor(m_address, port), port, ours);
                return;
            }
            if (int(trouble) > int(trying->trouble))
                trying->trouble = trouble;
            if (--trying->left == 0)
                none(trying->trouble);
        });
    }
}

void PhoneFinder::connectOne(int port, bool again,
                             std::function<void(bool connected, bool ours, Trouble trouble)> done) {
    const QByteArray serial = serialFor(m_address, port).toUtf8();
    adb::ask(m_errands, "host:connect:" + serial, kConnectMs, [=, this](const adb::Answer &answer) {
        emit note(QStringLiteral("adb: %1").arg(answer.ok() ? QString::fromUtf8(answer.text) : answer.error));
        if (answer.text.startsWith("connected to")) {
            m_asked.remove(serial);
            done(true, true, Trouble::Closed);
            return;
        }
        if (answer.text.startsWith("already connected to")) {
            // Which says nothing of whether it still is.
            adb::ask(m_errands, "host-serial:" + serial + ":get-state", kConnectMs, [=, this](const adb::Answer &state) {
                if (state.text == "device") {
                    done(true, m_asked.remove(serial), Trouble::Closed);
                } else if (state.text == "unauthorized" || state.error.contains("unauthorized")) {
                    done(false, false, Trouble::Asking);
                } else if (again) {
                    done(false, false, Trouble::Closed);
                } else {
                    adb::ask(m_errands, "host:disconnect:" + serial, kConnectMs,
                             [=, this](const adb::Answer &) { connectOne(port, true, done); });
                }
            });
            return;
        }
        if (answer.text.startsWith("failed to authenticate")) {
            // The server holds on to it, and is let in once its owner agrees.
            m_asked.insert(serial);
            done(false, false, Trouble::Asking);
            return;
        }
        // The server keeps a device it couldn't reach in its list.
        adb::ask(this, "host:disconnect:" + serial, kConnectMs, [](const adb::Answer &) {});
        // It took the connection and hung up on this computer's key; one
        // that didn't take it at all has its reason after a colon.
        const bool hungUp = answer.ok() && !answer.text.contains(": ");
        done(false, false, hungUp ? Trouble::Unpaired : Trouble::Closed);
    });
}

void PhoneFinder::pairAny(const QList<int> &ports, const QString &code) {
    auto left = std::make_shared<qsizetype>(ports.size());
    auto paired = std::make_shared<bool>(false);
    for (int port : ports) {
        const QByteArray service = "host:pair:" + code.toUtf8() + ":" + serialFor(m_address, port).toUtf8();
        adb::ask(m_errands, service, kConnectMs, [=, this](const adb::Answer &answer) {
            if (*paired)
                return;
            if (answer.text.startsWith("Successfully paired")) {
                *paired = true;
                emit note(QStringLiteral("Paired on port %1").arg(port));
                QList<int> others = ports;
                others.removeAll(port);
                connectPaired(others, QDeadlineTimer(kPairedMs));
                return;
            }
            emit note(QStringLiteral("Port %1 didn't take the code: %2")
                          .arg(port)
                          .arg(answer.ok() ? QString::fromUtf8(answer.text) : answer.error));
            if (--*left == 0)
                fail(Trouble::WrongCode);
        });
    }
}

void PhoneFinder::connectPaired(const QList<int> &ports, QDeadlineTimer until) {
    connectAny(ports, [this, ports, until](Trouble trouble) {
        if (until.hasExpired() || ports.isEmpty()) {
            fail(trouble);
            return;
        }
        errands::later(m_errands, kPairedAgainMs, [this, ports, until] { connectPaired(ports, until); });
    });
}

void PhoneFinder::fail(Trouble trouble) {
    cancel();
    emit note(QStringLiteral("No way in: %1").arg(QLatin1String(QMetaEnum::fromType<Trouble>().valueToKey(int(trouble)))));
    emit failed(trouble);
}

#include "moc_phonefinder.cpp"
