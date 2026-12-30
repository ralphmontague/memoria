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

#include "group.hpp"

#include <memoria/core/tools/uuid.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/store/device/block_device.hpp>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>

#include <fcntl.h>
#include <unistd.h>

namespace memoria::msqld {

namespace fs = std::filesystem;

namespace {

fs::path global(const std::string& data) { return fs::path(data) / "global"; }

template <typename T>
bool number(std::string_view text, T& to)
{
    const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), to);
    return err == std::errc{} && end == text.data() + text.size();
}

}

Expected<GroupSettings> GroupSettings::of(const std::string& servers, uint64_t self, bool plain)
{
    GroupSettings s;
    s.self = self;
    s.plain = plain;
    const auto bad = [&](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "--copies {}: {}", servers, why); };
    std::string_view rest = servers;
    while (!rest.empty()) {
        const std::string_view one = rest.substr(0, rest.find(','));
        rest.remove_prefix(std::min(rest.size(), one.size() + 1));
        const size_t eq = one.find('='), colon = one.rfind(':');
        uint64_t id = 0;
        actors::HrpcLinks::Address a;
        if (eq == one.npos || colon == one.npos || colon < eq) return bad("ID=HOST:PORT, one after another with commas");
        if (!number(one.substr(0, eq), id) || !id) return bad("an ID is a number from 1");
        a.host = std::string(one.substr(eq + 1, colon - eq - 1));
        if (a.host == "localhost") a.host = "127.0.0.1";
        if (!reactor::parse_ipv4(U8StringView(a.host))) return bad(std::format("{} is not an IPv4 address", a.host));
        if (!number(one.substr(colon + 1), a.port) || !a.port) return bad("a port is a number from 1 to 65535");
        for (const auto& [other, at]: s.servers) if (at == a) return bad(std::format("servers {} and {} have one address", other, id));
        if (!s.servers.emplace(id, std::move(a)).second) return bad(std::format("server {} is there twice", id));
    }
    if (s.servers.empty()) return bad("it names no server");
    if (!s.servers.contains(self)) return make_error(ErrorCode::INVALID_ARGUMENT, "--copy {}: --copies has no such server", self);
    if (s.servers.size() > 1 && !plain) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies: the servers talk over TCP without certificates, and whoever can reach their ports is "
                                                       "believed: say --copies-plain if only they can");
    }
    return s;
}

Expected<std::optional<GroupID>> group_id(const std::string& data)
{
    const auto path = global(data) / "group.id";
    std::error_code ec;
    if (!fs::exists(path, ec)) return std::nullopt;
    std::ifstream f(path);
    GroupID id;
    std::string word, value;
    while (f >> word >> value) {
        if (word == "group") id.group = value;
        else if (word != "server" || !number(value, id.server)) id.group.clear();
    }
    if (id.group.empty()) return make_error(ErrorCode::CORRUPT_DATA, "{} can't be read", path.string());
    return id;
}

Expected<void> write_group_id(const std::string& data, const GroupID& id)
{
    const auto path = (global(data) / "group.id").string(), aside = path + ".new";
    std::string text = std::format("group {}\n", id.group);
    if (id.server) text += std::format("server {}\n", id.server);
    const auto failed = [&] { return make_error(ErrorCode::IO, "{}: {}", aside, std::strerror(errno)); };
    const int fd = ::open(aside.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return failed();
    const bool good = ::write(fd, text.data(), text.size()) == ssize_t(text.size()) && ::fsync(fd) == 0;
    if (!good) {
        auto e = failed();
        ::close(fd);
        return e;
    }
    ::close(fd);
    if (::rename(aside.c_str(), path.c_str()) != 0) return failed();
    return store::flush_directory(global(data));
}

Expected<void> leave_group(const std::string& data)
{
    // The name first: without it the directory is no group's, whatever else is there.
    for (const char* name: {"group.id", "group.id.new", "group.state", "group.state.new", "group.log", "group.log.new"}) {
        const auto path = global(data) / name;
        std::error_code ec;
        if (fs::remove(path, ec)) { LOGOS_TRY_VOID(store::flush_directory(global(data))); }
        if (ec) return make_error(ErrorCode::IO, "{}: {}", path.string(), ec.message());
    }
    return {};
}

Expected<std::unique_ptr<GroupPart>> GroupPart::open(const GroupSettings& settings, const GroupID& id, const std::string& data, int cpu)
{
    if (id.server && id.server != settings.self) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of server {} of its group, and --copy says {}", data, id.server, settings.self);
    }
    std::error_code ec;
    if (id.server && !fs::exists(global(data) / "group.state", ec)) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} is gone: server {} does not know what it has promised to the others",
                          (global(data) / "group.state").string(), id.server);
    }
    auto p = std::make_unique<GroupPart>();
    p->settings = settings;
    if (settings.servers.size() > 1) {
        actors::HrpcLinks::Settings l;
        l.group = "msqld " + id.group;
        l.self = settings.self;
        l.shards = 1;
        l.servers = settings.servers;
        l.plain = settings.plain;
        l.cpu = cpu;
        LOGOS_TRY(p->links, actors::HrpcLinks::make(std::move(l)));
    }
    sql::Copies::Settings c;
    c.self = settings.self;
    for (const auto& [n, a]: settings.servers) c.servers[n] = std::format("server {} ({})", n, a.host);
    c.directory = global(data).string();
    c.links = p->links;
    c.keep_bytes = settings.log_mb << 20;
    LOGOS_TRY(p->copies, sql::Copies::open(std::move(c)));
    return p;
}

std::vector<sql::GroupRow> GroupPart::rows() const
{
    const auto s = copies->status();
    std::vector<sql::GroupRow> r;
    for (const auto& [id, a]: settings.servers) {
        sql::GroupRow g{.server = int64_t(id), .address = std::format("{}:{}", a.host, a.port), .leads = s.leader == id};
        g.here = id == settings.self;
        g.connected = g.here || (links && links->connected(id));
        if (g.here) {
            g.term = int64_t(s.term);
            g.confirmed = int64_t(s.confirmed);
            g.last = int64_t(s.last);
            g.kept = int64_t(s.kept);
            g.trouble = s.trouble;
        }
        r.push_back(std::move(g));
    }
    return r;
}

}
