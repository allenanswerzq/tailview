#include "programs.h"

#include <QFile>
#include <QFileInfo>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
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
