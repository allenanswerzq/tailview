#include "buffermaker.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace {

// Where the process finds its end of the socket: after the three every
// program has.
constexpr int kSocket = 3;
constexpr int kMost = 4;
constexpr int kMostLayouts = 64;
// A card asleep takes a second or two to wake.
constexpr int kLimitMs = 10000;

struct Wanted {
    char renderNode[64];
    uint32_t format;
    int32_t width;
    int32_t height;
    int32_t count;
    uint32_t layoutCount;
    uint64_t layouts[kMostLayouts];
};
struct Made {
    struct {
        uint64_t modifier;
        uint32_t offset;
        uint32_t stride;
    } each[kMost];
};

// The buffers go along as open files.
union Files {
    char space[CMSG_SPACE(kMost * sizeof(int))];
    cmsghdr align;
};

bool hand(const std::vector<GpuBuffer> &buffers) {
    Made made = {};
    int fds[kMost] = {};
    for (size_t i = 0; i < buffers.size(); ++i) {
        const ScreenBuffer &screen = buffers[i].screen();
        made.each[i] = {screen.modifier, screen.offset, screen.stride};
        fds[i] = screen.fd;
    }
    iovec part = {&made, sizeof made};
    Files files = {};
    msghdr message = {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = files.space;
    message.msg_controllen = CMSG_SPACE(buffers.size() * sizeof(int));
    cmsghdr *head = CMSG_FIRSTHDR(&message);
    head->cmsg_level = SOL_SOCKET;
    head->cmsg_type = SCM_RIGHTS;
    head->cmsg_len = CMSG_LEN(buffers.size() * sizeof(int));
    std::memcpy(CMSG_DATA(head), fds, buffers.size() * sizeof(int));
    return sendmsg(kSocket, &message, MSG_NOSIGNAL) == ssize_t(sizeof made);
}

std::vector<GpuBuffer> take(int socket, uint32_t format, QSize size) {
    pollfd answer = {socket, POLLIN, 0};
    int ready;
    do {
        ready = poll(&answer, 1, kLimitMs);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0)
        return {};
    Made made = {};
    iovec part = {&made, sizeof made};
    Files files = {};
    msghdr message = {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = files.space;
    message.msg_controllen = sizeof files.space;
    if (recvmsg(socket, &message, MSG_CMSG_CLOEXEC | MSG_WAITALL) != ssize_t(sizeof made))
        return {};
    std::vector<GpuBuffer> buffers;
    const cmsghdr *head = CMSG_FIRSTHDR(&message);
    if (!head || head->cmsg_type != SCM_RIGHTS)
        return {};
    const size_t count = (head->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    int fds[kMost] = {};
    std::memcpy(fds, CMSG_DATA(head), count * sizeof(int));
    for (size_t i = 0; i < count; ++i) {
        ScreenBuffer one;
        one.fd = fds[i];
        one.format = format;
        one.modifier = made.each[i].modifier;
        one.offset = made.each[i].offset;
        one.stride = made.each[i].stride;
        one.size = size;
        buffers.emplace_back(one);
    }
    return buffers;
}

} // namespace

std::vector<GpuBuffer> buffermaker::make(const QString &renderNode, uint32_t format, QSize size,
                                         const std::vector<uint64_t> &layouts, int count) {
    Wanted wanted = {};
    const QByteArray node = renderNode.toUtf8();
    if (size_t(node.size()) >= sizeof wanted.renderNode || count > kMost)
        return {};
    std::memcpy(wanted.renderNode, node.constData(), size_t(node.size()));
    wanted.format = format;
    wanted.width = size.width();
    wanted.height = size.height();
    wanted.count = count;
    wanted.layoutCount = uint32_t(std::min<size_t>(layouts.size(), kMostLayouts));
    std::copy_n(layouts.begin(), wanted.layoutCount, wanted.layouts);

    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0)
        return {};
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, ends[1], kSocket);
    posix_spawn_file_actions_addclosefrom_np(&files, kSocket + 1);
    char name[] = "tailview-screen";
    char command[] = "buffers";
    char *arguments[] = {name, command, nullptr};
    pid_t process = -1;
    const int error = posix_spawn(&process, "/proc/self/exe", &files, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&files);
    ::close(ends[1]);
    std::vector<GpuBuffer> buffers;
    if (error == 0) {
        if (::send(ends[0], &wanted, sizeof wanted, MSG_NOSIGNAL) == ssize_t(sizeof wanted))
            buffers = take(ends[0], format, size);
        // It has nothing left to do, and may hang in a driver.
        kill(process, SIGKILL);
        waitpid(process, nullptr, 0);
    }
    ::close(ends[0]);
    return int(buffers.size()) == count ? std::move(buffers) : std::vector<GpuBuffer>();
}

int buffermaker::run() {
    Wanted wanted = {};
    if (recv(kSocket, &wanted, sizeof wanted, 0) != ssize_t(sizeof wanted) || wanted.count > kMost
        || wanted.layoutCount > kMostLayouts)
        return 1;
    const int fd = ::open(wanted.renderNode, O_RDWR | O_CLOEXEC);
    gbm_device *gpu = fd >= 0 ? gbm_create_device(fd) : nullptr;
    if (!gpu)
        return 1;
    std::vector<GpuBuffer> buffers(size_t(wanted.count));
    const std::vector<uint64_t> layouts(wanted.layouts, wanted.layouts + wanted.layoutCount);
    for (GpuBuffer &buffer : buffers)
        if (!buffer.make(gpu, wanted.format, QSize(wanted.width, wanted.height), layouts))
            return 1;
    // Past the driver's own tidying up, which takes as long again.
    _exit(hand(buffers) ? 0 : 1);
}
