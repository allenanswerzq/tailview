#include "heap.h"

#include <QTimer>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include <malloc.h>
#include <sys/mman.h>
#include <unistd.h>

namespace heap {

void share() {
    mallopt(M_ARENA_MAX, 2);
    // A large block is memory of its own, which the system has back as soon as
    // it is freed. Left alone, glibc puts them on the heap once the first one
    // was freed, and a decoder's old tables leave holes there for good.
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
}

void giveBackSoon(QObject *context) {
    QTimer::singleShot(1000, context, giveBack);
}

void giveBack() {
    malloc_trim(0);
}

size_t used() {
    FILE *status = std::fopen("/proc/self/status", "re");
    if (!status)
        return 0;
    size_t kilobytes = 0;
    char line[256];
    while (std::fgets(line, sizeof line, status))
        if (std::sscanf(line, "RssAnon: %zu", &kilobytes) == 1)
            break;
    std::fclose(status);
    return kilobytes * 1024;
}

Blocks blocks() {
    Blocks found;
    FILE *maps = std::fopen("/proc/self/maps", "re");
    if (!maps)
        return found;
    char line[1024];
    while (std::fgets(line, sizeof line, maps)) {
        uintptr_t from = 0, to = 0;
        char access[5] = {};
        unsigned long inode = 1;
        int end = 0;
        // Memory of its own has no file, and no name after that.
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s %*s %*s %lu%n", &from, &to, access, &inode, &end) == 4 && inode == 0
            && std::strcmp(access, "rw-p") == 0 && line[end + std::strspn(line + end, " ")] == '\n'
            && to - from >= (4 << 20))
            found.emplace_back(from, to);
    }
    std::fclose(maps);
    return found;
}

void giveBackZeros(const Blocks &before) {
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    // Less than this in a row isn't a table.
    const size_t least = (1 << 20) / page;
    Blocks added = blocks();
    // The system makes one block of two that touch, so a new one may have
    // grown onto one that was there.
    for (const auto &[from, to] : before) {
        Blocks left;
        for (const auto &[start, end] : added) {
            if (start < std::min(end, from))
                left.emplace_back(start, std::min(end, from));
            if (std::max(start, to) < end)
                left.emplace_back(std::max(start, to), end);
        }
        added = std::move(left);
    }
    std::vector<unsigned char> there;
    for (const auto &[start, end] : added) {
        const size_t pages = (end - start) / page;
        there.resize(pages);
        if (mincore(reinterpret_cast<void *>(start), end - start, there.data()) != 0)
            continue;
        size_t zeros = 0;
        for (size_t i = 0; i <= pages; ++i) {
            const char *at = reinterpret_cast<const char *>(start) + i * page;
            if (i < pages && (there[i] & 1) && *at == 0 && std::memcmp(at, at + 1, page - 1) == 0) {
                ++zeros;
                continue;
            }
            if (zeros >= least)
                madvise(const_cast<char *>(at) - zeros * page, zeros * page, MADV_DONTNEED);
            zeros = 0;
        }
    }
}

} // namespace heap

