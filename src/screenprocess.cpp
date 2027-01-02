#include "screenprocess.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"
#include "screencapture.h"
#include "vulkandevice.h"

extern char **environ;

namespace {

// Where the process finds its end of the socket: after the three every
// program has.
constexpr int kSocket = 3;
// It ends in milliseconds, once the picture being encoded is done.
constexpr int kEndLimitMs = 1000;
// A driver that crashes this many times in a row, each soon after the last,
// won't get better by trying again.
constexpr int kMaxCrashes = 3;
constexpr auto kSoon = std::chrono::seconds(10);

// What the two say to each other: one of these, then as many bytes. The host
// starts with Request, and closing the socket ends the process.
enum class Kind : uint32_t { Request, WantKeyframe, Frame, Keyframe, Note, Failed };
struct Head {
    Kind kind;
    uint32_t size;
};

bool send(int socket, Kind kind, const void *data = nullptr, size_t size = 0) {
    Head head = {kind, uint32_t(size)};
    iovec parts[2] = {{&head, sizeof head}, {const_cast<void *>(data), size}};
    msghdr message = {};
    message.msg_iov = parts;
    message.msg_iovlen = 2;
    while (message.msg_iovlen > 0) {
        ssize_t sent = sendmsg(socket, &message, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0)
            return false;
        while (message.msg_iovlen > 0 && size_t(sent) >= message.msg_iov->iov_len) {
            sent -= ssize_t(message.msg_iov->iov_len);
            ++message.msg_iov;
            --message.msg_iovlen;
        }
        if (message.msg_iovlen > 0) {
            message.msg_iov->iov_base = static_cast<char *>(message.msg_iov->iov_base) + sent;
            message.msg_iov->iov_len -= size_t(sent);
        }
    }
    return true;
}

bool read(int socket, void *to, size_t size) {
    auto *next = static_cast<char *>(to);
    while (size > 0) {
        const ssize_t got = recv(socket, next, size, MSG_WAITALL);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return false;
        next += got;
        size -= size_t(got);
    }
    return true;
}

// The next message; false once the other end is gone.
bool read(int socket, Kind *kind, std::vector<uint8_t> *data) {
    Head head;
    if (!read(socket, &head, sizeof head))
        return false;
    *kind = head.kind;
    data->resize(head.size);
    return read(socket, data->data(), head.size);
}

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
        char name[] = "tailview";
        char command[] = "screen";
        char *arguments[] = {name, command, nullptr};
        const int error = posix_spawn(&process, "/proc/self/exe", &files, nullptr, arguments, environ);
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

int runScreen() {
    // systemd stops a whole service at once. The host says goodbye to its
    // viewers first, then closes the socket.
    std::signal(SIGTERM, SIG_IGN);
    std::signal(SIGINT, SIG_IGN);
    // Else a list of processes calls it "exe", after the link it started from.
    pthread_setname_np(pthread_self(), "tailview");
    Kind kind;
    std::vector<uint8_t> data;
    if (!read(kSocket, &kind, &data) || kind != Kind::Request) {
        std::fprintf(stderr, "tailview host runs this itself, for each viewer.\n");
        return 1;
    }
    fcntl(kSocket, F_SETFD, FD_CLOEXEC);

    const QJsonObject json =
        QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(data.data()), qsizetype(data.size()))).object();
    StreamRequest request;
    request.display = json["display"].toString();
    request.codec = json["h265"].toBool() ? VideoCodec::H265 : VideoCodec::H264;
    request.fps = json["fps"].toInt();
    request.maxSize = QSize(json["maxWidth"].toInt(-1), json["maxHeight"].toInt(-1));
    QList<EncodingGpu> gpus;
    for (const QJsonValue &gpu : json["gpus"].toArray())
        gpus << EncodingGpu::fromJson(gpu.toObject());
    QStringList drivers;
    for (const EncodingGpu &gpu : std::as_const(gpus))
        if (gpu.way == EncodingGpu::Way::Vulkan)
            drivers << gpu.driver;
    // Unless one of them needs them all.
    if (!drivers.isEmpty() && !drivers.contains(QString()))
        vulkandevice::loadOnly(drivers);

    std::mutex sending;
    const auto say = [&sending](Kind kind, const void *what, size_t size) {
        std::lock_guard lock(sending);
        send(kSocket, kind, what, size);
    };
    const auto sayText = [&say](Kind kind, const QString &text) {
        const QByteArray bytes = text.toUtf8();
        say(kind, bytes.constData(), size_t(bytes.size()));
    };
    Log::pass([&sayText](const QString &text) { sayText(Kind::Note, text); });

    ScreenSource source(request, gpus);
    VideoSource::Sink sink;
    sink.frame = [&say](const uint8_t *frame, size_t size, bool keyframe) {
        say(keyframe ? Kind::Keyframe : Kind::Frame, frame, size);
    };
    sink.failed = [&sayText](const QString &why) { sayText(Kind::Failed, why); };
    QString error;
    if (!source.start(std::move(sink), &error))
        sayText(Kind::Failed, error);
    while (read(kSocket, &kind, &data))
        if (kind == Kind::WantKeyframe)
            source.requestKeyframe();
    source.stop();
    // Past the drivers' own tidying up: the system takes back everything.
    _exit(0);
}
