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

#include "copy.hpp"

namespace memoria::sql {

using namespace std::chrono_literals;
using copies_impl::Event;
using copies_impl::Piece;

// ---- The leader's

Expected<void> Copy::Impl::Sink::piece(Storage& from, std::span<const uint8_t> bytes, bool is_last)
{
    place = from.next_place();
    Piece p{place, given ? uint8_t(0) : uint8_t(Piece::FIRST), {bytes.begin(), bytes.end()}};
    if (is_last) {
        p.flags |= Piece::LAST;
        last = std::move(p);
        return {};
    }
    if (!of.to->send(p, true)) {
        StackSuspend suspend;
        do {
            LOGOS_TRY_VOID(from.still_writes());
            fibers::this_fiber::sleep_for(1ms);
        } while (!of.to->send(p, true));
    }
    given = true;
    return {};
}

void Copy::Impl::Sink::committed() noexcept
{
    last->with = std::exchange(with, nullptr);
    of.to->send(*last, false);
    last.reset();
    given = false;
}

bool Copy::Impl::Sink::committed_with(CommandSink& other) noexcept
{
    auto* const o = dynamic_cast<Sink*>(&other);
    if (!o || !last) return false;
    o->with = std::make_shared<Piece::With>(of.database, std::move(*last));
    last.reset();
    given = false;
    return true;
}

// Nothing can take back a commit but a lost lead.
void Copy::Impl::Sink::take_back(const std::string& why) noexcept { of.to->resign(why); }

void Copy::Impl::Sink::dropped() noexcept
{
    last.reset();
    with.reset();
    if (std::exchange(given, false)) {
        Piece p{place, Piece::GONE, {}};
        of.to->send(p, false);
    }
}

// Shows the commits that are agreed on when no COMMIT waits for them. It can wait for the
// next confirmation, which comes by the other fiber.
void Copy::Impl::show()
{
    std::unique_lock lk(mutex);
    while (!ends) {
        if (!stopped.empty() || st().all_shown()) {
            if (stopped.empty()) tell();
            shows.wait_for(lk, LooksEvery);
            // A COMMIT that failed may be the last thing that the store did.
            if (auto why = stopped.empty() && st().copy_role() == CopyRole::leads ? st().writers_refused() : std::string(); !why.empty()) {
                lk.unlock();
                stop(std::format("the database can't be written: {}", why), true);
                lk.lock();
            }
            continue;
        }
        lk.unlock();
        auto r = st().show_agreed();
        if (!r) stop("a commit can't be written: ", r.error());
        else if (!st().all_shown()) fibers::this_fiber::sleep_for(1ms);
        lk.lock();
    }
}

void Copy::Impl::tell(bool anyhow)
{
    if (!anyhow && st().copy_role() == CopyRole::waits) return;
    std::pair now{st().shown_place(), st().on_disk_place()};
    // A point may have what was applied and is not shown yet. The group takes what is on the disk for seen, so it hears of that with the next show.
    const bool ahead = now.second > now.first;
    if (ahead && told) now.second = told->second;
    if (told != now && (!ahead || told)) {
        told = now;
        to->told(now.first, now.second);
    }
    if (st().bytes_since_point() > MostNew && !std::exchange(much, true)) due.notify_all();
}

// The consistency points, apart from what is shown (docs/shown-commits-design.md, 5). A crash loses what came since the last one, and the log has it.
void Copy::Impl::points()
{
    std::unique_lock lk(mutex);
    bool again = false;         // the last one has a commit that is not confirmed yet
    while (!ends) {
        due.wait_for(lk, again ? std::min(disk_every, std::chrono::milliseconds(20)) : disk_every, [&] { return ends || (much && !again); });
        if (ends) break;
        again = false;
        if (stopped.empty()) {
            lk.unlock();
            to->tell_damaged(differs.empty() ? st().damaged() : differs);
            lk.lock();
            if (ends) break;
        }
        const bool wants = stopped.empty() && !st().doubt() && st().point_lags();
        if (!wants) {
            much = false;
            continue;
        }
        lk.unlock();
        auto r = st().make_point();
        if (!r) stop("the database can't be written: ", r.error());
        else {
            again = !*r && st().point_lags();
            if (!again) much = false;
            tell();
        }
        lk.lock();
    }
}

// Nothing is told to it any more, and no session writes. The next start needs nothing from the log then.
Expected<void> Copy::Impl::last_point()
{
    LOGOS_TRY_VOID(show_applied());
    LOGOS_TRY_VOID(st().make_point());
    tell(true);
    return {};
}

namespace {

struct Led final: LeadProof {
    const std::shared_ptr<const replication::Proof> group;
    explicit Led(std::shared_ptr<const replication::Proof> g): group(std::move(g)) {}
    uint64_t now() const noexcept override { return group->now(); }
    bool holds(uint64_t term, uint64_t at) const noexcept override { return group->holds(term, at); }
};

}

Expected<void> Copy::Impl::leads(uint64_t term)
{
    if (begun) follower->drop();
    begun.reset();
    follower.reset();
    to->about_to_show(term, st().last_place().number);
    LOGOS_TRY_VOID(st().lead(term, to->proof ? std::make_shared<Led>(to->proof) : nullptr));
    dirty = false;
    tell();
    st().tell(std::make_unique<Sink>(*this));
    return {};
}

Expected<void> Copy::Impl::go_back()
{
    // The COMMITs that are confirmed return now without a point of their own. The group may lead on for a while, when only the database is closed.
    to->may_show_all();
    st().stop_leading();
    if (hooks.lost) hooks.lost();
    while (!st().can_go_back()) {
        if (hooks.end_writers) hooks.end_writers();
        fibers::this_fiber::sleep_for(1ms);
    }
    LOGOS_TRY_VOID(st().go_back());
    // The COMMITs that waited are about to end, and the next lead is not to begin before.
    while (st().commits_wait()) fibers::this_fiber::sleep_for(1ms);
    return {};
}

// ---- A follower's

Expected<void> Copy::Impl::follows()
{
    st().follow();
    tell();
    follower.emplace(st());
    usable = true;
    return {};
}

Expected<void> Copy::Impl::show_applied()
{
    LOGOS_TRY_VOID(st().show_applied());
    dirty = false;
    shown_at = std::chrono::steady_clock::now();
    tell();
    return {};
}

Expected<bool> Copy::Impl::apply(Piece& p)
{
    const SWMRPlace had = st().last_place();
    if (st().doubt()) {                     // is `had` confirmed?
        if (p.flags & Piece::LAST && p.place == had) { LOGOS_TRY_VOID(no_more_doubt(true)); }
        return true;                        // if not, REACHED says so
    }
    if (p.place.number <= had.number) {
        if ((p.flags & Piece::LAST) && p.place.number == had.number && p.place != had) {
            return make_error(ErrorCode::CORRUPT_DATA, "{}: transaction {} is one of term {} here, and the group has one of term {}",
                              Differs, had.number, had.term, p.place.term);
        }
        return true;
    }
    if (p.flags & Piece::GONE) {
        if (begun) follower->drop();
        begun.reset();
        return true;
    }
    if (p.flags & Piece::FIRST) {
        if (begun) follower->drop();
        begun.reset();
        if (p.place.number != had.number + 1) {
            return make_error(ErrorCode::CORRUPT_DATA, "{}: transaction {} comes after {}", Differs, p.place.number, had.number);
        }
        begun = p.place;
    }
    if (begun != p.place) {
        // The end of one that was gone, where the entries are given once more.
        if (!(p.flags & Piece::LAST)) return true;
        return make_error(ErrorCode::CORRUPT_DATA, "transaction {} of term {} comes without its beginning", p.place.number, p.place.term);
    }
    LOGOS_TRY_VOID(follower->piece(p.bytes, p.flags & Piece::LAST));
    if (p.flags & Piece::LAST) {
        LOGOS_TRY_VOID(follower->commit(p.place));
        begun.reset();
        dirty = true;
    }
    return true;
}

// ----

Expected<void> Copy::Impl::no_more_doubt(bool confirmed)
{
    LOGOS_TRY_VOID(st().settle_doubt(confirmed));
    LOGOS_TRY_VOID(follows());
    if (!confirmed) to->once_more();
    return {};
}

Expected<bool> Copy::Impl::take(Event& e)
{
    switch (e.kind) {
        case Event::Kind::PIECE: return apply(e.piece);
        case Event::Kind::AGREED: {
            st().agreed(e.number);
            const std::lock_guard lk(mutex);
            shows.notify_all();
            return true;
        }
        case Event::Kind::LOST: {
            auto r = go_back();
            if (r) r = follows();
            return r ? Expected<bool>(true) : std::unexpected(std::move(r.error()));
        }
        case Event::Kind::REACHED: {
            if (!st().doubt() || e.number <= st().last_place().term) return true;
            auto r = no_more_doubt(false);
            return r ? Expected<bool>(false) : std::unexpected(std::move(r.error()));
        }
        case Event::Kind::LEAD: {
            auto r = leads(e.number);
            return r ? Expected<bool>(true) : std::unexpected(std::move(r.error()));
        }
        case Event::Kind::CONFIRMED: {
            if (!st().doubt()) return true;
            auto r = no_more_doubt(true);
            return r ? Expected<bool>(true) : std::unexpected(std::move(r.error()));
        }
        case Event::Kind::COPY:
            // One that is under way ends when nobody wants it, or looks for the next one. Nothing waits for it here: it needs what comes by the events.
            if (copying) return true;
            if (copier.joinable()) (void)copier.join();
            copying = true;
            copier = fibers::fiber(fibers::attributes{"copies: copy", Stack}, [this] {
                while (true) {
                    const std::string path = to->copy_wanted();
                    if (path.empty() || ends) break;
                    make_copy(path);
                }
                copying = false;
            });
            return true;
        case Event::Kind::LEADER: st().set_leader(std::move(e.text)); return true;
        case Event::Kind::DIFFERS: {
            LOGOS_TRY_VOID(differs_in(e));
            return true;
        }
        case Event::Kind::REMOVED: stop(std::move(e.text), false); return true;
        case Event::Kind::STOP: break;
    }
    ends = true;
    return false;
}

// The file for another server. It has what is confirmed when the copy begins, or more: all that is shown by now. The last commit of a database that was
// opened and has not heard yet whether that is confirmed is not in the file.
void Copy::Impl::make_copy(const std::string& path)
{
    Channel::Copied c{path, st().place_before().value_or(st().shown_place()), {}};
    if (auto r = st().copy_to(path); !r) c.failed = to_string(r.error());
    to->told_copied(std::move(c));
}

// In a fiber of its own, each time that a transaction asks for it. What can't be read is found by damaged().
void Copy::Impl::add_up()
{
    std::unique_lock lk(mutex);
    while (!ends) {
        adds.wait(lk, [&] { return ends || to_add; });
        if (ends) break;
        to_add = false;
        lk.unlock();
        {
            Database own = session.session();
            auto began = std::chrono::steady_clock::now();
            auto r = DatabaseAccess::engine(own).st->sums([&] {
                if (const auto now = std::chrono::steady_clock::now(); now - began >= Adds) {
                    fibers::this_fiber::sleep_for(4 * (now - began));
                    began = std::chrono::steady_clock::now();
                }
                return !ends && !to_add && stopped.empty();
            });
            if (!r) to->tell_damaged(differs.empty() ? st().damaged() : differs);
            else if (*r) {
                copies_impl::Summed s{(*r)->place.number, (*r)->place.term, (*r)->at, (*r)->total(), {}};
                for (const auto& [n, x]: (*r)->all) s.all.emplace_hint(s.all.end(), n, storage_impl::mark_after(x.sum, x.entries));
                to->told_summed(std::move(s));
            }
        }
        lk.lock();
    }
}

// Most servers have another copy, so this one counts as damaged (docs/copies-compared-design.md, 5).
Expected<void> Copy::Impl::differs_in(const Event& e)
{
    std::string in;
    size_t n = 0;
    for (const uint64_t c: e.containers) {
        if (n++ == 5) {
            in += std::format(" and {} more", e.containers.size() - 5);
            break;
        }
        LOGOS_TRY(const auto name, st().container_of(c));
        in += (in.empty() ? "" : ", ") + name;
    }
    differs = std::format("after transaction {} it is not as that of {}{}{}", e.number, e.text, in.empty() ? "" : ", in ", in);
    to->tell_damaged(differs);
    return {};
}

void Copy::Impl::stop(std::string_view what, const Error& why)
{
    const auto state = sqlstate(why);
    to->differs = to_string(why).contains(Differs);
    stop(std::string(what) + to_string(why), state == "58030" || state == "53100" || !st().writers_refused().empty());
}

void Copy::Impl::stop(std::string why, bool sick)
{
    if (!stopped.empty()) return;
    stopped = std::move(why);
    usable = false;
    if (begun) follower->drop();
    begun.reset();
    st().abandon();
    st().set_leader("");
    to->stop(stopped, sick);
    if (hooks.stopped) hooks.stopped(stopped);
}

void Copy::Impl::run()
{
    fibers::fiber shower(fibers::attributes{"copies: show", Stack}, [this] { show(); });
    fibers::fiber pointer(fibers::attributes{"copies: points", Stack}, [this] { points(); });
    fibers::fiber adder(fibers::attributes{"copies: sums", Stack}, [this] { add_up(); });
    st().on_compare([this] { to_add = true, adds.notify_all(); });
    if (stopped.empty() && !st().doubt()) {
        if (auto r = follows(); !r) stop("", r.error());
    }
    while (!ends) {
        if (dirty && stopped.empty()) {
            // What comes within a moment is shown at once.
            const auto at = shown_at + point_every;
            const auto wanted = [&] { return to->place < to->wanted; };
            while (std::chrono::steady_clock::now() < at && !wanted() && to->nothing_new()) fibers::this_fiber::sleep_for(1ms);
            if (std::chrono::steady_clock::now() >= at || (wanted() && to->nothing_new())) {
                if (auto r = show_applied(); !r) stop("what was applied can't be written: ", r.error());
            }
        }
        if (!dirty || !stopped.empty() || !to->nothing_new()) {
            for (Event& e: to->take()) {
                if (!stopped.empty() && e.kind != Event::Kind::STOP) continue;
                auto r = take(e);
                if (!r) stop("", r.error());
                else if (!*r) break;
            }
        }
    }
    if (copier.joinable()) (void)copier.join();
    if (begun) follower->drop();
    begun.reset();
    follower.reset();
    {
        const std::lock_guard lk(mutex);
        due.notify_all();
        adds.notify_all();
    }
    st().on_compare({});
    (void)adder.join();
    (void)pointer.join();
    // What is not confirmed yet comes by the log, if it is one day.
    if (stopped.empty() && st().copy_role() == CopyRole::leads) {
        if (auto r = go_back(); !r) stop("", r.error());
    }
    if (stopped.empty() && !st().doubt()) {
        if (auto r = last_point(); !r) stop("", r.error());
    }
    {
        const std::lock_guard lk(mutex);
        shows.notify_all();
    }
    (void)shower.join();
    st().tell(nullptr);
}

Copy::Copy() = default;
Copy::~Copy() = default;
void Copy::run() { impl_->run(); }
bool Copy::usable() const noexcept { return impl_->usable; }
void Copy::stop() { (void)impl_->to->give({.kind = Event::Kind::STOP}); }

Copy::Status Copy::status() const
{
    const auto& m = *impl_;
    const SWMRPlace last = m.st().last_place();
    const auto role = m.st().copy_role();
    return {role == CopyRole::leads, role == CopyRole::follows, m.stopped, m.st().doubt(), last.term, last.number, m.st().shown_place().number, m.to->sick, m.to->is_damaged()};
}

Expected<uint64_t> Copy::compare(int64_t now)
{
    Database own = impl_->session.session();
    return DatabaseAccess::engine(own).st->compare_copies(now);
}

Expected<int64_t> Copy::compared_at() const
{
    Database own = impl_->session.session();
    return DatabaseAccess::engine(own).st->compared_at();
}

LogPlace Copy::place() const
{
    const auto& c = *impl_->to;
    LogPlace r{.confirmed = c.confirmed ? c.confirmed->load() : 0, .shown = c.place, .behind_ms = {}};
    if (const uint64_t fresh = c.fresh; fresh && c.proof) r.behind_ms = int64_t((std::max(c.proof->now(), fresh) - fresh) / 1'000'000);
    return r;
}

std::optional<int32_t> Copy::writer() const
{
    const void* const holder = impl_->st().writer_holder();
    if (!holder) return std::nullopt;
    for (const auto& s: DatabaseAccess::registry(impl_->session).live()) if (s.get() == holder) return s->pid.load();
    return std::nullopt;
}

std::vector<int32_t> Copy::listeners() const
{
    std::vector<int32_t> r;
    for (const auto& s: DatabaseAccess::registry(impl_->session).live()) {
        const std::lock_guard lk(s->mutex);
        if (!s->channels.empty()) r.push_back(s->pid);
    }
    return r;
}

}   // namespace memoria::sql
