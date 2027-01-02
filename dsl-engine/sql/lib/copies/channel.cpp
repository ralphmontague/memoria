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

#include "copies_impl.hpp"

#include <memoria/core/tools/block_hash.hpp>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <sstream>
#include <unistd.h>

namespace memoria::sql::copies_impl {

namespace {

void put(std::vector<uint8_t>& out, uint64_t v)
{
    while (v >= 0x80) {
        out.push_back(uint8_t(v) | 0x80);
        v >>= 7;
    }
    out.push_back(uint8_t(v));
}

struct Reader {
    std::span<const uint8_t> in;
    size_t at{};
    bool bad{};
    uint64_t get()
    {
        uint64_t v = 0;
        for (size_t i = 0; i < 10 && at < in.size(); i++) {
            const uint8_t b = in[at++];
            if (i == 9 && b > 1) break;
            v |= uint64_t(b & 0x7F) << (7 * i);
            if (b < 0x80) return v;
        }
        bad = true;
        return 0;
    }
};

}

// ---- An entry: the term, how many parts, each one's database, number, flags and size, then the bytes of all

std::vector<uint8_t> entry_of(uint64_t term, std::span<const std::pair<uint32_t, Piece>> pieces, Heads& heads)
{
    std::vector<uint8_t> out;
    size_t bytes = 20;
    for (const auto& [oid, p]: pieces) bytes += p.bytes.size() + 30;
    out.reserve(bytes);
    put(out, term);
    put(out, pieces.size());
    for (const auto& [oid, p]: pieces) {
        put(out, oid);
        put(out, p.place.number);
        put(out, p.flags);
        put(out, p.bytes.size());
    }
    heads = {term, {}};
    for (const auto& [oid, p]: pieces) {
        heads.parts.push_back({oid, p.place.number, p.flags, out.size(), p.bytes.size()});
        out.insert(out.end(), p.bytes.begin(), p.bytes.end());
    }
    return out;
}

Expected<Heads> heads_of(std::span<const uint8_t> entry)
{
    Reader in{entry};
    Heads r;
    r.term = in.get();
    const uint64_t n = in.get();
    if (in.bad || n > entry.size() / 4) return make_error(ErrorCode::CORRUPT_DATA, "an entry's head can't be read");
    r.parts.reserve(n);
    for (uint64_t i = 0; i < n; i++) {
        Head h;
        const uint64_t oid = in.get();
        h.database = uint32_t(oid);
        h.number = in.get();
        const uint64_t flags = in.get();
        h.flags = uint8_t(flags);
        h.size = in.get();
        if (in.bad || oid > UINT32_MAX || flags > 7) return make_error(ErrorCode::CORRUPT_DATA, "part {} of an entry can't be read", i);
        r.parts.push_back(h);
    }
    uint64_t at = in.at;
    for (Head& h: r.parts) {
        if (h.size > entry.size() - at) return make_error(ErrorCode::CORRUPT_DATA, "an entry of {} bytes is too short for its parts", entry.size());
        h.from = at;
        at += h.size;
    }
    if (at != entry.size()) return make_error(ErrorCode::CORRUPT_DATA, "an entry has {} bytes that are no part's", entry.size() - at);
    return r;
}

std::vector<uint8_t> entry_of(uint64_t term, const DatabaseStatement& s)
{
    std::vector<uint8_t> out;
    put(out, term);
    put(out, uint64_t(s.what));
    put(out, s.oid);
    for (const auto* text: {&s.name, &s.locale, &s.mark}) {
        put(out, text->size());
        out.insert(out.end(), text->begin(), text->end());
    }
    put(out, s.from);
    put(out, s.from_number);
    return out;
}

Expected<std::pair<uint64_t, DatabaseStatement>> statement_of(std::span<const uint8_t> entry)
{
    Reader in{entry};
    std::pair<uint64_t, DatabaseStatement> r;
    auto& [term, s] = r;
    term = in.get();
    const uint64_t what = in.get(), oid = in.get();
    s.what = DatabaseStatement::What(what);
    s.oid = uint32_t(oid);
    for (auto* text: {&s.name, &s.locale, &s.mark}) {
        const uint64_t n = in.get();
        if (in.bad || n > entry.size() - in.at) return make_error(ErrorCode::CORRUPT_DATA, "a statement on a database can't be read");
        text->assign(reinterpret_cast<const char*>(entry.data()) + in.at, n);
        in.at += n;
    }
    const uint64_t from = in.get();
    s.from = uint32_t(from);
    s.from_number = in.get();
    if (in.bad || in.at != entry.size() || !what || what > 3 || oid > UINT32_MAX || from > UINT32_MAX) {
        return make_error(ErrorCode::CORRUPT_DATA, "a statement on a database can't be read");
    }
    return r;
}

std::vector<uint8_t> entry_of(uint64_t term, const GroupServers& s)
{
    std::vector<uint8_t> out;
    put(out, term);
    put(out, s.highest);
    put(out, s.all.size());
    for (const auto& [id, one]: s.all) {
        put(out, id);
        put(out, one.goes);
        put(out, one.port);
        for (const auto* text: {&one.host, &one.name}) {
            put(out, text->size());
            out.insert(out.end(), text->begin(), text->end());
        }
    }
    return out;
}

Expected<std::pair<uint64_t, GroupServers>> servers_of(std::span<const uint8_t> entry)
{
    const auto bad = [] { return make_error(ErrorCode::CORRUPT_DATA, "a list of the group's servers can't be read"); };
    Reader in{entry};
    std::pair<uint64_t, GroupServers> r;
    auto& [term, s] = r;
    term = in.get();
    s.highest = in.get();
    const uint64_t n = in.get();
    uint64_t last = 0;
    for (uint64_t i = 0; i < n; i++) {
        const uint64_t id = in.get(), goes = in.get(), port = in.get();
        if (in.bad || id <= last || id > s.highest || goes > 1 || port > UINT16_MAX) return bad();
        last = id;
        auto& one = s.all[id];
        one.goes = goes;
        one.port = uint16_t(port);
        for (auto* text: {&one.host, &one.name}) {
            const uint64_t size = in.get();
            if (in.bad || size > entry.size() - in.at) return bad();
            text->assign(reinterpret_cast<const char*>(entry.data()) + in.at, size);
            in.at += size;
        }
    }
    if (in.bad || !n || in.at != entry.size()) return bad();
    return r;
}

// ---- The two threads

void Channel::wake(std::unique_lock<std::mutex>& guard)
{
    auto p = std::exchange(sleeps, std::nullopt);
    guard.unlock();
    if (p) p->set_value();
}

bool Channel::give(Event e)
{
    std::unique_lock guard(lock);
    if (again && e.kind != Event::Kind::STOP) return false;
    if (e.kind == Event::Kind::PIECE) event_bytes += e.piece.bytes.size() + sizeof(Event);
    // One that is not looked at yet needs no other.
    if (e.kind == Event::Kind::AGREED && !events.empty() && events.back().kind == Event::Kind::AGREED) events.back() = std::move(e);
    else events.push_back(std::move(e));
    wake(guard);
    return true;
}

bool Channel::room()
{
    const std::lock_guard guard(lock);
    full = !again && event_bytes >= most;
    return !again && !full;
}

std::deque<Event> Channel::take()
{
    for (;;) {
        fibers::future<void> later;
        bool room = false;
        std::deque<Event> r;
        {
            const std::lock_guard guard(lock);
            if (!events.empty()) {
                r = std::exchange(events, {});
                event_bytes = 0;
                room = std::exchange(full, false);
            }
            else {
                sleeps.emplace();
                later = sleeps->get_future();
            }
        }
        if (room) bell->ring();
        if (!r.empty()) return r;
        (void)later.get();
    }
}

bool Channel::nothing_new()
{
    const std::lock_guard guard(lock);
    return events.empty();
}

void Channel::once_more()
{
    {
        const std::lock_guard guard(lock);
        // What ends it is not given twice.
        std::erase_if(events, [](const Event& e) { return e.kind != Event::Kind::STOP && e.kind != Event::Kind::REMOVED; });
        event_bytes = 0;
        full = false;
        again = true;
    }
    bell->ring();
}

void Channel::told(const SWMRPlace& sees, const SWMRPlace& there)
{
    {
        const std::lock_guard guard(lock);
        shown = sees;
        on_disk = there;
        doubt.reset();
    }
    bell->ring();
}

void Channel::about_to_show(uint64_t term, uint64_t number)
{
    const std::lock_guard guard(lock);
    shows = shows_in == term ? std::max(shows, number) : number;
    shows_in = term;
}

void Channel::may_show_all()
{
    const std::lock_guard guard(lock);
    shows = ~uint64_t{0};
}

void Channel::stop(std::string why, bool of_disk)
{
    {
        const std::lock_guard guard(lock);
        if (stopped.empty()) sick = of_disk;
        if (stopped.empty()) stopped = why.empty() ? "unknown" : std::move(why);
    }
    bell->ring();
}

void Channel::told_copied(Copied c)
{
    {
        const std::lock_guard guard(lock);
        if (wants_copy == c.path) copied = std::move(c);
    }
    bell->ring();
}

void Channel::ask_copy(std::string path)
{
    {
        const std::lock_guard guard(lock);
        copied.reset();
        wants_copy = std::move(path);
        if (wants_copy.empty()) return;
    }
    (void)give({.kind = Event::Kind::COPY});
}

std::string Channel::copy_wanted()
{
    const std::lock_guard guard(lock);
    return copied ? std::string() : wants_copy;
}

void Channel::resign(std::string why)
{
    {
        const std::lock_guard guard(lock);
        resigns = std::move(why);
    }
    bell->ring();
}

void Channel::tell_damaged(std::string why)
{
    {
        const std::lock_guard guard(lock);
        if (damaged == why) return;
        damaged = std::move(why);
    }
    bell->ring();
}

void Channel::told_summed(Summed s)
{
    {
        const std::lock_guard guard(lock);
        summed = std::move(s);
    }
    bell->ring();
}

std::string Channel::is_damaged()
{
    const std::lock_guard guard(lock);
    return damaged;
}

bool Channel::send(Piece& piece, bool wait)
{
    {
        const std::lock_guard guard(lock);
        if (wait && piece_bytes >= most) return false;
        piece_bytes += piece.bytes.size() + sizeof(Piece);
        pieces.push_back(std::move(piece));
    }
    bell->ring();
    return true;
}

// ---- The state's file

namespace {

constexpr std::string_view FirstLine = "memoria group state 1";

std::string sum(std::string_view text)
{
    return block_hash({reinterpret_cast<const uint8_t*>(text.data()), text.size()}).to_string();
}

Error failed(std::string_view what, const std::string& path)
{
    const int e = errno;
    return std::move(make_error(ErrorCode::IO, "can't {} {}: {}", what, path, std::strerror(e)).error());
}

struct Descriptor {
    int fd;
    ~Descriptor() { if (fd >= 0) ::close(fd); }
};

}

namespace {
// A database's name without spaces and control characters.
std::string words_of(std::string_view name)
{
    std::string r;
    for (const char c: name) {
        if (uint8_t(c) > 0x20 && c != '%' && c != 0x7F) r += c;
        else r += std::format("%{:02X}", unsigned(uint8_t(c)));
    }
    return r;
}
std::string name_of(std::string_view words)
{
    std::string r;
    for (size_t i = 0; i < words.size(); i++) {
        unsigned code = 0;
        if (words[i] == '%' && i + 2 < words.size() + 0 && std::from_chars(words.data() + i + 1, words.data() + i + 3, code, 16).ec == std::errc{}) {
            r += char(code);
            i += 2;
        }
        else r += words[i];
    }
    return r;
}
}

std::string to_text(const Kept& k)
{
    std::string t = std::format("{}\nserver {}\nstate {} {} {}\n", FirstLine, k.server, k.state.index, k.state.term, k.state.members.index);
    if (k.taken) t += "taken 1\n";
    if (k.removed) t += "removed 1\n";
    if (k.begins) t += "begins 1\n";
    if (!k.servers.all.empty()) t += std::format("servers {} {}\n", k.servers_at, k.servers.highest);
    const auto at = [&](std::string_view what, uint64_t id, std::string_view how, const GroupServers::One& s) {
        t += std::format("{} {} {} {} {}", what, id, how, s.port, words_of(s.host));
        if (!s.name.empty()) t += " " + words_of(s.name);
        t += '\n';
    };
    for (const auto& [id, s]: k.servers.all) at("at", id, s.goes ? "goes" : "stays", s);
    for (const auto& [id, m]: k.moves.all) {
        at("moves", id, "from", m.from);
        at("moves", id, "to", m.to);
    }
    if (k.done) t += std::format("done {}\n", k.done);
    if (k.last_oid) t += std::format("oid {}\n", k.last_oid);
    const auto list = [&](std::string_view name, const std::vector<replication::ServerID>& ids) {
        t += name;
        for (const uint64_t id: ids) t += std::format(" {}", id);
        t += '\n';
    };
    list("voters", k.state.members.members.voters);
    list("learners", k.state.members.members.learners);
    for (const auto& [oid, d]: k.databases) {
        t += std::format("database {} {} {}", oid, d.on_disk.term, d.on_disk.number);
        if (!d.stopped.empty()) {
            t += " stopped ";
            for (const char c: d.stopped) t += c == '\n' ? ' ' : c;
        }
        t += '\n';
        if (!d.name.empty()) t += std::format("name {} {}\n", oid, words_of(d.name));
        if (d.file) t += std::format("file {} {}\n", oid, *d.file);
        if (d.same) t += std::format("same {} 1\n", oid);
    }
    return t + "sum " + sum(t) + "\n";
}

Expected<Kept> kept_of(std::string_view text)
{
    const auto bad = [](std::string_view why) { return make_error(ErrorCode::CORRUPT_DATA, "the group's state is damaged: {}", why); };
    const size_t end = text.rfind("sum ");
    if (end == std::string_view::npos || (end && text[end - 1] != '\n')) return bad("it has no checksum");
    if (text.substr(end) != "sum " + sum(text.substr(0, end)) + "\n") return bad("its checksum is another one");
    std::istringstream in{std::string(text.substr(0, end))};
    std::string line;
    std::getline(in, line);
    if (line != FirstLine) return bad(std::format("it begins with \"{}\"", line));
    Kept k;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string what;
        words >> what;
        if (what == "server") words >> k.server;
        else if (what == "done") words >> k.done;
        else if (what == "taken") words >> k.taken;
        else if (what == "removed") words >> k.removed;
        else if (what == "begins") words >> k.begins;
        else if (what == "servers") words >> k.servers_at >> k.servers.highest;
        else if (what == "at") {
            uint64_t id{};
            GroupServers::One s;
            words >> id >> what >> s.port >> s.host;
            if (words.fail() || !id || id > k.servers.highest || (what != "goes" && what != "stays")) return bad(line);
            s.goes = what == "goes";
            s.host = name_of(s.host);
            if (words >> s.name) s.name = name_of(s.name);
            else words.clear();
            k.servers.all[id] = std::move(s);
        }
        else if (what == "moves") {
            uint64_t id{};
            GroupServers::One s;
            words >> id >> what >> s.port >> s.host;
            if (words.fail() || !k.servers.all.contains(id) || (what != "from" && what != "to")) return bad(line);
            s.host = name_of(s.host);
            if (words >> s.name) s.name = name_of(s.name);
            else words.clear();
            (what == "from" ? k.moves.all[id].from : k.moves.all[id].to) = std::move(s);
        }
        else if (what == "oid") words >> k.last_oid;
        else if (what == "name" || what == "file" || what == "same") {
            uint32_t oid{};
            words >> oid;
            const auto it = k.databases.find(oid);
            if (it == k.databases.end()) return bad(line);
            if (what == "same") words >> it->second.same;
            else if (what == "file") words >> it->second.file.emplace();
            else {
                std::string name;
                words >> name;
                it->second.name = name_of(name);
            }
        }
        else if (what == "state") words >> k.state.index >> k.state.term >> k.state.members.index;
        else if (what == "voters" || what == "learners") {
            auto& list = what == "voters" ? k.state.members.members.voters : k.state.members.members.learners;
            for (uint64_t id; words >> id;) list.push_back(id);
            if (!words.eof()) return bad(line);
            continue;
        }
        else if (what == "database") {
            uint32_t oid{};
            Kept::Database d;
            words >> oid >> d.on_disk.term >> d.on_disk.number;
            if (words && words >> what) {
                std::getline(words >> std::ws, d.stopped);
                if (what != "stopped" || d.stopped.empty()) return bad(line);
            }
            else if (words.eof()) words.clear();
            k.databases[oid] = std::move(d);
        }
        else return bad(line);
        if (words.fail()) return bad(line);
    }
    if (!k.databases.empty()) k.last_oid = std::max(k.last_oid, k.databases.rbegin()->first);
    return k;
}

Expected<std::optional<Kept>> read_kept(const std::string& path)
{
    const Descriptor f{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (f.fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        return std::unexpected(failed("open", path));
    }
    std::string text;
    char some[4096];
    for (ssize_t n; (n = ::read(f.fd, some, sizeof some)) != 0;) {
        if (n < 0) return std::unexpected(failed("read", path));
        text.append(some, size_t(n));
    }
    LOGOS_TRY(auto k, kept_of(text));
    return k;
}

Expected<void> sync_directory(const std::string& path)
{
    const Descriptor d{::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (d.fd < 0 || ::fsync(d.fd) != 0) return std::unexpected(failed("flush", path));
    return {};
}

Expected<void> write_kept(const std::string& path, const Kept& kept) { return write_text(path, to_text(kept)); }

Expected<void> write_text(const std::string& path, const std::string& text)
{
    const std::string aside = path + ".new";
    {
        const Descriptor f{::open(aside.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
        if (f.fd < 0) return std::unexpected(failed("make", aside));
        for (size_t at = 0; at < text.size();) {
            const ssize_t n = ::write(f.fd, text.data() + at, text.size() - at);
            if (n < 0) return std::unexpected(failed("write", aside));
            at += size_t(n);
        }
        if (::fsync(f.fd) != 0) return std::unexpected(failed("flush", aside));
    }
    if (::rename(aside.c_str(), path.c_str()) != 0) return std::unexpected(failed("rename", aside));
    return sync_directory(std::filesystem::path(path).parent_path().string());
}

}
