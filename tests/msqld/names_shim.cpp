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

// For LD_PRELOAD (names_test.py): each change of a file's name and each flush of a directory is a line in the file NAMES_LOG:
//
//   rename FROM TO | remove PATH | mkdir PATH | flush DIR
//
// While the file NAMES_LOG.full is there, no file can grow: the disk is full.
// While the file NAMES_LOG.kept is there, no name that ends with what it has can be removed or given.
// NAMES_KILL: a line that begins so is the process's last deed, SIGKILL follows it.

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <string>

namespace {

template <typename Fn>
Fn* next(const char* name) { return reinterpret_cast<Fn*>(::dlsym(RTLD_NEXT, name)); }

bool kept(const char* path)
{
    const char* const log = std::getenv("NAMES_LOG");
    if (!log) return false;
    std::string end;
    std::ifstream(std::string(log) + ".kept") >> end;
    return !end.empty() && std::string(path).ends_with(end);
}

std::string path_of(int fd)
{
    char at[4096];
    const auto n = ::readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), at, sizeof(at));
    return n > 0 ? std::string(at, size_t(n)) : std::string("?");
}

int note(int result, const std::string& what)
{
    const int error = errno;
    if (const char* const log = std::getenv("NAMES_LOG"); log && result == 0) {
        const int fd = ::open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
        const std::string line = what + "\n";
        (void)!::write(fd, line.data(), line.size());
        ::close(fd);
        if (const char* const last = std::getenv("NAMES_KILL"); last && line.starts_with(last)) ::kill(::getpid(), SIGKILL);
    }
    errno = error;
    return result;
}

}

extern "C" {

int posix_fallocate(int fd, off_t pos, off_t length)
{
    static const auto real = next<int(int, off_t, off_t)>("posix_fallocate");
    const char* const log = std::getenv("NAMES_LOG");
    return log && ::access((std::string(log) + ".full").c_str(), F_OK) == 0 ? ENOSPC : real(fd, pos, length);
}
int posix_fallocate64(int fd, off64_t pos, off64_t length) { return ::posix_fallocate(fd, pos, length); }

int rename(const char* from, const char* to) noexcept
{
    static const auto real = next<int(const char*, const char*)>("rename");
    if (kept(to)) { errno = EIO; return -1; }
    return note(real(from, to), std::string("rename ") + from + " " + to);
}
int remove(const char* path) noexcept
{
    static const auto real = next<int(const char*)>("remove");
    if (kept(path)) { errno = EIO; return -1; }
    return note(real(path), std::string("remove ") + path);
}
int unlink(const char* path) noexcept
{
    static const auto real = next<int(const char*)>("unlink");
    if (kept(path)) { errno = EIO; return -1; }
    return note(real(path), std::string("remove ") + path);
}
int unlinkat(int dir, const char* path, int flags) noexcept
{
    static const auto real = next<int(int, const char*, int)>("unlinkat");
    const std::string whole = path[0] == '/' || dir == AT_FDCWD ? std::string(path) : path_of(dir) + "/" + path;
    if (kept(whole.c_str())) { errno = EIO; return -1; }
    return note(real(dir, path, flags), "remove " + whole);
}
int mkdir(const char* path, mode_t mode) noexcept
{
    static const auto real = next<int(const char*, mode_t)>("mkdir");
    return note(real(path, mode), std::string("mkdir ") + path);
}
int fsync(int fd)
{
    static const auto real = next<int(int)>("fsync");
    struct stat s{};
    const bool dir = ::fstat(fd, &s) == 0 && S_ISDIR(s.st_mode);
    const int r = real(fd);
    return dir ? note(r, "flush " + path_of(fd)) : r;
}

}
