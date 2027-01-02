#include "programs.h"

#include <QFile>
#include <QFileInfo>
#include <QProcess>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

// Next to this one, as they are built, or where a package puts programs that
// people don't start themselves.
QString find(const QString &name) {
    const QString here = QFileInfo(QFile::symLinkTarget(QStringLiteral("/proc/self/exe"))).path();
    const QString installed = here + QStringLiteral("/../libexec/tailview/") + name;
    return QFileInfo::exists(installed) ? installed : here + QLatin1Char('/') + name;
}

int become(const QString &name, char **arguments) {
    const QByteArray program = find(name).toUtf8();
    execv(program.constData(), arguments);
    std::fprintf(stderr, "tailview: can't start %s: %s\n", program.constData(), std::strerror(errno));
    return 1;
}

} // namespace

int programs::becomeHost(char **arguments) {
    return become(QStringLiteral("tailview-host"), arguments);
}

int programs::becomeScreen(char **arguments) {
    return become(QStringLiteral("tailview-screen"), arguments);
}

QString programs::screen() {
    static const int kept = ::open(find(QStringLiteral("tailview-screen")).toUtf8().constData(), O_PATH | O_CLOEXEC);
    return QStringLiteral("/proc/%1/fd/%2").arg(getpid()).arg(kept);
}

bool programs::keepCopied(const QByteArray &clip) {
    // In memory, since it may be anything, and through a name, since the
    // other one opens it after this one is gone.
    const int fd = memfd_create("tailview-clip", MFD_CLOEXEC);
    QFile file;
    if (fd < 0 || !file.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle) || file.write(clip) != clip.size()
        || !file.flush())
        return false;
    QProcess process;
    process.setProgram(find(QStringLiteral("tailview-clipboard")));
    process.setStandardInputFile(QStringLiteral("/proc/%1/fd/%2").arg(getpid()).arg(fd));
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    return process.startDetached();
}
