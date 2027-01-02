#include "adb.h"

#include <QHostAddress>
#include <QNetworkProxy>
#include <QProcess>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QTimer>

#include <memory>
#include <utility>

#include "errands.h"

namespace adb {

namespace {

QString command() {
    return QStandardPaths::findExecutable("adb");
}

// Where adb's own commands look for the server.
quint16 serverPort() {
    bool ok = false;
    const int port = qEnvironmentVariableIntValue("ANDROID_ADB_SERVER_PORT", &ok);
    return ok && port > 0 && port < 65536 ? quint16(port) : 5037;
}

} // namespace

bool installed() {
    return !command().isEmpty();
}

Stream::Stream(const QString &serial, const QByteArray &service, QObject *parent)
    : QObject(parent), m_socket(new QTcpSocket(this)) {
    if (!serial.isEmpty())
        m_asks << "host:transport:" + serial.toUtf8();
    m_asks << service;
    m_socket->setProxy(QNetworkProxy::NoProxy);
    connect(m_socket, &QTcpSocket::connected, this, [this] {
        m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        sendNext();
    });
    connect(m_socket, &QTcpSocket::readyRead, this, &Stream::read);
    connect(m_socket, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
        if (error == QAbstractSocket::ConnectionRefusedError && !m_serverStarted)
            startServer();
        else if (error == QAbstractSocket::RemoteHostClosedError && m_open)
            end({});
        else
            end(m_socket->errorString());
    });
    connectToServer();
}

Stream::~Stream() {
    m_socket->disconnect(this);
}

void Stream::connectToServer() {
    m_socket->connectToHost(QHostAddress::LocalHost, serverPort());
}

void Stream::startServer() {
    m_serverStarted = true;
    const QString adb = command();
    if (adb.isEmpty()) {
        end(QObject::tr("The adb command isn't installed on this computer."));
        return;
    }
    auto *process = new QProcess(this);
    connect(process, &QProcess::finished, this, [this, process] {
        process->deleteLater();
        connectToServer();
    });
    // The server outlives the command that starts it, and would keep its
    // output open.
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    process->start(adb, {"start-server"});
}

void Stream::sendNext() {
    const QByteArray ask = m_asks.constFirst();
    m_socket->write(QByteArray::number(ask.size(), 16).rightJustified(4, '0') + ask);
}

void Stream::read() {
    while (!m_open && !m_ended && m_socket->bytesAvailable() >= 4) {
        if (m_socket->peek(4) == "OKAY") {
            m_socket->skip(4);
            m_asks.removeFirst();
            if (m_asks.isEmpty()) {
                m_open = true;
                emit opened();
            } else {
                sendNext();
            }
            continue;
        }
        // FAIL, and the reason after its length.
        const QByteArray head = m_socket->peek(8);
        const int length = head.size() == 8 ? head.mid(4).toInt(nullptr, 16) : -1;
        if (length < 0 || m_socket->bytesAvailable() < 8 + length)
            return;
        m_socket->skip(8);
        end(QString::fromUtf8(m_socket->read(length)));
        return;
    }
    if (m_open && m_socket->bytesAvailable() > 0)
        emit arrived();
}

void Stream::end(const QString &error) {
    if (m_ended)
        return;
    m_ended = true;
    m_open = false;
    emit closed(error);
}

void Stream::write(const QByteArray &data) {
    if (m_open)
        m_socket->write(data);
}

QByteArray Stream::readAll() {
    return m_socket->readAll();
}

void Stream::close() {
    m_ended = true;
    m_open = false;
    m_socket->disconnect(this);
    m_socket->flush();
    m_socket->disconnectFromHost();
}

void run(QObject *context, const QString &serial, const QByteArray &service, const QByteArray &input, int timeoutMs,
         Done done) {
    auto *stream = new Stream(serial, service, context);
    auto text = std::make_shared<QByteArray>();
    auto over = std::make_shared<bool>(false);
    auto finish = [stream, text, over, done = std::move(done)](const QString &error) {
        if (std::exchange(*over, true))
            return;
        // What it said last may still be waiting to be read.
        *text += stream->readAll();
        stream->close();
        stream->deleteLater();
        done({*text, error});
    };
    QObject::connect(stream, &Stream::opened, stream, [stream, input] {
        if (!input.isEmpty())
            stream->write(input);
    });
    QObject::connect(stream, &Stream::arrived, stream, [stream, text] { *text += stream->readAll(); });
    QObject::connect(stream, &Stream::closed, stream, finish);
    errands::later(stream, timeoutMs, [finish] { finish(QObject::tr("The device took too long to answer.")); });
}

void ask(QObject *context, const QByteArray &service, int timeoutMs, Done done) {
    run(context, {}, service, {}, timeoutMs, [done = std::move(done)](const Answer &answer) {
        done(answer.ok() ? readAnswer(answer.text) : answer);
    });
}

Answer readAnswer(const QByteArray &raw) {
    const bool failed = raw.startsWith("FAIL");
    const QByteArray framed = failed ? raw.mid(4) : raw;
    bool ok = false;
    const int length = framed.left(4).toInt(&ok, 16);
    const QByteArray text = ok ? framed.mid(4, length) : framed;
    if (failed)
        return {{}, QString::fromUtf8(text)};
    return {text, {}};
}

void disconnectSoon(const QString &serial) {
    if (const QString adb = command(); !adb.isEmpty()) {
        QProcess process;
        process.setProgram(adb);
        process.setArguments({"disconnect", serial});
        process.setStandardOutputFile(QProcess::nullDevice());
        process.setStandardErrorFile(QProcess::nullDevice());
        process.startDetached();
    }
}

} // namespace adb

#include "moc_adb.cpp"
