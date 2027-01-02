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

#include "states.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <unistd.h>

namespace memoria::sql::copies_impl {

namespace fs = std::filesystem;

namespace {

Unexpected failed(std::string_view what, const std::string& path)
{
    const int e = errno;
    return make_error(ErrorCode::IO, "can't {} {}: {}", what, path, std::strerror(e));
}

Expected<void> fresh_directory(const std::string& path)
{
    std::error_code ec;
    fs::remove_all(path, ec);
    if (!ec) fs::create_directory(path, ec);
    if (ec) return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
    return {};
}

}

std::string incoming(const std::string& directory) { return (fs::path(directory) / "incoming").string(); }
std::string States::in_path(uint32_t oid) const { return (fs::path(incoming(of_.directory())) / std::format("{}.mdb", oid)).string(); }
std::string States::out_path(uint32_t oid) const { return (fs::path(of_.directory()) / "outgoing" / std::format("{}.{}.mdb", copies_, oid)).string(); }

States::~States() { close_file(); }

// ---- The server that gives

// The files are read as they go. Whoever has it open keeps them, whatever becomes of their names.
struct States::Sends final: replication::States::Copy {
    std::string head;
    size_t at{};
    std::vector<int> files;
    size_t file{};

    ~Sends() override
    {
        for (const int fd: files) ::close(fd);
    }
    Expected<std::vector<uint8_t>> next(size_t most) override
    {
        std::vector<uint8_t> r;
        if (at < head.size()) {
            const size_t n = std::min(most, head.size() - at);
            r.assign(head.begin() + ptrdiff_t(at), head.begin() + ptrdiff_t(at + n));
            at += n;
            return r;
        }
        r.resize(most);
        while (file < files.size()) {
            const ssize_t n = ::read(files[file], r.data(), r.size());
            if (n < 0) return failed("read", "a copy for another server");
            if (n) {
                r.resize(size_t(n));
                return r;
            }
            file++;
        }
        return std::vector<uint8_t>();
    }
};

// What is asked for is of `has`: the databases that are sound there. The rest is copied by their threads, and is there when that server asks again.
Expected<std::unique_ptr<replication::States::Copy>> States::copy_for(uint64_t to, std::span<const uint8_t> has)
{
    const auto not_yet = [] { return std::unique_ptr<Copy>(); };
    const auto now = std::chrono::steady_clock::now();
    auto& feeds = of_.feeds();
    if (out_ && !waited_for()) drop_out();
    if (!out_) {
        LOGOS_TRY(const Kept there, kept_of({reinterpret_cast<const char*>(has.data()), has.size()}));
        // Its sound databases go on with the entries that they need, if the log has them. A copy may need older ones: the beginning of what is not
        // finished now.
        uint64_t from = there.state.index;
        for (const auto& [oid, d]: feeds) {
            if (!there.databases.contains(oid)) from = std::min(from, d.needs());
        }
        std::optional<Kept> state;
        if (!there.begins) {
            LOGOS_TRY(state, of_.state_after(from));
        }
        const bool goes_on = bool(state);
        if (!state) {
            LOGOS_TRY(state, of_.state_now());
        }
        if (!state) return not_yet();
        Out o{to, std::move(*state), {}, now};
        for (auto& [oid, d]: o.state.databases) {
            const auto it = there.databases.find(oid);
            if (it != there.databases.end() && goes_on) continue;
            if (it != there.databases.end() && it->second.on_disk == d.on_disk) d.same = true;
            else o.waits.insert(oid);
        }
        clean_ = false;
        LOGOS_TRY_VOID(fresh_directory((fs::path(of_.directory()) / "outgoing").string()));
        copies_++;
        for (const uint32_t oid: o.waits) feeds.at(oid).to->ask_copy(out_path(oid));
        out_ = std::move(o);
    }
    if (out_->to != to) return not_yet();
    out_->asked = now;
    for (auto it = out_->waits.begin(); it != out_->waits.end();) {
        const uint32_t oid = *it;
        const auto feed = feeds.find(oid);
        std::optional<Channel::Copied> c;
        bool asked = true;
        if (feed != feeds.end()) {
            const std::lock_guard guard(feed->second.to->lock);
            if (feed->second.to->copied && feed->second.to->copied->path == out_path(oid)) c = feed->second.to->copied;
            asked = feed->second.to->wants_copy == out_path(oid);
        }
        else c.emplace().failed = "it is dropped";
        if (!asked) {
            // It was closed and opened again since, for another name or with a state, and nobody makes the copy. All begins anew with the next question.
            drop_out();
            return not_yet();
        }
        if (!c) {
            (void)feed->second.to->give({.kind = Event::Kind::COPY});
            return not_yet();
        }
        if (!c->failed.empty()) {
            drop_out();
            return make_error(ErrorCode::IO, "database {} can't be copied: {}", oid, c->failed);
        }
        std::error_code ec;
        auto& d = out_->state.databases.at(oid);
        d.on_disk = c->place;
        d.file = fs::file_size(out_path(oid), ec);
        if (ec) {
            drop_out();
            return make_error(ErrorCode::IO, "{}: {}", out_path(oid), ec.message());
        }
        it = out_->waits.erase(it);
    }
    auto s = std::make_unique<Sends>();
    const std::string list = to_text(out_->state);
    s->head = std::format("{}\n", list.size()) + list;
    s->state = out_->state.state;
    for (const auto& [oid, d]: out_->state.databases) {
        if (!d.file) continue;
        const std::string path = out_path(oid);
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return failed("open", path);
        s->files.push_back(fd);
        ::unlink(path.c_str());
    }
    out_.reset();
    return std::unique_ptr<Copy>(std::move(s));
}

void States::drop_out()
{
    for (const uint32_t oid: out_->waits) {
        if (const auto feed = of_.feeds().find(oid); feed != of_.feeds().end()) feed->second.to->ask_copy({});
    }
    out_.reset();
}

void States::tidy()
{
    if (waited_for()) return;
    if (out_) drop_out();
    if (clean_) return;
    std::error_code ec;
    fs::remove_all(fs::path(of_.directory()) / "outgoing", ec);
    clean_ = !ec;
}

// It may be gone, or have all by now. Then neither the log nor other servers wait for it.
bool States::waited_for() const { return out_ && std::chrono::steady_clock::now() - out_->asked <= of_.patience(); }

std::optional<uint64_t> States::needs() const
{
    if (!waited_for()) return std::nullopt;
    return out_->state.state.index + 1;
}

// ---- The server that takes

std::vector<uint8_t> States::has()
{
    const std::string text = to_text(of_.what_is_here());
    return {text.begin(), text.end()};
}

void States::close_file()
{
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

Expected<void> States::begin(const replication::State& state)
{
    close_file();
    text_.clear();
    text_size_.reset();
    listed_ = false;
    came = {};
    state_ = state;
    return noted(fresh_directory(incoming(of_.directory())));
}

Expected<void> States::noted(Expected<void> r)
{
    if (r) return r;
    close_file();
    of_.took(came, r);
    std::error_code ec;
    fs::remove_all(incoming(of_.directory()), ec);
    return r;
}

// The next database that has a file, from file_ on; none: that was all.
Expected<void> States::next_file()
{
    while (file_ != came.databases.end() && !file_->second.file) ++file_;
    if (file_ == came.databases.end()) return {};
    left_ = *file_->second.file;
    const std::string path = in_path(file_->first);
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd_ < 0) return failed("make", path);
    return {};
}

Expected<void> States::take(std::span<const uint8_t> bytes)
{
    const auto damaged = [] { return make_error(ErrorCode::CORRUPT_DATA, "the state of another server can't be read"); };
    if (!listed_) {
        text_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!text_size_) {
            const size_t end = text_.find('\n');
            if (end == text_.npos) return text_.size() > 20 ? damaged() : Expected<void>{};
            text_size_ = std::strtoull(text_.c_str(), nullptr, 10);
            text_.erase(0, end + 1);
        }
        if (text_.size() < *text_size_) return {};
        LOGOS_TRY(came, kept_of(std::string_view(text_).substr(0, *text_size_)));
        if (came.state.index != state_.index || came.state.term != state_.term) return damaged();
        listed_ = true;
        LOGOS_TRY_VOID(of_.has_room(came));
        file_ = came.databases.begin();
        LOGOS_TRY_VOID(next_file());
        const std::string rest = std::exchange(text_, {}).substr(*text_size_);
        return rest.empty() ? Expected<void>{} : take({reinterpret_cast<const uint8_t*>(rest.data()), rest.size()});
    }
    while (!bytes.empty()) {
        if (fd_ < 0) return damaged();
        const ssize_t n = ::write(fd_, bytes.data(), size_t(std::min<uint64_t>(bytes.size(), left_)));
        if (n <= 0) return failed("write", in_path(file_->first));
        bytes = bytes.subspan(size_t(n));
        left_ -= uint64_t(n);
        if (left_) continue;
        if (::fsync(fd_) != 0) return failed("flush", in_path(file_->first));
        close_file();
        ++file_;
        LOGOS_TRY_VOID(next_file());
    }
    return {};
}

Expected<void> States::end()
{
    LOGOS_TRY_VOID(noted(ends()));
    of_.took(came, {});
    return {};
}

Expected<void> States::ends()
{
    if (!listed_ || fd_ >= 0) return make_error(ErrorCode::CORRUPT_DATA, "the state of another server ends too early");
    came.server = of_.what_is_here().server;
    came.taken = true;
    // One that goes on with the entries has what it had here, and not what the other server has.
    for (auto& [oid, d]: came.databases) {
        const auto own = of_.feeds().find(oid);
        if (!d.file && !d.same && own != of_.feeds().end()) d.on_disk = own->second.on_disk;
    }
    LOGOS_TRY_VOID(sync_directory(incoming(of_.directory())));
    // From here on it is this server's state.
    LOGOS_TRY_VOID(write_text((fs::path(incoming(of_.directory())) / "list").string(), to_text(came)));
    return sync_directory(of_.directory());
}

}
