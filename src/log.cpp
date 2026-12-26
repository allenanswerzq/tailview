#include "log.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cstdio>
#include <mutex>

namespace Log {

namespace {

// Past this the record starts over, the last one kept beside it as .1.
constexpr qint64 kLimitBytes = 8 * 1024 * 1024;

std::mutex mutex;
QFile *file = nullptr;
QString filePath;
qint64 written = 0;
// systemd stamps each line in the journal itself.
bool journal = false;
QtMessageHandler qtHandler = nullptr;
std::function<void(const QString &)> passed;

QString folder() {
    QString state = qEnvironmentVariable("XDG_STATE_HOME");
    if (state.isEmpty())
        state = QDir::homePath() + "/.local/state";
    return state + "/tailview";
}

// Called with the mutex held.
void rotate() {
    if (file) {
        file->close();
        delete file;
        file = nullptr;
    }
    QFile::remove(filePath + ".1");
    QFile::rename(filePath, filePath + ".1");
}

// Called with the mutex held.
void reopen() {
    if (QFileInfo(filePath).size() > kLimitBytes)
        rotate();
    file = new QFile(filePath);
    if (!file->open(QIODevice::Append | QIODevice::Text)) {
        delete file;
        file = nullptr;
        return;
    }
    written = file->size();
}

void write(const QString &text) {
    if (passed)
        return passed(text);
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    const QByteArray stamped = (stamp + ' ' + text + '\n').toUtf8();
    std::lock_guard lock(mutex);
    if (journal)
        std::fprintf(stderr, "%s\n", text.toUtf8().constData());
    else
        std::fputs(stamped.constData(), stderr);
    if (filePath.isEmpty())
        return;
    if (written + stamped.size() > kLimitBytes) {
        rotate();
        reopen();
    }
    if (!file)
        return;
    file->write(stamped);
    file->flush();
    written += stamped.size();
}

void qtMessage(QtMsgType type, const QMessageLogContext &context, const QString &message) {
    if (type == QtDebugMsg && !qEnvironmentVariableIsSet("TAILVIEW_DEBUG"))
        return;
    static const char *kinds[] = {"debug", "warning", "critical", "fatal", "info"};
    const int kind = int(type);
    write(QStringLiteral("qt %1: %2").arg(QLatin1String(kind >= 0 && kind < 5 ? kinds[kind] : "message"), message));
    if (type == QtFatalMsg && qtHandler)
        qtHandler(type, context, message);
}

} // namespace

void open(const QString &name) {
    {
        std::lock_guard lock(mutex);
        if (!filePath.isEmpty())
            return;
        journal = qEnvironmentVariableIsSet("JOURNAL_STREAM");
        QDir().mkpath(folder());
        filePath = folder() + '/' + name + ".log";
        reopen();
    }
    qtHandler = qInstallMessageHandler(qtMessage);
}

void pass(std::function<void(const QString &)> to) {
    passed = std::move(to);
    qtHandler = qInstallMessageHandler(qtMessage);
}

void line(const QString &text) {
    if (!passed) {
        std::lock_guard lock(mutex);
        if (filePath.isEmpty())
            return;
    }
    write(text);
}

QString path() {
    std::lock_guard lock(mutex);
    return filePath;
}

} // namespace Log
