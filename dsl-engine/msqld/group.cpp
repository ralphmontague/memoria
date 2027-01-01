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
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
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

// Names are the same whatever the case of their letters is.
bool one_host(std::string_view a, std::string_view b)
{
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
    return std::ranges::equal(a, b, {}, lower, lower);
}

}

Expected<GroupSettings> GroupSettings::of(const std::string& servers, uint64_t self, Ways ways)
{
    GroupSettings s;
    s.self = self;
    s.ways = std::move(ways);
    const auto bad = [&](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "--copies {}: {}", servers, why); };
    std::string_view rest = servers;
    while (!rest.empty()) {
        const std::string_view one = rest.substr(0, rest.find(','));
        rest.remove_prefix(std::min(rest.size(), one.size() + 1));
        const size_t eq = one.find('='), colon = one.rfind(':');
        uint64_t id = 0;
        actors::HrpcLinks::Address a;
        if (eq == one.npos || colon == one.npos || colon < eq) return bad("ID=HOST:PORT or ID=NAME@HOST:PORT, one after another with commas");
        if (!number(one.substr(0, eq), id) || !id) return bad("an ID is a number from 1");
        std::string_view where = one.substr(eq + 1, colon - eq - 1);
        if (const size_t at = where.find('@'); at != where.npos) {
            a.name = std::string(where.substr(0, at));
            where.remove_prefix(at + 1);
            if (a.name.empty()) return bad(std::format("the name of server {} is missing before @", id));
        }
        a.host = std::string(where);
        if (a.host == "localhost") a.host = "127.0.0.1";
        if (auto r = actors::HrpcLinks::is_host(a.host); !r) return bad(r.error().message());
        if (!number(one.substr(colon + 1), a.port) || !a.port) return bad("a port is a number from 1 to 65535");
        for (const auto& [other, at]: s.servers) if (one_host(at.host, a.host) && at.port == a.port) return bad(std::format("servers {} and {} have one address", other, id));
        if (!s.servers.emplace(id, std::move(a)).second) return bad(std::format("server {} is there twice", id));
    }
    if (s.servers.empty()) return bad("it names no server");
    if (!s.servers.contains(self)) return make_error(ErrorCode::INVALID_ARGUMENT, "--copy {}: --copies has no such server", self);
    const int files = !s.ways.certificate.empty() + !s.ways.key.empty() + !s.ways.authority.empty();
    if (files && s.ways.plain) return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-plain is without certificates: not with --copies-cert, --copies-key and --copies-ca");
    if (files && files < 3) return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-cert, --copies-key and --copies-ca go together");
    if (!s.ways.listen.empty() && !reactor::parse_ipv4(U8StringView(s.ways.listen))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-listen {}: not an IPv4 address", s.ways.listen);
    }
    if (s.servers.size() > 1 && s.ways.plain && s.ways.listen.empty() && !reactor::parse_ipv4(U8StringView(s.servers.at(self).host))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-plain: whoever can reach the port is believed, and {} is a name: say with --copies-listen ADDRESS where to "
                                                       "listen, 0.0.0.0 for all addresses of this machine", s.servers.at(self).host);
    }
    if (s.servers.size() > 1 && !s.ways.plain && !files) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies: the servers are to know each other by certificates: --copies-cert, --copies-key and --copies-ca. "
                                                       "Without them whoever can reach their ports is believed: say --copies-plain if only they can");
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

Expected<std::unique_ptr<GroupPart>> GroupPart::open(const GroupSettings& settings, const GroupID& id, const std::string& data, int cpu,
                                                    std::function<void (uint32_t)> makes_room)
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
        l.plain = settings.ways.plain;
        l.certificate = settings.ways.certificate;
        l.key = settings.ways.key;
        l.authority = settings.ways.authority;
        l.listen = settings.ways.listen;
        l.cpu = cpu;
        LOGOS_TRY(p->links, actors::HrpcLinks::make(std::move(l)));
    }
    sql::Copies::Settings c;
    c.self = settings.self;
    for (const auto& [n, a]: settings.servers) c.servers[n] = std::format("server {} ({})", n, a.host);
    c.directory = global(data).string();
    c.links = p->links;
    c.keep_bytes = settings.log_mb << 20;
    c.heals = true;
    c.makes_room = std::move(makes_room);
    LOGOS_TRY(p->copies, sql::Copies::open(std::move(c)));
    return p;
}

std::vector<sql::GroupRow> GroupPart::rows() const
{
    const auto s = copies->status();
    const auto certificates = links ? links->certificates() : std::map<uint64_t, actors::HrpcLinks::Certificate>();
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
        if (const auto c = certificates.find(id); c != certificates.end()) {
            constexpr int64_t since_1970 = 946'684'800;
            g.certificate_until = (std::chrono::duration_cast<std::chrono::seconds>(c->second.until.time_since_epoch()).count() - since_1970) * 1'000'000;
        }
        r.push_back(std::move(g));
    }
    return r;
}

namespace {

std::string shown(std::chrono::system_clock::time_point time) { return std::format("{:%Y-%m-%d %H:%M:%S} UTC", std::chrono::floor<std::chrono::seconds>(time)); }

std::string shown(std::chrono::system_clock::duration left)
{
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(left).count();
    return s >= 2 * 86400 ? std::format("{} days", s / 86400) : s >= 2 * 3600 ? std::format("{} hours", s / 3600) : std::format("{} seconds", s);
}

}

void GroupPart::new_certificates()
{
    if (!links || settings.ways.plain) return;
    if (auto r = reactor::engine().run_in_thread_pool([&] { return links->new_certificates(); }); !r) {
        std::fprintf(stderr, "msqld: the group's certificates stay as they were: %s\n", to_string(r.error()).c_str());
        return;
    }
    std::fprintf(stderr, "msqld: the group's certificates were read again: this server's ends %s\n", shown(links->certificates().at(settings.self).until).c_str());
}

void GroupPart::look_at_certificates()
{
    if (!links) return;
    const auto now = std::chrono::system_clock::now();
    const auto at = std::chrono::steady_clock::now();
    for (const auto& [id, c]: links->certificates()) {
        if (!c.ends_soon(now)) continue;
        Said& last = said_[id];
        const bool ended = c.until <= now;
        if (last.until == c.until && last.ended == ended && at - last.at < std::chrono::days(1)) continue;
        last = {c.until, ended, at};
        const std::string whose = id == settings.self ? "this server" : std::format("server {}", id);
        const std::string when = !ended ? std::format("ends {}, in {}", shown(c.until), shown(c.until - now))
                                        : std::format("has ended {}: connections that are there go on, and new ones are refused", shown(c.until));
        std::fprintf(stderr, "msqld: the certificate of %s for the group %s. A new one is taken by SIGHUP or pg_reload_conf() there\n", whose.c_str(), when.c_str());
    }
}

}
