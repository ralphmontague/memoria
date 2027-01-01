// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// For LD_PRELOAD (healing_test.py): a disk that fails when it is told to. The file DISK_CTL is a page that the test writes: the errno with which writes,
// flushes, reads and changes of names fail, 0: they do not; how many did; and a part of the path of the files that they fail for.
// An errno of Dies: the process ends there, as if it were killed. The stores are to be read and written by calls: MEMORIA_SWMR_RING=0.

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

enum Kind { WRITE, FLUSH, READ, NAME };
constexpr int Dies = 9999;

struct Control {
    std::atomic<int32_t> fails[4];
    std::atomic<int64_t> failed[4];
    char only[256];
};

Control* control()
{
    static Control* const c = []() -> Control* {
        const char* const path = std::getenv("DISK_CTL");
        if (!path) return nullptr;
        using Open = int (*)(const char*, int, ...);
        const int fd = reinterpret_cast<Open>(::dlsym(RTLD_NEXT, "open"))(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) return nullptr;
        void* const at = ::mmap(nullptr, sizeof(Control), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        return at == MAP_FAILED ? nullptr : static_cast<Control*>(at);
    }();
    return c;
}

// Sets errno.
bool fails(Kind kind, const char* path)
{
    Control* const c = control();
    const int e = c ? c->fails[kind].load() : 0;
    if (!e || !std::strstr(path, c->only)) return false;
    c->failed[kind]++;
    if (e == Dies) ::_exit(9);
    errno = e;
    return true;
}

bool fails(Kind kind, int fd)
{
    Control* const c = control();
    if (!c || !c->fails[kind].load()) return false;
    char link[64], path[4096];
    std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t n = ::readlink(link, path, sizeof path - 1);
    if (n <= 0) return false;
    path[n] = 0;
    return fails(kind, path);
}

template <typename Fn>
Fn* next(const char* name) { return reinterpret_cast<Fn*>(::dlsym(RTLD_NEXT, name)); }

}

#define CALL(kind, result, name, parameters, arguments)                 \
    extern "C" result name parameters                                   \
    {                                                                   \
        static const auto real = next<result parameters>(#name);        \
        return fails(kind, fd) ? -1 : real arguments;                   \
    }

CALL(WRITE, ssize_t, write, (int fd, const void* b, size_t n), (fd, b, n))
CALL(WRITE, ssize_t, pwrite, (int fd, const void* b, size_t n, off_t at), (fd, b, n, at))
CALL(WRITE, ssize_t, pwrite64, (int fd, const void* b, size_t n, off64_t at), (fd, b, n, at))
CALL(WRITE, ssize_t, pwritev, (int fd, const iovec* v, int n, off_t at), (fd, v, n, at))
CALL(WRITE, ssize_t, pwritev64, (int fd, const iovec* v, int n, off64_t at), (fd, v, n, at))
CALL(WRITE, ssize_t, pwritev2, (int fd, const iovec* v, int n, off_t at, int flags), (fd, v, n, at, flags))
CALL(WRITE, ssize_t, pwritev64v2, (int fd, const iovec* v, int n, off64_t at, int flags), (fd, v, n, at, flags))
CALL(WRITE, int, fallocate, (int fd, int mode, off_t at, off_t n), (fd, mode, at, n))
CALL(WRITE, int, fallocate64, (int fd, int mode, off64_t at, off64_t n), (fd, mode, at, n))
CALL(FLUSH, int, fdatasync, (int fd), (fd))
CALL(FLUSH, int, fsync, (int fd), (fd))
CALL(READ, ssize_t, pread, (int fd, void* b, size_t n, off_t at), (fd, b, n, at))
CALL(READ, ssize_t, pread64, (int fd, void* b, size_t n, off64_t at), (fd, b, n, at))
CALL(READ, ssize_t, preadv, (int fd, const iovec* v, int n, off_t at), (fd, v, n, at))
CALL(READ, ssize_t, preadv64, (int fd, const iovec* v, int n, off64_t at), (fd, v, n, at))

// These return the error.
#define ALLOCATE(name, Offset)                                                          \
    extern "C" int name(int fd, Offset at, Offset n)                                    \
    {                                                                                   \
        static const auto real = next<int(int, Offset, Offset)>(#name);                 \
        return fails(WRITE, fd) ? errno : real(fd, at, n);                              \
    }
ALLOCATE(posix_fallocate, off_t)
ALLOCATE(posix_fallocate64, off64_t)

#define OPEN(name)                                                                      \
    extern "C" int name(const char* path, int flags, ...)                               \
    {                                                                                   \
        static const auto real = next<int(const char*, int, ...)>(#name);               \
        mode_t mode = 0;                                                                \
        if (flags & (O_CREAT | O_TMPFILE)) {                                            \
            va_list more;                                                               \
            va_start(more, flags);                                                      \
            mode = va_arg(more, mode_t);                                                \
            va_end(more);                                                               \
        }                                                                               \
        return (flags & O_CREAT) && fails(NAME, path) ? -1 : real(path, flags, mode);   \
    }
OPEN(open)
OPEN(open64)

extern "C" int rename(const char* from, const char* to) noexcept
{
    static const auto real = next<int(const char*, const char*)>("rename");
    return fails(NAME, from) ? -1 : real(from, to);
}
