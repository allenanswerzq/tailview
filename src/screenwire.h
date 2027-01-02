#pragma once

// What the host and the process that copies and encodes a screen for it
// (ScreenProcess, runScreen) say to each other, over a socket.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <sys/socket.h>
#include <sys/uio.h>

namespace screenwire {

// Where the process finds its end of the socket: after the three every
// program has.
constexpr int kSocket = 3;
// What the two say to each other: one of these, then as many bytes. The host
// starts with Request, and closing the socket ends the process.
enum class Kind : uint32_t { Request, WantKeyframe, Frame, Keyframe, Note, Failed };
struct Head {
    Kind kind;
    uint32_t size;
};

inline bool send(int socket, Kind kind, const void *data = nullptr, size_t size = 0) {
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

inline bool read(int socket, void *to, size_t size) {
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
inline bool read(int socket, Kind *kind, std::vector<uint8_t> *data) {
    Head head;
    if (!read(socket, &head, sizeof head))
        return false;
    *kind = head.kind;
    data->resize(head.size);
    return read(socket, data->data(), head.size);
}

} // namespace screenwire
