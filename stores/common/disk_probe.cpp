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

#include <memoria/store/device/disk_probe.hpp>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/magic.h>
#include <memory>
#include <string>
#include <sys/vfs.h>
#include <unistd.h>

namespace memoria::store {

namespace {

// A file beside the database's, as its store writes it.
struct Probe {
    std::string path;
    int fd = -1;
    bool direct{};                      // not by the kernel's memory
    explicit Probe(const std::filesystem::path& of): path(of.string() + ".probe")
    {
        const int flags = O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC;
        fd = ::open(path.c_str(), flags | O_DIRECT, 0600);
        direct = fd >= 0;
        if (fd < 0 && errno == EINVAL) fd = ::open(path.c_str(), flags, 0600);
    }
    ~Probe()
    {
        if (fd < 0) return;
        ::close(fd);
        ::unlink(path.c_str());
    }
    Error failed(const char* what) const { return make_error(ErrorCode::IO, "can't {} {}: {}", what, path, std::strerror(errno)).error(); }
};

struct alignas(4096) Block { char bytes[4096]; };

}

Expected<void> probe_disk(const std::filesystem::path& of)
{
    std::error_code ec;
    if (std::filesystem::exists(of, ec) && !std::filesystem::is_regular_file(of, ec)) return {};         // a partition has nothing beside it
    const Probe p(of);
    if (p.fd < 0) return std::unexpected(p.failed("make"));
    auto block = std::make_unique<Block>();
    std::memset(block->bytes, 'm', sizeof block->bytes);
    if (::pwrite(p.fd, block->bytes, sizeof block->bytes, 0) != ssize_t(sizeof block->bytes)) return std::unexpected(p.failed("write"));
    if (::fdatasync(p.fd) != 0) return std::unexpected(p.failed("flush"));
    return {};
}

bool reads_the_disk(const std::filesystem::path& of)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(of, ec)) return true;
    const Probe p(of);
    struct statfs fs;
    return p.fd < 0 || p.direct || (::fstatfs(p.fd, &fs) == 0 && (fs.f_type == TMPFS_MAGIC || fs.f_type == RAMFS_MAGIC));
}

}
