#include "screenprocess.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"
#include "programs.h"
#include "screenwire.h"

extern char **environ;

using namespace screenwire;

namespace {

// It ends in milliseconds, once the picture being encoded is done.
constexpr int kEndLimitMs = 1000;
// A driver that crashes this many times in a row, each soon after the last,
// won't get better by trying again.
constexpr int kMaxCrashes = 3;
constexpr auto kSoon = std::chrono::seconds(10);

QByteArray toJson(const StreamRequest &request, const QList<EncodingGpu> &gpus) {
    QJsonArray each;
    for (const EncodingGpu &gpu : gpus)
        each.append(gpu.toJson());
    return QJsonDocument(QJsonObject{{"display", request.display},
                                     {"h265", request.codec == VideoCodec::H265},
                                     {"fps", request.fps},
                                     {"maxWidth", request.maxSize.width()},
                                     {"maxHeight", request.maxSize.height()},
                                     {"gpus", each}})
        .toJson(QJsonDocument::Compact);
}

} // namespace

struct ScreenProcess::Private {
    StreamRequest request;
    std::thread reader;
    std::atomic<bool> stopping{false};

    // Guards what follows, which the host's threads and the reader share.
    std::mutex mutex;
    // The first is the one to encode on.
    QList<EncodingGpu> gpus;
    pid_t process = -1;
    int socket = -1;
    std::chrono::steady_clock::time_point since;
    int crashes = 0;
    Sink sink;
    bool started = false;
    // Frames came that no one was there for: the next has to be a keyframe.
    bool missed = false;
    QString failure;

    // These three with the mutex held.
    void fail(const QString &why) {
        if (!failure.isEmpty())
            return;
        failure = why;
        if (started && sink.failed)
            sink.failed(why);
    }

    // Starts the process; false, having failed, when it can't.
    bool spawn() {
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) {
            fail(QStringLiteral("Can't make a socket: %1").arg(qt_error_string(errno)));
            return false;
        }
        // It gets its end of the socket and none of the host's other files, or
        // it would hold the viewers' connections open.
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_adddup2(&files, ends[1], kSocket);
        posix_spawn_file_actions_addclosefrom_np(&files, kSocket + 1);
        char name[] = "tailview-screen";
        char command[] = "screen";
        char *arguments[] = {name, command, nullptr};
        const int error = posix_spawn(&process, programs::screen().toUtf8().constData(), &files, nullptr, arguments, environ);
        posix_spawn_file_actions_destroy(&files);
        ::close(ends[1]);
        if (error != 0) {
            ::close(ends[0]);
            process = -1;
            fail(QStringLiteral("Can't start copying the screen: %1").arg(qt_error_string(error)));
            return false;
        }
        socket = ends[0];
        since = std::chrono::steady_clock::now();
        const QByteArray json = toJson(request, gpus);
        send(socket, Kind::Request, json.constData(), size_t(json.size()));
        return true;
    }

    // It ended by itself, most likely in a graphics driver. Starts it again on
    // the next GPU there is, and the viewer never notices more than a hitch.
    bool again() {
        int status = 0;
        waitpid(process, &status, 0);
        process = -1;
        ::close(socket);
        socket = -1;
        if (!failure.isEmpty())
            return false;
        const QString why = WIFSIGNALED(status)
            ? QStringLiteral("What copies and encodes the screen crashed (signal %1).").arg(WTERMSIG(status))
            : QStringLiteral("What copies and encodes the screen ended by itself (%1).").arg(WEXITSTATUS(status));
        crashes = std::chrono::steady_clock::now() - since < kSoon ? crashes + 1 : 1;
        if (crashes >= kMaxCrashes) {
            fail(why);
            return false;
        }
        gpus.append(gpus.takeFirst());
        Log::line(QStringLiteral("%1 Starting it again, on %2").arg(why, gpus.first().describe()));
        missed = true;
        return spawn();
    }

    void run(int from) {
        Kind kind;
        std::vector<uint8_t> data;
        for (;;) {
            if (!read(from, &kind, &data)) {
                std::lock_guard lock(mutex);
                if (stopping || !again())
                    return;
                from = socket;
                continue;
            }
            if (stopping)
                continue;
            const auto text = [&data] {
                return QString::fromUtf8(reinterpret_cast<const char *>(data.data()), qsizetype(data.size()));
            };
            if (kind == Kind::Note) {
                Log::line(text());
            } else if (kind == Kind::Failed) {
                std::lock_guard lock(mutex);
                fail(text());
            } else if (kind == Kind::Frame || kind == Kind::Keyframe) {
                {
                    std::lock_guard lock(mutex);
                    if (!started)
                        missed = true;
                    else if (kind == Kind::Keyframe)
                        missed = false;
                    if (missed)
                        continue;
                }
                sink.frame(data.data(), data.size(), kind == Kind::Keyframe);
            }
        }
    }
};

ScreenProcess::ScreenProcess(const StreamRequest &request, const QList<EncodingGpu> &gpus)
    : d(std::make_unique<Private>()) {
    d->request = request;
    d->gpus = gpus;
    std::lock_guard lock(d->mutex);
    if (d->spawn())
        d->reader = std::thread([this, from = d->socket] { d->run(from); });
}

ScreenProcess::~ScreenProcess() {
    stop();
}

bool ScreenProcess::start(Sink sink, QString *error) {
    std::lock_guard lock(d->mutex);
    if (!d->failure.isEmpty()) {
        if (error)
            *error = d->failure;
        return false;
    }
    d->sink = std::move(sink);
    d->started = true;
    if (d->missed)
        send(d->socket, Kind::WantKeyframe);
    return true;
}

void ScreenProcess::requestKeyframe() {
    std::lock_guard lock(d->mutex);
    send(d->socket, Kind::WantKeyframe);
}

void ScreenProcess::stop() {
    d->stopping = true;
    pid_t process = -1;
    {
        // From here on the reader leaves the process as it is.
        std::lock_guard lock(d->mutex);
        process = std::exchange(d->process, -1);
        if (process > 0)
            shutdown(d->socket, SHUT_WR);
    }
    if (process > 0) {
        const int handle = int(syscall(SYS_pidfd_open, process, 0));
        pollfd ended = {handle, POLLIN, 0};
        if (poll(&ended, 1, kEndLimitMs) <= 0) {
            Log::line(QStringLiteral("What copies and encodes the screen hung: ended it."));
            kill(process, SIGKILL);
        }
        if (handle >= 0)
            ::close(handle);
        waitpid(process, nullptr, 0);
    }
    if (d->reader.joinable())
        d->reader.join();
    std::lock_guard lock(d->mutex);
    if (d->socket >= 0)
        ::close(d->socket);
    d->socket = -1;
}
