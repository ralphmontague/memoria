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
#include <memoria/sql/errors.hpp>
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
#include <mutex>

#include <fcntl.h>
#include <sys/file.h>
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

Expected<std::shared_ptr<void>> hold_directory(const std::string& data)
{
    struct Held {
        int fd;
        ~Held() { ::close(fd); }
    };
    static std::mutex lock;
    static std::map<std::string, std::weak_ptr<void>> held;
    std::error_code ec;
    if (!fs::exists(data, ec)) return nullptr;
    const std::lock_guard guard(lock);
    auto& here = held[fs::canonical(data, ec).string()];
    if (auto h = here.lock()) return h;
    const int fd = ::open(data.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return make_error(ErrorCode::IO, "{}: {}", data, std::strerror(errno));
    auto h = std::make_shared<Held>(fd);
    // Where directories have no locks those of the databases' files are left.
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) return make_error(ErrorCode::CONFLICT, "another msqld works in {}", data);
    here = h;
    return h;
}

bool is_group(std::string_view text)
{
    size_t i = 0;
    return text.size() == 36 && std::ranges::all_of(text, [&](char c) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        i++;
        return dash ? c == '-' : (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

Expected<GroupSettings::Address> address_of(std::string_view text)
{
    const auto bad = [](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "{}", why); };
    GroupSettings::Address a;
    const size_t colon = text.rfind(':');
    if (colon == text.npos) return bad("HOST:PORT or NAME@HOST:PORT");
    std::string_view where = text.substr(0, colon);
    if (const size_t at = where.find('@'); at != where.npos) {
        a.name = std::string(where.substr(0, at));
        where.remove_prefix(at + 1);
        if (a.name.empty()) return bad("the name is missing before @");
    }
    a.host = std::string(where);
    if (a.host == "localhost") a.host = "127.0.0.1";
    if (auto r = actors::HrpcLinks::is_host(a.host); !r) return bad(r.error().message());
    // It goes from server to server as words of a line.
    if (std::ranges::any_of(a.name, [](char c) { return c <= ' ' || c == 127 || c == ',' || c == '"' || c == '='; })) return bad(std::format("\"{}\" is no name of a certificate", a.name));
    if (!number(text.substr(colon + 1), a.port) || !a.port) return bad("a port is a number from 1 to 65535");
    return a;
}

std::string shown(const sql::GroupServers::One& at) { return at.name.empty() ? std::format("{}:{}", at.host, at.port) : std::format("{}@{}:{}", at.name, at.host, at.port); }

Expected<std::map<uint64_t, GroupSettings::Address>> GroupSettings::list(const std::string& servers, std::string_view option)
{
    std::map<uint64_t, Address> all;
    const auto bad = [&](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "{} {}: {}", option, servers, why); };
    std::string_view rest = servers;
    while (!rest.empty()) {
        const std::string_view one = rest.substr(0, rest.find(','));
        rest.remove_prefix(std::min(rest.size(), one.size() + 1));
        const size_t eq = one.find('=');
        uint64_t id = 0;
        if (eq == one.npos || !one.substr(eq).contains(':')) return bad("ID=HOST:PORT or ID=NAME@HOST:PORT, one after another with commas");
        if (!number(one.substr(0, eq), id) || !id) return bad("an ID is a number from 1");
        auto a = address_of(one.substr(eq + 1));
        if (!a) return bad(std::format("server {}: {}", id, a.error().message()));
        for (const auto& [other, at]: all) if (one_host(at.host, a->host) && at.port == a->port) return bad(std::format("servers {} and {} have one address", other, id));
        if (!all.emplace(id, std::move(*a)).second) return bad(std::format("server {} is there twice", id));
    }
    if (all.empty()) return bad("it names no server");
    return all;
}

Expected<GroupSettings> GroupSettings::of(const std::string& servers, uint64_t self, Ways ways)
{
    GroupSettings s;
    s.self = self;
    s.ways = std::move(ways);
    const int files = !s.ways.certificate.empty() + !s.ways.key.empty() + !s.ways.authority.empty();
    if (files && s.ways.plain) return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-plain is without certificates: not with --copies-cert, --copies-key and --copies-ca");
    if (files && files < 3) return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-cert, --copies-key and --copies-ca go together");
    if (!s.ways.listen.empty() && !reactor::parse_ipv4(U8StringView(s.ways.listen))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-listen {}: not an IPv4 address", s.ways.listen);
    }
    if (servers.empty() && !self) return s;
    LOGOS_TRY(s.servers, list(servers, "--copies"));
    LOGOS_TRY_VOID(s.fits(s.servers));
    return s;
}

Expected<void> GroupSettings::fits(const std::map<uint64_t, Address>& all) const
{
    const auto own = all.find(self);
    if (own == all.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "--copy {}: --copies has no such server", self);
    if (ways.plain && ways.listen.empty() && !reactor::parse_ipv4(U8StringView(own->second.host))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies-plain: whoever can reach the port is believed, and {} is a name: say with --copies-listen ADDRESS where to "
                                                       "listen, 0.0.0.0 for all addresses of this machine", own->second.host);
    }
    if (all.size() > 1 && !ways.plain && ways.certificate.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "--copies: the servers are to know each other by certificates: --copies-cert, --copies-key and --copies-ca. "
                                                       "Without them whoever can reach their ports is believed: say --copies-plain if only they can");
    }
    return {};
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
        else if (word == "joins") id.joins = true;
        else if (word == "ends") id.ends = true;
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
    if (id.joins) text += "joins 1\n";
    if (id.ends) text += "ends 1\n";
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

namespace {

// A new server's directory gets its group's name before anything else.
Expected<GroupID> joins_group(const GroupSettings& settings, const std::string& data)
{
    std::error_code ec;
    // What a start leaves that was cut short here.
    fs::remove(global(data) / "group.id.new", ec);
    for (const auto& e: fs::directory_iterator(data, ec)) {
        const auto name = e.path().filename().string();
        // Files of an administrator's may be there, as pg_hba.conf.
        if (name.contains(".mdb") || (name == "global" && !(e.is_directory() && fs::is_empty(e.path(), ec)))) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "--join: {} has databases or was a server's ({}), and a server that comes to a group gets them all from it: give it an empty directory",
                              data, name);
        }
    }
    if (ec && ec != std::errc::no_such_file_or_directory) return make_error(ErrorCode::IO, "{}: {}", data, ec.message());
    if (fs::create_directories(data, ec)) { LOGOS_TRY_VOID(store::flush_directory(fs::absolute(data).parent_path())); }
    if (!ec) fs::create_directory(global(data), ec);
    if (ec) return make_error(ErrorCode::IO, "{}: {}", data, ec.message());
    LOGOS_TRY_VOID(store::flush_directory(data));
    GroupID id{.group = settings.join, .server = settings.self, .joins = true};
    LOGOS_TRY_VOID(write_group_id(data, id));
    return id;
}

std::map<uint64_t, sql::GroupServers::One> said(const GroupSettings& s)
{
    std::map<uint64_t, sql::GroupServers::One> r;
    for (const auto& [n, a]: s.servers) r[n] = {a.host, a.port, a.name};
    return r;
}

std::map<uint64_t, GroupSettings::Address> addresses(const sql::GroupServers& list)
{
    std::map<uint64_t, GroupSettings::Address> r;
    for (const auto& [n, a]: list.connected().all) r[n] = {a.host, a.port, a.name};
    return r;
}

}

Expected<std::optional<Begins>> begins_in_group(GroupSettings& settings, const std::string& data, const std::function<std::string (uint32_t, const std::string&)>& file)
{
    LOGOS_TRY(auto id, group_id(data));
    if (!id && !settings.join.empty()) { LOGOS_TRY(id, joins_group(settings, data)); }
    if (!id) {
        if (!settings.there() && !settings.ways.any()) return std::nullopt;
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is no group's: a new one begins with msqld --data DIR --make-group. "
                                                       "A server that comes to a group is started as msql_group_add() says there, with --join", data);
    }
    if (id->ends && !settings.ends) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} was of a group that was being given up, and may have by now what its other servers never heard of: run --make-group once more", data);
    }
    if (!settings.join.empty() && settings.join != id->group) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of the group {}, and --join says {}", data, id->group, settings.join);
    }
    if (!id->server && !settings.join.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{} is what a group begins with, and --join is for an empty directory", data);
    if (!id->server && !settings.self) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} has copies on other servers, and what is written here alone would be in none of them: start with --copies and --copy the "
                                                       "first time (--make-group begins a new group with it)", data);
    }
    if (id->server && settings.self && id->server != settings.self) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of server {} of its group, and --copy says {}", data, id->server, settings.self);
    }
    if (!settings.self) settings.self = id->server;
    const std::string directory = global(data).string();
    // What another server gave, if it was not in its place yet.
    LOGOS_TRY_VOID(sql::Copies::put_incoming(directory, file));
    LOGOS_TRY(auto at, sql::Copies::at(directory, said(settings), id->joins));
    if (!at.there && id->server && !id->joins) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} is gone: server {} does not know what it has promised to the others", (global(data) / "group.state").string(), id->server);
    }
    if (!id->server && !at.there) {
        if (settings.servers.size() > 1) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} begins a group, and that has one server at first: start it with --copies \"{}={}\" --copy {}. "
                                                           "SELECT msql_group_add('ADDRESS') there then says how to start each of the others, with an empty directory",
                              data, settings.self, shown(said(settings).at(settings.self)), settings.self);
        }
        // Of its own: another directory that --make-group made, or a copy of this one, begins another group.
        id->group = UUID::make_random().to_u8().to_std_string();
        LOGOS_TRY_VOID(write_group_id(data, *id));
    }
    if (at.removed) return make_error(ErrorCode::INVALID_ARGUMENT, "{}: server {} was removed from its group. Another one comes in an empty directory, by msql_group_add() on the server that leads", data, at.server);
    if (at.servers.all.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}: server {} {}: start with --copies and --copy", data, settings.self,
                          at.begins ? "has nothing from its group yet, and is to be told where the others are" : "has no list of its group's servers");
    }
    const auto all = addresses(at.servers);
    if (at.servers.all.contains(settings.self) && !all.contains(settings.self)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}: server {} is to leave its group, and another server has its address by now", data, settings.self);
    }
    if (!settings.ends) { LOGOS_TRY_VOID(settings.fits(all)); }
    return Begins{std::move(*id), std::move(at)};
}

Expected<std::optional<GroupSettings>> gives_up_group(const std::string& data)
{
    LOGOS_TRY(auto id, group_id(data));
    if (!id) return std::nullopt;
    const std::string directory = global(data).string();
    if (id->joins) return make_error(ErrorCode::INVALID_ARGUMENT, "{} has no databases yet: server {} was to get them from its group", data, id->server);
    LOGOS_TRY(const auto at, sql::Copies::at(directory, {}));
    if (!at.there) {
        if (!id->server) return std::nullopt;       // nobody has begun with it
        return make_error(ErrorCode::CORRUPT_DATA, "{} is gone, and with it what the databases lack of the group's log", (global(data) / "group.state").string());
    }
    if (at.removed) return make_error(ErrorCode::INVALID_ARGUMENT, "{}: server {} was removed from its group, and may lack what that did since: take the directory of another one", data, at.server);
    if (at.begins) return make_error(ErrorCode::INVALID_ARGUMENT, "{} has no databases yet: server {} was to get them from its group", data, at.server);
    id->server = at.server;
    id->ends = true;
    LOGOS_TRY_VOID(write_group_id(data, *id));
    GroupSettings s;
    s.self = at.server;
    s.ends = true;
    return s;
}

Expected<std::string> move_in_group(const std::string& data, const std::map<uint64_t, GroupSettings::Address>& to)
{
    LOGOS_TRY(const auto id, group_id(data));
    if (!id || !id->server || id->joins || id->ends) return make_error(ErrorCode::INVALID_ARGUMENT, "{} is of no server of a group", data);
    std::map<uint64_t, sql::GroupServers::One> all;
    for (const auto& [n, a]: to) all[n] = {a.host, a.port, a.name};
    auto r = sql::Copies::move(global(data).string(), all);
    if (!r) return make_error(ErrorCode::INVALID_ARGUMENT, "{}: {}", data, r.error().message());
    std::string text;
    for (const uint64_t n: *r) text += std::format("{}server {} is at {} now", text.empty() ? "" : ", ", n, shown(all.at(n)));
    return r->empty() ? std::format("{} has these addresses already", data) : std::format("{}: {}. The group hears of it when a server that was told so leads", data, text);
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

Expected<std::unique_ptr<GroupPart>> GroupPart::open(const GroupSettings& settings, const Begins& begins, const std::string& data, int cpu,
                                                    std::function<void (uint32_t)> makes_room)
{
    auto p = std::make_unique<GroupPart>();
    p->settings = settings;
    p->group_ = begins.id.group;
    sql::Copies::Settings c;
    if (!settings.ends && (settings.ways.plain || !settings.ways.certificate.empty())) {
        actors::HrpcLinks::Settings l;
        l.group = "msqld " + begins.id.group;
        l.self = settings.self;
        l.shards = 1;
        l.servers = addresses(begins.at.servers);
        // They end before `copies` does.
        l.removed = [part = p.get()](uint64_t by) { part->copies->was_removed(by); };
        l.plain = settings.ways.plain;
        l.certificate = settings.ways.certificate;
        l.key = settings.ways.key;
        l.authority = settings.ways.authority;
        l.listen = settings.ways.listen;
        l.cpu = cpu;
        LOGOS_TRY(p->links, actors::HrpcLinks::make(std::move(l)));
    }
    c.self = settings.self;
    c.servers = said(settings);
    c.joins = begins.id.joins;
    c.follows = [links = p->links, self = settings.self, own = addresses(begins.at.servers)[settings.self]](const sql::GroupServers& now) {
        if (!links) return;
        auto all = addresses(now);
        if (const auto it = all.find(self); it != all.end()) it->second = own;          // another one from the next start on
        if (auto r = links->set_servers_soon(std::move(all), now.highest); !r) {
            std::fprintf(stderr, "msqld: the connections to the other servers stay as they were: %s\n", to_string(r.error()).c_str());
        }
    };
    c.alone = settings.ends;
    c.directory = global(data).string();
    c.links = p->links;
    c.keep_bytes = settings.log_mb << 20;
    c.heals = true;
    c.makes_room = std::move(makes_room);
    LOGOS_TRY(p->copies, sql::Copies::open(std::move(c)));
    return p;
}

Expected<std::string> GroupPart::change(std::optional<int64_t> goes, const std::optional<std::string>& comes, bool moves)
{
    sql::ServersChange c;
    if (goes) {
        if (*goes < 1) return sql::sql_error_detail("42704", std::format("the group has no server {}", *goes), "");
        (moves ? c.moves : c.goes) = uint64_t(*goes);
    }
    if (comes) {
        auto a = address_of(*comes);
        if (!a) return sql::sql_error_detail("22023", std::format("the address of a server \"{}\": {}", *comes, a.error().message()), "");
        c.comes = {a->host, a->port, a->name};
        if (!links) {
            return sql::sql_error_detail("55000", "this server has no way to other ones",
                                         "It was started without --copies-cert, --copies-key and --copies-ca, and without --copies-plain: one of these is to be given first.");
        }
    }
    LOGOS_TRY(const uint64_t number, copies->change_servers(c));
    if (!comes) return std::format("server {} goes", c.goes);
    if (moves) {
        return std::format("server {} moves to {}: when msql_group has that address there, stop it, and start it at its new place. If it is stopped already, run msqld --data DIR "
                           "--move \"{}={}\" in its directory first", number, shown(*c.comes), number, shown(*c.comes));
    }
    std::string all;
    for (const auto& [id, at]: copies->servers().connected().all) all += std::format("{}{}={}", all.empty() ? "" : ",", id, shown(at));
    return std::format("--join {} --copy {} --copies \"{}\"", group_, number, all);
}

std::vector<sql::GroupRow> GroupPart::rows() const
{
    const auto s = copies->status();
    const auto certificates = links ? links->certificates() : std::map<uint64_t, actors::HrpcLinks::Certificate>();
    std::vector<sql::GroupRow> r;
    for (const auto& [id, a]: copies->servers().all) {
        sql::GroupRow g{.server = int64_t(id), .address = std::format("{}:{}", a.host, a.port), .leads = s.leader == id};
        g.role = a.goes ? "goes" : std::ranges::contains(s.votes, id) ? "votes" : "comes";
        if (!s.waits_for.empty() && s.waits_at == id) g.waits = s.waits_for;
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
