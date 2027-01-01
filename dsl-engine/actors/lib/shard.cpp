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

#include <memoria/actors/shard.hpp>

#include "turn_log.hpp"

#include <memoria/machine/entry_bytes.hpp>
#include <memoria/replication/group.hpp>

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/entry_log/entry_log_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/circuit/packed.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/memoria.hpp>
#include <memoria/memoria_app_init.hpp>

#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <list>
#include <cinttypes>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <ranges>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace memoria::actors {

using circuit::PackReader;
using circuit::PackWriter;
using machine::entry_bytes;

namespace {

using Values = Multimap<UUID, UTinyInt>;
using Ctr = ICtrApi<Values, CoreApiProfile>;
using List = ICtrApi<EntryLog, CoreApiProfile>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Store = IOLTPStore<CoreApiProfile>;

// Raised by hand when the values are others: such a store is refused.
// Format 2 is read too: its rows end before `reached`, and its shard's own row before the time. Format 3 is 4 without callers, 4 is 5 without the list, and 5 is this one without rows in it.
constexpr uint64_t FORMAT = 6, FORMAT_OLDEST = 2;

// QUEUES: what goes out, what was refused, and what was put aside of the list.
enum Of: uint64_t { ACTORS, QUEUES, STATES, CONTAINERS, LIST = CONTAINERS };

// `side`: 0, 1, 2 and so on. Another server's state is made beside the one that is there, as the next one. The last one that has the shard's own row counts.
CtrID id_of(uint64_t which, uint64_t side)
{
    CtrID id(1, 0x4d41, 0x4143, side * CONTAINERS + which + 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}
// The list beside them. A shard of a former format has none till its first commit.
CtrID list_of(uint64_t side)
{
    CtrID id(1, 0x4d41, 0x4151, side + 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}
bool is_list(CtrID id)
{
    id.set_type(CtrID::Type::TYPE1);
    const uint64_t number = id.atom(3) & 0xffff'ffff;
    return number && id == list_of(number - 1);
}
std::optional<uint64_t> side_of(CtrID id)
{
    if (is_list(id)) {
        return (id.atom(3) & 0xffff'ffff) - 1;
    }
    id.set_type(CtrID::Type::TYPE1);
    const uint64_t number = id.atom(3) & 0xffff'ffff;
    const uint64_t side = number ? (number - 1) / CONTAINERS : 0;
    return number && id == id_of((number - 1) % CONTAINERS, side) ? std::optional(side) : std::nullopt;
}

// The numbers in a shard that are no actors: its two queues, itself, the types that it was told, whoever calls it by numbers, and what it took from other
// shards.
constexpr uint64_t OUT = 0, REFUSED = 1, SELF = 2, TOLD = 3, CALLERS = 4, LINKS = uint64_t{1} << SHARD_BITS, FIRST_ACTOR = 2 * LINKS;

// Of SELF, in another row: why the state is of no use.
constexpr uint64_t USELESS = 1;

// Actors' entries by a few each, so that one with many does not hold up the others.
constexpr size_t SLICE = 16;

// A turn of a shard with a log that took longer has an outcome in any case.
constexpr std::chrono::milliseconds LONG{100};
// Entries of the log that has() knows of, beside those that the store had.
constexpr size_t RAN = 1 << 16;

// A new log's file, at first.
constexpr uint64_t LOG_SIZE = 4 << 20;

// A record of the list has about so many bytes: whoever wants one entry reads no more.
constexpr size_t RECORD = 4096;

// What an entry of a queue is.
constexpr uint64_t FORMER = ~uint64_t{0};          // the place of the former types' row among those of TOLD
constexpr uint8_t TICK = 1, FAILED = 2, OPENED = 4, TYPE = 8;

// Who sent what goes out, if no actor did and the receiver is to be made: its type stands before the message.
constexpr uint64_t MAKER = 1;

void put_int(PackWriter& w, int64_t v) { w.number(uint64_t(v) << 1 ^ uint64_t(v >> 63)); }
int64_t get_int(PackReader& r)
{
    const uint64_t v = r.number();
    return int64_t(v >> 1 ^ (0 - (v & 1)));
}
void put_rest(PackWriter& w, std::span<const uint8_t> bytes) { w.out.insert(w.out.end(), bytes.begin(), bytes.end()); }

// The last bytes of a value: whatever its reader left.
std::span<const uint8_t> rest_of(PackReader& r, std::span<const uint8_t> all)
{
    const size_t n = r.left();
    return all.last(n);
}

std::unexpected<Error> damaged(std::string_view what, uint64_t n)
{
    return make_error(ErrorCode::CORRUPT_DATA, "the shard's {} {} cannot be read", what, n);
}

// What the store throws is an error, and so is the one that `fn` returns.
template <typename Fn>
Expected<void> caught(Fn&& fn)
{
    auto st = catch_as_error(fn);
    return st ? std::move(*st) : Expected<void>(std::unexpected(std::move(st.error())));
}

// An actor's row: its state in the store has the entries up to `done`, and the actor itself took those up to `reached`.
struct Row {
    std::string type;                   // and `time` and `seen`: of the state
    uint64_t done{}, said{};
    int64_t time{};                     // of the last entry done
    std::optional<int64_t> wake;        // and `asks`: of the actor. None while an entry of that time waits
    bool asks{};                        // Body::asks()
    uint64_t seen{};                    // the number of the last type told that it took or passed over
    uint64_t reached{};
    uint64_t place{};                   // among those that wait for their turn: lower ones first; 0: it does not
    uint64_t crosses{};                 // the last entry of a type that waits; 0: none
    uint64_t given{};                   // the number of the last type told for which it has an entry, or needs none
    std::string stuck;                  // why it takes nothing until the shard is opened again; `wake`, `asks` are what they were before
    bool old{};                         // of format 2: `wake` and `asks` are of the state, and `reached` is not known

    bool operator==(const Row&) const = default;

    Bytes bytes() const
    {
        PackWriter w;
        w.text(type);
        w.number(done);
        w.number(said);
        put_int(w, time);
        w.byte(uint8_t(wake.has_value() | asks << 1 | !stuck.empty() << 2));
        put_int(w, wake.value_or(0));
        w.number(seen);
        w.number(reached - done);
        w.number(place);
        w.number(crosses);
        w.number(given);
        if (!stuck.empty()) {
            w.text(stuck);
        }
        return std::move(w.out);
    }
    static Expected<Row> of(std::span<const uint8_t> bytes, uint64_t number)
    {
        PackReader r(bytes);
        Row row;
        row.type = r.text();
        row.done = r.number();
        row.said = r.number();
        row.time = get_int(r);
        const uint8_t flags = r.byte();
        const bool wakes = flags & 1;
        row.asks = flags & 2;
        const int64_t wake = get_int(r);
        if (wakes) {
            row.wake = wake;
        }
        row.seen = r.number();
        row.reached = row.done;
        row.given = row.seen;
        if (r.ok && !r.left()) {
            row.old = true;
        }
        else {
            row.reached += r.number();
            row.place = r.number();
            row.crosses = r.number();
            row.given = r.number();
            if (flags & 4) {
                row.stuck = r.text();
            }
        }
        if (!r.ok) {
            return damaged("row of the actor", number);
        }
        return row;
    }
};

// Whoever numbers its calls.
struct Caller {
    uint64_t last{}, has{};             // the last call done; up to here it has the answers
    int64_t time{};                     // of the last turn with one
    std::map<uint64_t, Bytes> answers;  // of those after `has`, that are not empty
    uint64_t over{};                    // up to here the turns have ended

    Bytes bytes() const
    {
        PackWriter w;
        w.number(last);
        w.number(has);
        put_int(w, time);
        w.number(answers.size());
        for (const auto& [number, a]: answers) {
            w.number(number);
            w.text({reinterpret_cast<const char*>(a.data()), a.size()});
        }
        return std::move(w.out);
    }
    static Expected<Caller> of(std::span<const uint8_t> bytes, uint64_t number)
    {
        PackReader r(bytes);
        Caller c;
        c.last = c.over = r.number();
        c.has = r.number();
        c.time = get_int(r);
        for (size_t n = r.count(); n && r.ok; n--) {
            const uint64_t of = r.number();
            const std::string_view a = r.text();
            c.answers.emplace(of, Bytes(a.begin(), a.end()));
        }
        return r.ok ? Expected<Caller>(std::move(c)) : damaged("row of the caller", number);
    }
};

struct Held {
    int64_t time;
    uint8_t is;
    Bytes bytes;
    bool stored;                        // it is in the store
    bool written;                       // and as it is here
    uint64_t at{};                      // its record of the list; 0: it is not in the store, or aside

    Bytes value() const
    {
        PackWriter w;
        w.byte(is);
        put_int(w, time);
        put_rest(w, bytes);
        return std::move(w.out);
    }
};

struct Live {
    uint64_t number;                    // in the shard
    Row row;                            // as in the store
    std::deque<Held> entries;           // those after row.done, one after another
    size_t took{};                      // so many of them were taken; a body that is made has them again before anything else
    uint64_t took_bytes{};
    uint64_t said{};                    // as row.said will be
    uint64_t behind{};                  // up to here entries were found in the store, or taken before one that failed
    size_t ticks{};                     // among those that wait
    size_t coming{};                    // sent, and not yet an entry
    std::unique_ptr<Body> body;
    std::string type;                   // the body's; row.type is that of the state in the store
    uint64_t seen{}, met{};             // of the types told: the last that an entry was made of or needed none; the last such entry taken
    bool crossed{}, went_over{};        // since the state was written: an entry of a type was taken; the body was made by it
    std::string stuck;
    std::string unread;                 // why look() could not load it; a turn tries for itself
    std::optional<int64_t> wake;        // as it is in Impl::wakes
    bool asks{};
    uint64_t place{};                   // as in the row
    bool is_new{}, touched{}, keeps{}, leaves{};
    uint64_t row_at{};                  // the record of the list that has `row`; 0: none has, the container of the rows does
    bool writes_row{};                  // the commit that is being made has a new one
    bool frees{};                       // its state is to be written, since its entries hold the list's beginning
    size_t weighs{};                    // of the body, as Impl::held has it
    std::chrono::steady_clock::time_point busy;    // when it last took something
    std::list<Live*>::iterator used;

    uint64_t last() const noexcept { return row.done + entries.size(); }
    uint64_t reached() const noexcept { return row.done + took; }
    bool waits() const noexcept { return took < entries.size(); }
};

UUID key(uint64_t hi, uint64_t lo) { return UUID::make(hi, lo); }

// A record of the list: entries, each with its actor and its number. With the number 0 it is something of the actor itself: nothing, if it went, and
// what was before is not of one that has its number later; its row after the byte ROW; or that byte ROW_ELSEWHERE: the container of the rows has a later one.
constexpr uint8_t ROW = 1, ROW_ELSEWHERE = 2;

void put_listed(PackWriter& w, uint64_t actor, uint64_t number, std::span<const uint8_t> value)
{
    w.number(actor);
    w.number(number);
    w.text({reinterpret_cast<const char*>(value.data()), value.size()});
}
// `fn` says whether to go on.
template <typename Fn>
Expected<void> each_listed(std::span<const uint8_t> record, uint64_t at, Fn&& fn)
{
    PackReader r(record);
    while (r.more()) {
        const uint64_t actor = r.number(), number = r.number();
        const std::string_view v = r.text();
        if (r.ok && !fn(actor, number, std::span(reinterpret_cast<const uint8_t*>(v.data()), v.size()))) {
            return {};
        }
    }
    return r.ok ? Expected<void>{} : damaged("record of the list", at);
}

// An actor's part of the states.
class ActorShelf final: public circuit::Shelf {
public:
    ActorShelf(Ctr& ctr, uint64_t actor): ctr_(ctr), written_(&ctr), actor_(actor) {}
    ActorShelf(const Ctr& ctr, uint64_t actor): ctr_(ctr), actor_(actor) {}

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        Expected<void> st{};
        Bytes buf;
        auto got = catch_as_error([&] {
            for (auto cur = ctr::lower_bound(ctr_, at(from)); cur && cur.key() < at(to); cur.advance()) {
                auto more = fn(int64_t(UUID(cur.key()).lo() ^ SIGN), entry_bytes(cur, buf));
                if (!more) {
                    st = std::unexpected(std::move(more.error()));
                }
                if (!more || !*more) {
                    return;
                }
            }
        });
        if (!got) {
            failed = to_string(got.error());
            return got;
        }
        return st;
    }
    std::string failed;                 // why the store could not be read
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override
    {
        if (!written_) {
            return make_error(ErrorCode::CONFLICT, "an actor's state is written where write() is called, and nowhere else");
        }
        return catch_as_error([&] { written_->upsert(at(number), Span<const uint8_t>(value.data(), value.size())); });
    }
    Expected<void> drop(int64_t from, int64_t to) override
    {
        if (!written_) {
            return make_error(ErrorCode::CONFLICT, "an actor's state is written where write() is called, and nowhere else");
        }
        return catch_as_error([&] { (void)written_->remove_all(at(from), at(to)); });
    }

private:
    static constexpr uint64_t SIGN = uint64_t{1} << 63;
    UUID at(int64_t number) const { return key(actor_, uint64_t(number) ^ SIGN); }

    const Ctr& ctr_;
    Ctr* written_{};
    uint64_t actor_;
};

}

struct Shard::Impl {
    Settings settings;
    Maker maker;
    SharedPtr<Store> store;
    Stats stats{};

    // The log, if it has one, and the calls since the last turn (docs/shard-log-design.md).
    std::unique_ptr<replication::Group> log;
    turn_log::Calls calls;
    bool called{}, said{};              // there are some that a turn has to be for; there are any but that it was opened
    std::string broken;
    std::string store_loss;     // of the store, when it was opened
    uint64_t tried{};                   // the last turn's entry
    uint64_t had{};                     // up to here the store had them at the open
    uint64_t last{};                    // that the log was known to have
    std::deque<uint64_t> ran;           // the turns after that
    // A turn is new; or it is one of the log's, and `outcome` is known; or it is the log's last one, and nobody knows.
    enum class Run { NEW, AGAIN, LAST } run{Run::NEW};
    turn_log::Outcome outcome;
    size_t met{};                       // so many of its steps, when it was known
    // Of several servers (docs/shard-copies-design.md): this one gives the group its turns. Alone it always does.
    bool leading{true};
    enum class Waits { NOTHING, ENTRY, OUTCOME } waits{Waits::NOTHING};         // the turn, for what to be confirmed
    replication::Group::Proposed waited{}, asked{};     // that entry; the last turn's
    bool logged_turn{}, slow{};         // the turn has an entry; it took long
    size_t turn_taken{};
    uint64_t made{};                    // a checksum of what the last one made, 0: not known
    uint64_t first_made{};              // the same of the one that runs again, where it ran first: the turn after it says so, if that one is there. Then a turn
                                        // that made something else is not stored, and the program that did it can be replaced
    uint64_t stored{};                  // the last entry that the store's last commit has
    uint64_t held_back{};               // the last one that was confirmed when a turn was left to wait for the entry after it
    turn_log::Head rules;               // of the turn that is done: the settings where it ran first
    uint64_t since_point{};             // bytes of the log
    std::chrono::steady_clock::time_point last_point{std::chrono::steady_clock::now()};
    std::unordered_set<uint64_t> were_stuck;    // while the shard is opened
    // Without a log: those whose state the store could not read, tried again
    // after a while as at an open. A disk's error may pass, and whoever waits
    // for the actor hears nothing. (With a log a stop is part of a turn, and
    // the same in every run of it.)
    struct Again {
        int64_t at, pause;
        bool operator==(const Again&) const = default;
    };
    static constexpr int64_t FIRST_PAUSE = 100, LONGEST_PAUSE = 60'000;
    std::map<uint64_t, Again> try_again;
    bool unreadable{};                          // why load() failed: the store

    void note(const turn_log::Call& call, bool turn = true)
    {
        called = called || turn;
        said = true;
        if (log && run == Run::NEW) {
            calls.add(call);
        }
    }

    std::unordered_map<uint64_t, std::unique_ptr<Live>> live;
    std::list<Live*> used;              // the longest idle first
    size_t held{};                      // all that their bodies weigh
    std::vector<Live*> touched;         // to be looked at by the commit
    std::deque<uint64_t> ready;         // with entries that wait
    std::unordered_set<uint64_t> is_ready;
    uint64_t places{};                  // the last one given to an actor that waits
    std::set<std::pair<int64_t, uint64_t>> wakes;
    std::set<uint64_t> gone;            // unmade since the last commit
    std::vector<uint64_t> opening;      // they are to hear that the shard was opened

    // The types that actors are to take, in the order in which they were told. Once every actor has had them the last of each kind stays.
    struct Told {
        uint64_t number;
        std::string type;
    };
    std::map<std::string, std::vector<Told>, std::less<>> told;    // by kinds
    std::map<std::string, uint64_t, std::less<>> types;            // the actors', and how many have each
    std::set<std::string, std::less<>> former;                     // that some had, or were told, before the last of their kind
    std::map<uint64_t, uint64_t> crossing;                         // actors with an entry of a type to take, and its number
    std::vector<Told> new_told;                                    // by this turn
    std::vector<uint64_t> old_told;                                // likewise, not needed any more
    uint64_t last_told{}, walked{};                                // all actors have had those up to `walked`
    std::pair<uint64_t, std::optional<uint64_t>> walk_written;     // `walked` and `walk`, as in the store
    bool new_former{};
    std::optional<uint64_t> walk;                                  // the next actor to be given what it has not had

    struct Coming {
        uint64_t actor;
        Bytes bytes;
    };
    std::vector<Coming> coming;
    std::map<uint64_t, uint64_t> links, links_now;     // by shard: the last number taken; what this turn adds
    uint64_t last_actor{}, actors_written{};
    std::map<uint64_t, Caller> callers;                 // with what this turn adds
    std::set<uint64_t> callers_now, callers_gone;       // changed by it; forgotten by it

    // The shard's two queues.
    struct Own {
        uint64_t done{}, last{};        // as in the store
        uint64_t take{};                // up to here it may go
        std::vector<Bytes> add;

        uint64_t put(Bytes value)
        {
            add.push_back(std::move(value));
            return last + add.size();
        }
    };
    Own out, bad;
    int64_t time{std::numeric_limits<int64_t>::min()};

    // The last commit, from the first that reads it till the next one is made.
    struct Last {
        decltype(std::declval<Store&>().open()) snapshot;
        decltype(find<Values>(std::declval<const decltype(snapshot)&>(), CtrID())) ctrs[CONTAINERS];
        decltype(find<EntryLog>(std::declval<const decltype(snapshot)&>(), CtrID())) list;
        uint64_t side;

        Last(Store& store, uint64_t its_side): snapshot(store.open()), side(its_side)
        {
            for (uint64_t i = 0; i < CONTAINERS; i++) {
                ctrs[i] = find<Values>(snapshot, id_of(i, side));
            }
        }
    };
    std::unique_ptr<Last> last_commit;

    // ---- The list of the actors' entries

    struct Record {
        uint64_t bytes;
        uint32_t needed;                // entries that no state has yet, and that are not aside; and the last rows of actors
    };
    struct Place {
        uint64_t number, at;            // the entry of the actor; its record
    };
    std::deque<Record> records;
    uint64_t first_record{1}, list_bytes{};
    // What the list has of an actor that is not in memory. Of the others Held::at and Live::row_at say it.
    struct Away {
        std::vector<Place> entries;
        Bytes row;
        uint64_t row_at{};              // 0: the container of the rows has it

        bool empty() const noexcept { return entries.empty() && !row_at; }
    };
    std::unordered_map<uint64_t, Away> listed;
    std::optional<LogTable> table;      // of the last commit
    bool has_list{};
    bool list_known{};                  // the three above are those of the last commit

    // What the next commit changes.
    struct Aside {
        uint64_t actor, number, at;     // the number 0: the actor's row
        Live* live;                     // none: it is not in memory
        Bytes value;
    };
    struct ListChange {
        std::vector<Aside> aside;
        std::vector<std::pair<UUID, Bytes>> into_tree;
        std::vector<Bytes> added;
        std::vector<uint32_t> needed;   // of each that is added
        std::vector<std::pair<Held*, uint64_t>> places;
        std::vector<std::pair<UUID, Bytes>> rows_into_tree;
        std::vector<std::pair<Live*, uint64_t>> row_places;
        size_t drop{};                  // records, from the first on
        std::optional<LogTable> table;
    };
    ListChange list_change;

    // The records from `from` on, while `fn` says true.
    Expected<void> read_list(uint64_t from, const std::function<Expected<bool>(uint64_t at, std::span<const uint8_t>)>& fn)
    {
        LOGOS_TRY_VOID(read(ACTORS));
        Expected<void> st{};
        auto got = caught([&]() -> Expected<void> {
            LOGOS_TRY(const List* const list, this->list(*last_commit));
            return list->read(from, [&](const LogEntry& e, std::span<const uint8_t> bytes) {
                auto more = fn(e.index, bytes);
                if (!more) {
                    st = std::unexpected(std::move(more.error()));
                }
                return more && *more;
            });
        });
        if (got && st) {
            return {};
        }
        Error e = got ? std::move(st.error()) : std::move(got.error());
        spoil(e);
        return std::unexpected(std::move(e));
    }
    Expected<const List*> list(Last& last)
    {
        if (!last.list) {
            last.list = find<EntryLog>(last.snapshot, list_of(last.side));
            if (table && &last == last_commit.get()) {
                LOGOS_TRY_VOID(last.list->use_table(*table));
            }
        }
        return &*last.list;
    }

    // Where the entries of an actor are that leaves the memory.
    void remember(const Live& a)
    {
        Away* to = nullptr;
        const auto its = [&]() -> Away& { return *(to = to ? to : &listed[a.number]); };
        if (a.row_at) {
            its().row = a.row.bytes();
            its().row_at = a.row_at;
        }
        for (size_t i = 0; i < a.entries.size(); i++) {
            if (a.entries[i].at) {
                its().entries.push_back({a.row.done + i + 1, a.entries[i].at});
            }
        }
    }

    // The rows of the last commit from that actor on, in the order of their numbers, while `fn` says true.
    Expected<void> each_row(uint64_t from, const std::function<Expected<bool>(uint64_t, const Row&)>& fn)
    {
        std::vector<uint64_t> in_list;
        for (const auto& [n, a]: live) {
            if (a->row_at && n >= from) {
                in_list.push_back(n);
            }
        }
        for (const auto& [n, a]: listed) {
            if (a.row_at && n >= from) {
                in_list.push_back(n);
            }
        }
        std::ranges::sort(in_list);
        size_t i = 0;
        const auto next = [&]() -> Expected<bool> {
            const uint64_t n = in_list[i++];
            if (const auto it = live.find(n); it != live.end()) {
                return fn(n, it->second->row);
            }
            LOGOS_TRY(const Row row, Row::of(listed.at(n).row, n));
            return fn(n, row);
        };
        LOGOS_TRY(const Ctr* const rows, read(ACTORS));
        Bytes buf;
        bool more = true;
        LOGOS_TRY_VOID(caught([&]() -> Expected<void> {
            for (auto cur = ctr::lower_bound(*rows, key(std::max(from, FIRST_ACTOR), 0)); more && cur; cur.advance()) {
                const uint64_t n = UUID(cur.key()).hi();
                while (more && i < in_list.size() && in_list[i] < n) {
                    LOGOS_TRY(more, next());
                }
                if (!more) {
                    break;
                }
                if (i < in_list.size() && in_list[i] == n) {        // that one is later
                    LOGOS_TRY(more, next());
                }
                else {
                    LOGOS_TRY(const Row row, Row::of(entry_bytes(cur, buf), n));
                    LOGOS_TRY(more, fn(n, row));
                }
            }
            return {};
        }));
        while (more && i < in_list.size()) {
            LOGOS_TRY(more, next());
        }
        return {};
    }

    using Places = std::unordered_map<uint64_t, std::vector<Place>>;
    // The whole list, once after an open: where each actor's entries are. The rows are in `listed` then.
    Expected<Places> find_places()
    {
        Places found;
        records.clear();
        listed.clear();
        list_bytes = 0;
        first_record = 1;
        table.reset();
        list_change = {};
        if (has_list) {
            LOGOS_TRY_VOID(read(ACTORS));
            LOGOS_TRY_VOID(caught([&]() -> Expected<void> {
                LOGOS_TRY(const List* const list, this->list(*last_commit));
                LOGOS_TRY(first_record, list->begin());
                LOGOS_TRY(table, list->table());
                return {};
            }));
            LOGOS_TRY_VOID(read_list(first_record, [&](uint64_t at, std::span<const uint8_t> bytes) -> Expected<bool> {
                records.push_back({bytes.size(), 0});
                list_bytes += bytes.size();
                LOGOS_TRY_VOID(each_listed(bytes, at, [&](uint64_t actor, uint64_t number, std::span<const uint8_t> v) {
                    if (number) {
                        found[actor].push_back({number, at});
                    }
                    else if (v.empty()) {
                        found.erase(actor);
                        listed.erase(actor);
                    }
                    else if (v[0] == ROW) {
                        Away& a = listed[actor];
                        a.row.assign(v.begin() + 1, v.end());
                        a.row_at = at;
                    }
                    else {
                        listed.erase(actor);
                    }
                    return true;
                }));
                return true;
            }));
        }
        for (const auto& [n, a]: listed) {
            record(a.row_at).needed++;
        }
        return found;
    }
    // Of these its state lacks those after `done`. An entry that failed after it was written is there twice, and the later one counts.
    void need(uint64_t actor, std::vector<Place>& places, uint64_t done)
    {
        std::erase_if(places, [&](const Place& p) { return p.number <= done; });
        std::ranges::stable_sort(places, {}, &Place::number);
        size_t n = 0;
        for (size_t i = 0; i < places.size(); i++) {
            if (i + 1 == places.size() || places[i + 1].number != places[i].number) {
                places[n++] = places[i];
            }
        }
        places.resize(n);
        for (const Place& p: places) {
            record(p.at).needed++;
        }
        if (n) {
            listed[actor].entries = std::move(places);
        }
    }
    Record& record(uint64_t at) { return records[at - first_record]; }

    // The entries of an actor that is not in memory, as the list has them.
    Expected<std::vector<std::pair<uint64_t, Held>>> from_list(uint64_t actor, std::vector<Place> places)
    {
        std::vector<std::pair<uint64_t, Held>> found;
        std::ranges::sort(places, {}, &Place::at);
        for (size_t i = 0; i < places.size();) {
            const uint64_t at = places[i].at;
            Expected<void> st{};
            LOGOS_TRY_VOID(read_list(at, [&](uint64_t, std::span<const uint8_t> bytes) -> Expected<bool> {
                LOGOS_TRY_VOID(each_listed(bytes, at, [&](uint64_t a, uint64_t number, std::span<const uint8_t> v) {
                    if (a == actor && std::ranges::any_of(places.begin() + ptrdiff_t(i), places.end(), [&](const Place& p) { return p.at == at && p.number == number; })) {
                        auto e = entry_of(v, at, actor);
                        if (!e) {
                            st = std::unexpected(std::move(e.error()));
                            return false;
                        }
                        found.emplace_back(number, std::move(*e));
                    }
                    return true;
                }));
                return false;
            }));
            LOGOS_TRY_VOID(std::move(st));
            while (i < places.size() && places[i].at == at) {
                i++;
            }
            if (found.size() != i) {
                return damaged("queue of the actor", actor);
            }
        }
        return found;
    }
    static Expected<Held> entry_of(std::span<const uint8_t> v, uint64_t at, uint64_t actor)
    {
        PackReader r(v);
        const uint8_t is = r.byte();
        const int64_t time = get_int(r);
        if (!r.ok) {
            return damaged("queue of the actor", actor);
        }
        const auto bytes = rest_of(r, v);
        return Held{time, is, Bytes(bytes.begin(), bytes.end()), true, true, at};
    }

    // The list can lose its beginning only. If it is too long, whoever has something there writes its state, if that has it. What no state can have,
    // since it was not taken or the actor is not in memory, is put aside.
    //
    // A turn does no more of this than twice what it writes, so none stands still, and the list gets shorter. Many states are more than that: some of
    // them, and the list may grow by a half. After that the others' entries go aside too.
    Expected<void> shorten()
    {
        list_change = {};
        if (list_bytes <= settings.queue_bytes) {
            return {};
        }
        uint64_t fresh = 0, entries = 0;
        for (const Live* const a: touched) {
            fresh += a->type.size() + 48;                   // its row
            for (const Held& e: a->entries) {
                if (!e.written) {
                    fresh += e.bytes.size() + 16;
                    entries++;
                }
            }
        }
        if (!fresh) {
            return {};
        }
        const bool far = list_bytes > settings.queue_bytes + settings.queue_bytes / 2;
        uint64_t most = 2 * fresh + 2 * RECORD, states = entries / 16 + 16, left = list_bytes;
        size_t i = 0;
        const auto pass = [&] {
            while (i < records.size() && !records[i].needed) {
                left -= records[i++].bytes;
            }
            return i < records.size() && left > settings.queue_bytes && most > 0;
        };
        if (!pass()) {
            return {};
        }
        return read_list(first_record + i, [&](uint64_t at, std::span<const uint8_t> bytes) -> Expected<bool> {
            if (at != first_record + i) {
                return true;                                // nobody needs it
            }
            std::vector<Aside> aside;
            bool stop = false;
            LOGOS_TRY_VOID(each_listed(bytes, at, [&](uint64_t n, uint64_t number, std::span<const uint8_t> v) {
                if (gone.contains(n)) {
                    return true;
                }
                const auto it = live.find(n);
                const auto its = it == live.end() ? listed.find(n) : listed.end();
                if (!number) {
                    if (it != live.end() ? it->second->row_at == at : its != listed.end() && its->second.row_at == at) {
                        aside.push_back({n, 0, at, it != live.end() ? it->second.get() : nullptr, {}});
                    }
                    return true;
                }
                if (it != live.end()) {
                    Live& a = *it->second;
                    const uint64_t k = number - a.row.done - 1;
                    if (number <= a.row.done || k >= a.entries.size() || a.entries[k].at != at || !a.entries[k].written) {
                        return true;                        // a state has it, or a later record has it or will
                    }
                    if (k < a.took && a.body) {
                        if (!a.frees && states) {
                            states--;
                            a.frees = true;
                            touch(a);
                        }
                        if (a.frees) {
                            return true;
                        }
                        if (!far) {
                            stop = true;
                            return false;
                        }
                    }
                    aside.push_back({n, number, at, &a, Bytes(v.begin(), v.end())});
                }
                else if (its != listed.end() && std::ranges::any_of(its->second.entries, [&](const Place& p) { return p.at == at && p.number == number; })) {
                    aside.push_back({n, number, at, nullptr, Bytes(v.begin(), v.end())});
                }
                return true;
            }));
            if (stop) {
                return false;                               // the record stays, and so nothing of it may be aside
            }
            std::ranges::move(aside, std::back_inserter(list_change.aside));
            most -= std::min(most, bytes.size());
            left -= bytes.size();
            i++;
            return pass();
        });
    }

    // Law AQ2: each entry that no state has is in the list or aside, once, and the memory says which.
    Expected<void> check_list()
    {
        const auto wrong = [&](std::string_view what, uint64_t n) { return make_error(ErrorCode::CORRUPT_DATA, "the shard's list: {} {}", what, n); };
        if (!list_known) {
            return wrong("it is not known, the first record", first_record);
        }
        Places found;
        std::map<uint64_t, std::pair<Bytes, uint64_t>> rows_there;
        uint64_t n = 0, bytes_there = 0;
        if (has_list) {
            LOGOS_TRY_VOID(read_list(first_record, [&](uint64_t at, std::span<const uint8_t> bytes) -> Expected<bool> {
                if (at != first_record + n || n == records.size() || records[n].bytes != bytes.size()) {
                    return wrong("not in memory is the record", at);
                }
                n++;
                bytes_there += bytes.size();
                LOGOS_TRY_VOID(each_listed(bytes, at, [&](uint64_t actor, uint64_t number, std::span<const uint8_t> v) {
                    if (number) {
                        found[actor].push_back({number, at});
                    }
                    else if (v.empty()) {
                        found.erase(actor);
                        rows_there.erase(actor);
                    }
                    else if (v[0] == ROW) {
                        rows_there[actor] = {Bytes(v.begin() + 1, v.end()), at};
                    }
                    else {
                        rows_there.erase(actor);
                    }
                    return true;
                }));
                return true;
            }));
        }
        if (n != records.size() || bytes_there != list_bytes) {
            return wrong("the records are", n);
        }
        std::vector<uint32_t> needed(records.size());
        LOGOS_TRY(const Ctr* const rows, read(ACTORS));
        LOGOS_TRY(const Ctr* const queues, read(QUEUES));
        return caught([&]() -> Expected<void> {
            Bytes buf;
            uint64_t in_tree = 0;
            for (auto cur = ctr::lower_bound(*rows, key(FIRST_ACTOR, 0)); cur; cur.advance()) {
                const auto bytes = entry_bytes(cur, buf);
                rows_there.try_emplace(UUID(cur.key()).hi(), Bytes(bytes.begin(), bytes.end()), 0);
            }
            for (const auto& [actor, row_there]: rows_there) {
                LOGOS_TRY(const Row row, Row::of(row_there.first, actor));
                const uint64_t row_at = row_there.second;
                if (row_at) {
                    needed[row_at - first_record]++;
                }
                std::map<uint64_t, uint64_t> there;
                for (const Place& p: found[actor]) {
                    if (p.number > row.done) {
                        there[p.number] = p.at;
                    }
                }
                for (auto q = ctr::lower_bound(*queues, key(actor, 0)); q && UUID(q.key()).hi() == actor; q.advance()) {
                    if (!there.emplace(UUID(q.key()).lo(), 0).second) {
                        return wrong("in both places is an entry of the actor", actor);
                    }
                    in_tree++;
                }
                uint64_t last = row.done;
                for (const auto& [number, at]: there) {
                    if (number != ++last) {
                        return wrong("an entry is missing of the actor", actor);
                    }
                    if (at) {
                        needed[at - first_record]++;
                    }
                }
                if (const auto it = live.find(actor); it != live.end()) {
                    if (it->second->row_at != row_at || it->second->row != row) {
                        return wrong("the memory has another row of the actor", actor);
                    }
                    for (size_t i = 0; i < it->second->entries.size(); i++) {
                        const Held& e = it->second->entries[i];
                        if (e.stored && (!there.contains(row.done + i + 1) || there.at(row.done + i + 1) != e.at)) {
                            return wrong("the memory has another place for an entry of the actor", actor);
                        }
                    }
                }
                else {
                    const auto away = listed.find(actor);
                    const size_t n_listed = size_t(std::ranges::count_if(there, [](const auto& x) { return x.second != 0; }));
                    if ((away == listed.end() ? 0 : away->second.row_at) != row_at || (row_at && away->second.row != row_there.first)) {
                        return wrong("the memory has another row of the actor, which is not loaded,", actor);
                    }
                    if ((away == listed.end() ? 0 : away->second.entries.size()) != n_listed) {
                        return wrong("the memory has another number of entries of the actor", actor);
                    }
                }
            }
            uint64_t all = 0;
            for (auto q = ctr::lower_bound(*queues, key(FIRST_ACTOR, 0)); q; q.advance()) {
                all++;
            }
            if (all != in_tree) {
                return wrong("entries of actors that are gone", all - in_tree);
            }
            for (size_t i = 0; i < needed.size(); i++) {
                if (needed[i] != records[i].needed) {
                    return wrong("another number of entries is needed in the record", first_record + i);
                }
            }
            return {};
        });
    }

    // Whose row goes into the container of the rows: an actor's that leaves the memory, so that only those are in the list and in memory for it that
    // were in memory at the last commit. And all rows of a shard with a log: the container is written at points only, and has one row for an actor then,
    // where the list would have all that were in between.
    bool row_aside(const Live& a, bool all) const noexcept { return all || a.leaves || log || !settings.queue_bytes; }

    // What the commit does to the list, when it is known whose states it has. From here on the list in memory is that after the commit.
    void plan_list(bool all, const std::vector<std::pair<Live*, Row>>& rows)
    {
        ListChange& c = list_change;
        list_known = false;
        PackWriter w, marks;                                // `marks`: what was before is no more
        uint32_t needed = 0;
        const uint64_t next = first_record + records.size();
        const auto flush = [&] {
            if (!w.out.empty()) {
                c.added.push_back(std::exchange(w.out, {}));
                c.needed.push_back(std::exchange(needed, 0));
            }
        };
        for (const uint64_t n: gone) {
            if (const auto it = listed.find(n); it != listed.end()) {
                for (const Place& p: it->second.entries) {
                    record(p.at).needed--;
                }
                if (it->second.row_at) {
                    record(it->second.row_at).needed--;
                }
                listed.erase(it);
            }
            put_listed(marks, n, 0, {});
        }
        for (const auto& [a, row]: rows) {
            a->writes_row = true;
            if (a->row_at) {
                record(a->row_at).needed--;
            }
            if (row_aside(*a, all)) {
                if (a->row_at) {
                    put_listed(marks, a->number, 0, std::span(&ROW_ELSEWHERE, 1));
                }
                c.rows_into_tree.emplace_back(key(a->number, 0), row.bytes());
                c.row_places.emplace_back(a, 0);
            }
            else {
                Bytes v = row.bytes();
                v.insert(v.begin(), ROW);
                put_listed(w, a->number, 0, v);
                needed++;
                c.row_places.emplace_back(a, next + c.added.size());
            }
            if (w.out.size() >= RECORD) {
                flush();
            }
        }
        for (Live* const a: touched) {
            const size_t covered = a->keeps ? a->took : 0;
            for (size_t i = 0; i < a->entries.size(); i++) {
                Held& e = a->entries[i];
                if (e.at && (i < covered || !e.written)) {
                    record(e.at).needed--;
                }
                if (i < covered || e.written) {
                    continue;
                }
                const uint64_t number = a->row.done + i + 1;
                // One that failed after it was written goes where it was, so that it is never in both places.
                if (e.stored ? !e.at : !settings.queue_bytes) {
                    c.into_tree.emplace_back(key(a->number, number), e.value());
                    continue;
                }
                put_listed(w, a->number, number, e.value());
                needed++;
                c.places.emplace_back(&e, next + c.added.size());
                if (w.out.size() >= RECORD) {
                    flush();
                }
            }
        }
        flush();
        for (Aside& x: c.aside) {
            if (!x.number) {
                if (x.live && x.live->writes_row) {
                    continue;
                }
                record(x.at).needed--;
                stats.aside++;
                if (x.live) {
                    c.rows_into_tree.emplace_back(key(x.actor, 0), x.live->row.bytes());
                    c.row_places.emplace_back(x.live, 0);
                }
                else {
                    const auto it = listed.find(x.actor);
                    c.rows_into_tree.emplace_back(key(x.actor, 0), std::exchange(it->second.row, {}));
                    it->second.row_at = 0;
                    if (it->second.empty()) {
                        listed.erase(it);
                    }
                }
                continue;
            }
            if (x.live && x.live->keeps && x.number <= x.live->reached()) {
                continue;                                   // its state is written all the same
            }
            record(x.at).needed--;
            c.into_tree.emplace_back(key(x.actor, x.number), std::move(x.value));
            stats.aside++;
            if (x.live) {
                c.places.emplace_back(&x.live->entries[x.number - x.live->row.done - 1], 0);
            }
            else {
                const auto it = listed.find(x.actor);
                std::erase_if(it->second.entries, [&](const Place& p) { return p.number == x.number; });
                if (it->second.empty()) {
                    listed.erase(it);
                }
            }
        }
        // To let the beginning go is a block of the list too, unless there is one in any case.
        if (!c.added.empty() || !c.aside.empty() || !marks.out.empty() || all) {
            while (c.drop < records.size() && !records[c.drop].needed) {
                c.drop++;
            }
        }
        if (!marks.out.empty() && c.drop < records.size()) {
            c.added.push_back(std::move(marks.out));
            c.needed.push_back(0);
        }
    }
    Expected<void> write_list(auto& txn)
    {
        ListChange& c = list_change;
        if (c.added.empty() && !c.drop) {
            return {};
        }
        const auto list = has_list ? find<EntryLog>(txn, list_of(side)) : create<EntryLog>(txn, EntryLog(), list_of(side));
        if (table) {
            LOGOS_TRY_VOID(list->use_table(*table));
        }
        if (!c.added.empty()) {
            std::vector<LogRecord> all;
            for (const Bytes& v: c.added) {
                all.push_back({.data = v});
            }
            LOGOS_TRY(const uint64_t at, list->append(all));
            if (at != first_record + records.size()) {
                return damaged("list, the record", at);
            }
        }
        if (c.drop) {
            LOGOS_TRY_VOID(list->drop_before(first_record + c.drop));
        }
        LOGOS_TRY(c.table, list->table());
        return {};
    }
    // The commit was made.
    void settle_list()
    {
        ListChange& c = list_change;
        for (const auto& [e, at]: c.places) {
            e->at = at;
        }
        for (const auto& [a, at]: c.row_places) {
            a->row_at = at;
        }
        for (; c.drop; c.drop--) {
            list_bytes -= records.front().bytes;
            records.pop_front();
            first_record++;
        }
        for (size_t i = 0; i < c.added.size(); i++) {
            records.push_back({c.added[i].size(), c.needed[i]});
            list_bytes += c.added[i].size();
        }
        if (c.table) {
            table = std::move(c.table);
            has_list = true;
        }
        list_change = {};
        list_known = true;
    }

    uint64_t side{}, last_side{};       // id_of(); the last one that there is
    std::string spoiled;                // of several servers: why a row could not be read here; the next tick says that the state is of no use
    std::string useless;                // why; then all that is not of `states` is as it was, and nobody uses it

    ~Impl() noexcept
    {
        if (settings.together) {
            settings.together->bytes.fetch_sub(held, std::memory_order_relaxed);
        }
        live.clear();
        last_commit.reset();
        if (store) {
            (void)catch_as_error([&] { store->close(); });
        }
    }

    // A transaction of the store. What it throws, a block that can't be read, is an error here.
    template <typename Fn>
    Expected<void> change(Fn&& fn)
    {
        try {
            return store->write(std::forward<Fn>(fn));
        }
        catch (...) {
            return std::unexpected(error_from_exception(std::current_exception()));
        }
    }

    Expected<const Ctr*> read(Of which)
    {
        if (!last_commit) {
            LOGOS_TRY(last_commit, catch_as_error([&] { return std::make_unique<Last>(*store, side); }));
        }
        return &*last_commit->ctrs[which];
    }

    // The entries with keys (hi, from) to (hi, end), while `fn` says true.
    Expected<void> each(Of which, uint64_t hi, uint64_t from, const std::function<Expected<bool>(uint64_t, std::span<const uint8_t>)>& fn)
    {
        Expected<void> st{};
        Bytes buf;
        LOGOS_TRY(const Ctr* const ctr, read(which));
        auto got = catch_as_error([&] {
            for (auto cur = ctr::lower_bound(*ctr, key(hi, from)); cur; cur.advance()) {
                const UUID k = cur.key();
                if (k.hi() != hi) {
                    return;
                }
                auto more = fn(k.lo(), entry_bytes(cur, buf));
                if (!more) {
                    st = std::unexpected(std::move(more.error()));
                }
                if (!more || !*more) {
                    return;
                }
            }
        });
        if (!got) {
            spoil(got.error());
            return got;
        }
        if (!st && error_code(st.error()) == ErrorCode::CORRUPT_DATA) {
            spoil(st.error());
        }
        return st;
    }
    void spoil(const Error& e)
    {
        if (log && !log->only_voter()) {        // the others can read it
            spoiled = to_string(e);
        }
    }
    // Whoever asked for something that this server alone can't read is to ask again, and another one leads then.
    template <typename T>
    Expected<T> or_elsewhere(Expected<T> v)
    {
        if (!v && !spoiled.empty()) {
            return make_error(ErrorCode::REFUSED, "the shard {} cannot be read on this server: {}", settings.index, spoiled);
        }
        return v;
    }
    Expected<Live*> asked_for(uint64_t actor)
    {
        if (!log) {
            LOGOS_TRY_VOID(sound());
        }
        return shard_of(actor) == settings.index ? or_elsewhere(this->actor(number_of(actor))) : Expected<Live*>(nullptr);
    }

    // ---- What the store has, at an open and after a turn that failed

    // `opened`: actors hear of it, and those that were stuck are tried once more. Not so before the turns of the log were run.
    Expected<void> start(bool opened)
    {
        for (const auto& [n, a]: live) {
            if (list_known) {
                remember(*a);
            }
            if (a->body) {
                a->body->done(false);
            }
        }
        live.clear();
        used.clear();
        touched.clear();
        ready.clear();
        is_ready.clear();
        wakes.clear();
        gone.clear();
        opening.clear();
        told.clear();
        types.clear();
        crossing.clear();
        were_stuck.clear();
        try_again.clear();
        new_told.clear();
        old_told.clear();
        former.clear();
        new_former = false;
        last_told = walked = places = 0;
        walk.reset();
        time = std::numeric_limits<int64_t>::min();
        coming.clear();
        links.clear();
        links_now.clear();
        callers.clear();
        callers_now.clear();
        callers_gone.clear();
        for (Own* const q: {&out, &bad}) {
            q->add.clear();
            q->done = q->last = 0;
        }
        last_commit.reset();

        uint64_t format = 0, forget = 0;
        LOGOS_TRY_VOID(each(ACTORS, SELF, 0, [&](uint64_t, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            format = r.number();
            last_actor = r.number();
            if (format > FORMAT_OLDEST && format <= FORMAT) {
                time = int64_t(r.fixed());
                places = r.number();
                forget = r.number();
            }
            LOGOS_TRY(const auto of_log, log_state(v, settings.index));
            made = of_log ? of_log->sum : 0;
            return r.ok ? Expected<bool>(false) : damaged("own row", settings.index);
        }));
        if (format < FORMAT_OLDEST || format > FORMAT) {
            return make_error(ErrorCode::UNSUPPORTED, "the shard was written in format {}, and this version of the program knows {}", format, FORMAT);
        }
        actors_written = last_actor;
        list_change = {};
        const bool finds = !list_known;
        Places found;
        if (finds) {
            LOGOS_TRY(found, find_places());
        }
        LOGOS_TRY(const Ctr* const rows, read(ACTORS));
        LOGOS_TRY(const Ctr* const queues, read(QUEUES));
        Expected<void> st{};
        Bytes buf;
        std::vector<std::pair<uint64_t, uint64_t>> places_of;           // and whose
        std::unordered_set<uint64_t> old;
        LOGOS_TRY_VOID(catch_as_error([&] {
            for (auto cur = ctr::lower_bound(*rows, key(0, 0)); cur; cur.advance()) {
                const uint64_t n = UUID(cur.key()).hi();
                const auto bytes = entry_bytes(cur, buf);
                PackReader r(bytes);
                if (n == OUT || n == REFUSED) {
                    Own& q = n == OUT ? out : bad;
                    q.done = r.number();
                    q.last = std::max(q.last, q.done);
                }
                else if (n == TOLD) {
                    const uint64_t number = UUID(cur.key()).lo();
                    if (number == FORMER) {
                        while (r.more()) {
                            former.emplace(r.text());
                        }
                    }
                    else if (number) {
                        std::string type(r.text());
                        last_told = number;
                        told[std::string(kind_of(type))].push_back({number, std::move(type)});
                    }
                    else {
                        walked = r.number();
                        if (r.left()) {
                            if (const uint64_t next = r.number()) {
                                walk = next;
                            }
                        }
                        walk_written = {walked, walk};
                    }
                }
                else if (n == CALLERS) {
                    const uint64_t number = UUID(cur.key()).lo();
                    auto c = Caller::of(bytes, number);
                    if (!c) {
                        st = std::unexpected(std::move(c.error()));
                        return;
                    }
                    callers.emplace(number, std::move(*c));
                    continue;
                }
                else if (n >= LINKS && n < FIRST_ACTOR) {
                    links[n - LINKS] = r.number();
                }
                else if (n >= FIRST_ACTOR) {
                    break;
                }
                if (!r.ok) {
                    st = damaged("row", n);
                    return;
                }
            }
            st = each_row(FIRST_ACTOR, [&](uint64_t n, const Row& row) -> Expected<bool> {
                if (const auto it = found.find(n); it != found.end()) {
                    need(n, it->second, row.done);
                }
                types[row.type]++;
                if (!row.stuck.empty()) {
                    if (!opened) {
                        return true;
                    }
                    were_stuck.insert(n);
                }
                if (row.wake) {
                    wakes.emplace(*row.wake, n);
                }
                if (row.asks && opened) {
                    opening.push_back(n);
                }
                if (row.place) {
                    places_of.emplace_back(row.place, n);
                }
                if (row.crosses) {
                    crossing[n] = row.crosses;
                }
                if (row.old) {
                    old.insert(n);
                }
                return true;
            });
            if (!st) {
                return;
            }
            for (Own* const q: {&out, &bad}) {
                const uint64_t n = q == &out ? OUT : REFUSED;
                auto next = ctr::lower_bound(*queues, key(n + 1, 0)).position();
                if (next > 0) {
                    const UUID k = ctr::cursor(*queues, next - 1).key();
                    q->last = k.hi() == n ? k.lo() : q->done;
                }
                else {
                    q->last = q->done;
                }
            }
            bad.take = std::max(bad.take, forget);
            if (last_told > walked && !walk) {
                walk = FIRST_ACTOR;
            }
            std::ranges::sort(places_of);
            for (const auto& [place, n]: places_of) {
                ready.push_back(n);
                is_ready.insert(n);
            }
            // Of those of format 2 it is not known which wait: one look for each actor with entries, however many it has.
            if (!old.empty()) {
                for (auto cur = ctr::lower_bound(*queues, key(FIRST_ACTOR, 0)); cur;) {
                    const uint64_t n = UUID(cur.key()).hi();
                    if (old.contains(n)) {
                        ready.push_back(n);
                        is_ready.insert(n);
                    }
                    cur = ctr::lower_bound(*queues, key(n + 1, 0));
                }
            }
        }));
        LOGOS_TRY_VOID(std::move(st));
        list_known = true;
        // Their rows are to say that they go on, also if no turn comes to them soon.
        for (const uint64_t n: std::vector(were_stuck.begin(), were_stuck.end())) {
            LOGOS_TRY(Live* const a, actor(n));
            if (a) {
                touch(*a);
            }
        }
        were_stuck.clear();
        return {};
    }

    Expected<void> sound() const
    {
        return broken.empty() ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "the shard has to be opened again after an error: {}", broken);
    }
    // It may be given something.
    Expected<void> whole() const
    {
        LOGOS_TRY_VOID(sound());
        if (!leading) {
            return make_error(ErrorCode::REFUSED, "this server does not lead the shard {}, {} does", settings.index, log->leader());
        }
        if (waits != Waits::NOTHING) {
            return make_error(ErrorCode::CONFLICT, "a turn of the shard {} is not confirmed yet", settings.index);
        }
        if (log && log->hands_to()) {
            return make_error(ErrorCode::CONFLICT, "the server {} is to lead the shard {} now", log->hands_to(), settings.index);
        }
        return {};
    }

    // Nothing of this turn has been. With a log it may have been, or will be when the shard is opened.
    std::unexpected<Error> undone(Error error)
    {
        if (log) {
            broken = error.message().empty() ? "a turn failed" : std::string(error.message());
            return std::unexpected(std::move(error));
        }
        calls.clear();
        called = said = false;
        if (auto st = start(true); !st) {
            // Read in part: without its last actor's number, its queues and
            // who waits it must do nothing, and write nothing.
            broken = st.error().message().empty() ? "it could not be read again" : std::string(st.error().message());
            return make_error(error_code(error), "{}; and then the shard could not be read again: {}", error.message(), st.error().message());
        }
        return std::unexpected(std::move(error));
    }

    // ---- Actors in memory

    void make_ready(Live& a)
    {
        if (!a.stuck.empty()) {
            return;                                     // it keeps its place
        }
        if (is_ready.insert(a.number).second) {
            ready.push_back(a.number);
            a.place = ++places;
            touch(a);
        }
    }
    void touch(Live& a)
    {
        if (!a.touched) {
            a.touched = true;
            touched.push_back(&a);
        }
    }
    void weigh(Live& a, size_t now)
    {
        held += now - a.weighs;
        if (settings.together) {
            settings.together->bytes.fetch_add(now - a.weighs, std::memory_order_relaxed);
        }
        a.weighs = now;
        if (settings.memory) {
            a.busy = std::chrono::steady_clock::now();
        }
    }
    void set_wake(Live& a, std::optional<int64_t> at)
    {
        if (a.wake != at) {
            if (a.wake) {
                wakes.erase({*a.wake, a.number});
            }
            if (at) {
                wakes.emplace(*at, a.number);
            }
            a.wake = at;
        }
    }
    Live& enter(std::unique_ptr<Live> made)
    {
        Live& a = *made;
        a.used = used.insert(used.end(), &a);
        live.emplace(a.number, std::move(made));
        return a;
    }

    Expected<void> make(std::string_view type, uint64_t actor)
    {
        LOGOS_TRY(auto body, maker(type, actor));
        auto a = std::make_unique<Live>();
        a->number = number_of(actor);
        a->row.type = a->type = type;
        a->seen = a->met = a->row.seen = seen_by(type);
        a->is_new = true;
        Live& in = enter(std::move(a));
        types[in.type]++;
        // What it is before any entry, which is nothing to keep: it is made anew each time until it has taken one.
        in.body = std::move(body);
        LOGOS_TRY(const Ctr* const states, read(STATES));
        ActorShelf shelf(*states, in.number);
        if (auto st = in.body->open(shelf); !st) {
            count_less(in.type);
            used.erase(in.used);
            live.erase(in.number);
            return std::unexpected(std::move(st.error()));
        }
        set_wake(in, in.body->wake());
        in.asks = in.body->asks();
        touch(in);
        bring(in);                                      // of a type that is not the last
        return {};
    }

    // ---- Types that actors are to take

    void count_less(const std::string& type)
    {
        if (const auto it = types.find(type); --it->second == 0) {
            types.erase(it);
        }
    }
    void set_type(Live& a, const std::string& type)
    {
        if (a.type != type) {
            types[type]++;
            count_less(a.type);
            a.type = type;
        }
    }
    // What an actor made with this type need not be given. One that nobody told of yet is taken for newer than all.
    uint64_t seen_by(std::string_view type) const
    {
        const auto it = told.find(kind_of(type));
        if (it == told.end()) {
            return last_told;
        }
        for (const Told& t: it->second | std::views::reverse) {
            if (t.type == type) {
                return t.number;
            }
        }
        return former.contains(type) ? 0 : last_told;
    }
    void follow(std::string_view type)
    {
        const std::string kind(kind_of(type));
        const auto was = told.find(kind);
        bool others = was == told.end() || was->second.back().type != type;     // kept without actors too: all shards say the same
        for (auto it = types.lower_bound(kind); it != types.end() && it->first.starts_with(kind); ++it) {
            if (kind_of(it->first) == kind && it->first != type) {
                others = true;
                former.insert(it->first);
                new_former = true;
            }
        }
        if (!others) {
            return;
        }
        auto& list = told[kind];
        for (const Told& t: list) {
            former.insert(t.type);
        }
        former.erase(std::string(type));
        new_former = true;
        list.push_back({++last_told, std::string(type)});
        new_told.push_back(list.back());
        walk = FIRST_ACTOR;
    }
    // Entries for all that it has not had, before whatever comes to it next.
    void bring(Live& a)
    {
        const auto it = told.find(kind_of(a.type));
        if (it == told.end() || it->second.back().number <= a.seen) {
            return;
        }
        std::string_view will_be = a.type;
        for (const Held& e: a.entries | std::views::drop(a.took)) {
            if (e.is & TYPE) {
                will_be = type_in(e).second;
            }
        }
        for (const Told& t: it->second) {
            if (t.number <= a.seen) {
                continue;
            }
            a.seen = t.number;
            if (t.type != will_be) {
                PackWriter w;
                w.number(t.number);
                put_rest(w, {reinterpret_cast<const uint8_t*>(t.type.data()), t.type.size()});
                push(a, TYPE, std::move(w.out));
                if (a.stuck.empty()) {
                    crossing[a.number] = a.last();
                }
                will_be = t.type;
            }
        }
    }
    static std::pair<uint64_t, std::string_view> type_in(const Held& e)
    {
        PackReader r(e.bytes);
        const uint64_t number = r.number();
        const auto rest = rest_of(r, e.bytes);
        return {number, {reinterpret_cast<const char*>(rest.data()), rest.size()}};
    }
    // The actors that nobody writes to, some of them.
    Expected<void> go_on_walking()
    {
        for (Live* const a: std::vector(touched)) {
            if (a->is_new) {                            // the store does not have it yet
                bring(*a);
            }
        }
        size_t rows = 0, given = 0;
        std::vector<uint64_t> behind;
        uint64_t next = *walk;
        bool over = false;
        over = true;
        LOGOS_TRY_VOID(each_row(next, [&](uint64_t n, const Row& row) -> Expected<bool> {
            if (given >= rules.follow || rows >= rules.follow * 64) {
                over = false;
                return false;
            }
            rows++;
            next = n + 1;
            const auto in = live.find(n);                   // it may know better than its row
            const std::string& type = in != live.end() ? in->second->type : row.type;
            const uint64_t seen = in != live.end() ? in->second->seen : row.given;
            if (const auto it = told.find(kind_of(type)); it != told.end() && it->second.back().number > seen) {
                behind.push_back(n);
                given++;
            }
            return true;
        }));
        for (const uint64_t n: behind) {
            LOGOS_TRY(Live* const a, actor(n));
            if (a) {
                bring(*a);
            }
        }
        walk = next;
        if (over) {
            walk.reset();
            walked = last_told;
            for (auto& [kind, list]: told) {
                for (size_t i = 0; i + 1 < list.size(); i++) {
                    old_told.push_back(list[i].number);
                }
                list.erase(list.begin(), list.end() - 1);
            }
        }
        return {};
    }
    static bool ends(const Error& e) { return error_code(e) == ErrorCode::CLOSED; }

    // An entry of a type. After an error the actor goes on as it was.
    Expected<void> cross(Live& a, const Held& e, uint64_t number, bool again, std::vector<Message>& sent)
    {
        const auto [told_as, type] = type_in(e);
        a.met = std::max(a.met, told_as);
        a.crossed = true;
        touch(a);
        if (type == a.type || e.is & FAILED) {
            return {};
        }
        LOGOS_TRY(auto next, maker(type, actor_of(settings.index, a.number)));
        LOGOS_TRY(const bool goes, next->follow(*a.body, {number, e.time, false, {}, false, again}, sent));
        if (goes) {
            a.body = std::move(next);
            a.went_over = true;
            set_type(a, std::string(type));
            stats.followed += !again;
        }
        return {};
    }
    // The entry is refused, and is passed over whenever it is taken.
    void fail(Live& a, Held& e, uint64_t number, std::string_view why)
    {
        e.is |= FAILED;
        e.written = false;
        touch(a);
        if (!(e.is & TYPE)) {
            refuse(actor_of(settings.index, a.number), number, e.time, why, e.bytes);
            a.behind = std::max(a.behind, number);
        }
        else if (number > a.said) {
            refuse(actor_of(settings.index, a.number), number, e.time, why, {});
        }
        a.said = std::max(a.said, number);
    }
    // It takes nothing till the shard is opened again. What waits for it stays, and its place.
    void stop(Live& a, std::string why)
    {
        a.stuck = why.empty() ? "it cannot be read" : std::move(why);
        a.body.reset();
        crossing.erase(a.number);
        set_wake(a, std::nullopt);
        touch(a);
    }

    // Whoever sent something waits, and only this says why. One line a second.
    std::chrono::steady_clock::time_point told_stopped{};
    void tell_stopped(const Live& a)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - told_stopped < std::chrono::seconds(1)) {
            return;
        }
        told_stopped = now;
        const auto it = try_again.find(a.number);
        std::fprintf(stderr, "actors: the actor %" PRIu64 " takes nothing %s: %s\n", actor_of(settings.index, a.number),
                     it == try_again.end() ? "till its shard is opened again" : std::format("for {} ms", it->second.pause).c_str(), a.stuck.c_str());
    }

    // Its row and its entries, without its body; none: there is no such actor.
    Expected<Live*> actor(uint64_t n)
    {
        if (n < FIRST_ACTOR || gone.contains(n)) {
            return nullptr;
        }
        if (const auto it = live.find(n); it != live.end()) {
            used.splice(used.end(), used, it->second->used);
            return it->second.get();
        }
        auto a = std::make_unique<Live>();
        a->number = n;
        const auto away = listed.find(n);
        bool there = away != listed.end() && away->second.row_at;
        if (there) {
            LOGOS_TRY(a->row, Row::of(away->second.row, n));
            a->row_at = away->second.row_at;
        }
        else {
            LOGOS_TRY_VOID(each(ACTORS, n, 0, [&](uint64_t, std::span<const uint8_t> v) -> Expected<bool> {
                LOGOS_TRY(a->row, Row::of(v, n));
                there = true;
                return false;
            }));
        }
        if (!there) {
            return nullptr;
        }
        std::vector<std::pair<uint64_t, Held>> entries;
        if (away != listed.end()) {
            LOGOS_TRY(entries, from_list(n, away->second.entries));
        }
        LOGOS_TRY_VOID(each(QUEUES, n, a->row.done + 1, [&](uint64_t number, std::span<const uint8_t> v) -> Expected<bool> {
            LOGOS_TRY(auto e, entry_of(v, 0, n));
            entries.emplace_back(number, std::move(e));
            return true;
        }));
        if (away != listed.end()) {
            std::ranges::sort(entries, {}, &std::pair<uint64_t, Held>::first);
        }
        for (auto& [number, e]: entries) {
            if (number != a->last() + 1) {
                return damaged("queue of the actor", n);
            }
            a->entries.push_back(std::move(e));
        }
        if (a->last() < a->row.reached) {
            return damaged("queue of the actor", n);
        }
        set_taken(*a, size_t(a->row.reached - a->row.done));
        a->said = a->row.said;
        a->behind = a->last();
        a->type = a->row.type;
        a->seen = a->met = a->row.seen;
        for (size_t i = 0; i < a->entries.size(); i++) {
            if (a->entries[i].is & TYPE) {
                a->seen = type_in(a->entries[i]).first;
                if (i >= a->took) {
                    crossing[n] = a->row.done + i + 1;
                }
            }
        }
        a->wake = a->row.wake;
        a->asks = a->row.asks;
        a->place = a->row.place;
        if (!were_stuck.contains(n) && !a->row.stuck.empty()) {
            a->stuck = a->row.stuck;
        }
        if (away != listed.end()) {
            listed.erase(away);
        }
        Live& in = enter(std::move(a));
        if (in.row.old && in.waits()) {
            set_wake(in, std::nullopt);                 // known again when it has them
            if (!in.place) {
                in.place = ++places;                    // start() found it among those that wait, and its row does not say so
            }
        }
        return &in;
    }

    static void set_taken(Live& a, size_t took)
    {
        a.took = took;
        a.took_bytes = 0;
        for (size_t i = 0; i < took; i++) {
            a.took_bytes += a.entries[i].bytes.size() + 8;
        }
        a.ticks = size_t(std::ranges::count_if(a.entries | std::views::drop(took), [](const Held& e) { return e.is & TICK; }));
    }

    // Its body: the state in the store, and then the entries that it took, once more. What they send was sent. Empty, or why it can't be.
    Expected<std::string> load(Live& a)
    {
        LOGOS_TRY(const Ctr* const states, read(STATES));
        const std::string type = a.type;
        std::string failed;
        unreadable = false;
        const auto made = [&]() -> Expected<void> {
            a.met = a.row.seen;
            a.crossed = a.went_over = false;
            set_type(a, a.row.type);
            LOGOS_TRY(a.body, maker(a.type, actor_of(settings.index, a.number)));
            ActorShelf shelf(*states, a.number);
            auto opened = a.body->open(shelf);
            failed = std::move(shelf.failed);
            LOGOS_TRY(const bool there, std::move(opened));
            if (!there && a.row.done > 0) {
                return make_error(ErrorCode::CORRUPT_DATA, "it took {} entries, and its state is not there", a.row.done);
            }
            std::vector<Message> sent;
            for (size_t i = 0; i < a.took; i++) {
                Held& e = a.entries[i];
                sent.clear();
                if (e.is & TYPE) {
                    if (auto st = cross(a, e, a.row.done + i + 1, true, sent); !st) {
                        return make_error(error_code(st.error()), "its entry {}, a type which it took before: {}", a.row.done + i + 1, st.error().message());
                    }
                }
                else if (!(e.is & FAILED)) {
                    if (auto st = give(a, e, a.row.done + i + 1, true, sent); !st) {
                        return make_error(error_code(st.error()), "its entry {}, which it took before: {}", a.row.done + i + 1, st.error().message());
                    }
                }
                stats.taken++;
                stats.again++;
            }
            return {};
        };
        stats.loads++;
        if (auto st = made(); !st) {
            a.body.reset();
            set_type(a, type);
            weigh(a, 0);
            if (ends(st.error())) {
                return std::unexpected(std::move(st.error()));
            }
            // It would stop on all servers, and the others can read it.
            if (!failed.empty() && log && !log->only_voter()) {
                spoiled = std::format("the actor {} cannot be read: {}", a.number, failed);
                return make_error(ErrorCode::CORRUPT_DATA, "{}", spoiled);
            }
            unreadable = !failed.empty() || error_code(st.error()) == ErrorCode::IO;
            return st.error().message().empty() ? std::string("it cannot be read") : std::string(st.error().message());
        }
        weigh(a, a.body->bytes());
        a.unread.clear();
        return std::string();
    }
    static Expected<void> give(Live& a, const Held& e, uint64_t number, bool again, std::vector<Message>& sent)
    {
        return a.body->take({number, e.time, bool(e.is & TICK), e.bytes, bool(e.is & OPENED), again}, sent);
    }

    void push(Live& a, uint8_t is, Bytes bytes)
    {
        const int64_t before = a.entries.empty() ? (a.row.done ? a.row.time : time) : a.entries.back().time;
        a.entries.push_back({std::max(time, before), is, std::move(bytes), false, false});
        a.ticks += is & TICK;
        touch(a);
        make_ready(a);
    }

    void refuse(uint64_t actor, uint64_t entry, int64_t at, std::string_view why, std::span<const uint8_t> bytes)
    {
        PackWriter w;
        w.number(actor);
        w.number(entry);
        put_int(w, at);
        w.text(why);
        put_rest(w, bytes);
        bad.put(std::move(w.out));
        stats.refused++;
    }

    Expected<void> deliver(Live& from, Message m)
    {
        if (m.to == LOST) {
            refuse(actor_of(settings.index, from.number), 0, time, "", m.bytes);
            return {};
        }
        if (shard_of(m.to) >= rules.shards) {
            refuse(m.to, 0, time, "there is no such actor", m.bytes);
            return {};
        }
        if (m.to == OUTSIDE || shard_of(m.to) != settings.index) {
            PackWriter w;
            w.number(actor_of(settings.index, from.number));
            w.number(m.to);
            put_rest(w, m.bytes);
            out.put(std::move(w.out));
            return {};
        }
        LOGOS_TRY(Live* const to, actor(number_of(m.to)));
        if (!to) {
            refuse(m.to, 0, time, "there is no such actor", m.bytes);
            return {};
        }
        bring(*to);
        push(*to, 0, std::move(m.bytes));
        return {};
    }

    // ---- A turn

    Expected<size_t> take(Live& a, size_t most)
    {
        size_t n = 0;
        std::vector<Message> sent;
        const bool was_behind = a.row.old && a.reached() < a.behind;
        while (n < most && a.waits() && a.stuck.empty()) {
            const uint64_t number = a.reached() + 1;
            Held& e = a.entries[a.took];
            // What the first run refused is not tried.
            if (run == Run::AGAIN) {
                const auto* const refused = e.is & FAILED ? nullptr : turn_log::Outcome::find(outcome.refused, a.number, number);
                if (refused) {
                    met++;
                    fail(a, e, number, refused->why);
                    continue;
                }
                if (const auto* const stopped = turn_log::Outcome::find(outcome.stopped, a.number, a.reached())) {
                    met++;
                    stop(a, stopped->why);
                    break;
                }
            }
            if (!a.body) {
                LOGOS_TRY(std::string why, load(a));
                if (!why.empty()) {
                    // The log's last turn may have told others that this actor took it, and nothing says so.
                    if (run != Run::NEW) {
                        return differs(a, number, why);
                    }
                    outcome.stopped.push_back({a.number, a.reached(), why});
                    stop(a, std::move(why));
                    if (unreadable && !log) {
                        auto& t = try_again[a.number];
                        t.pause = t.pause ? std::min(2 * t.pause, LONGEST_PAUSE) : FIRST_PAUSE;
                        t.at = time + t.pause;
                    }
                    tell_stopped(a);
                    break;
                }
                if (!try_again.empty()) [[unlikely]] {
                    try_again.erase(a.number);
                }
            }
            if (e.is & TYPE || !(e.is & FAILED)) {
                sent.clear();
                const bool again = number <= a.behind || run != Run::NEW;
                if (auto st = e.is & TYPE ? cross(a, e, number, again, sent) : give(a, e, number, again, sent); !st) {
                    if (ends(st.error())) {
                        return std::unexpected(std::move(st.error()));
                    }
                    if (run == Run::AGAIN) {
                        return differs(a, number, st.error().message());
                    }
                    outcome.refused.push_back({a.number, number, std::string(st.error().message())});
                    fail(a, e, number, st.error().message());
                    if (!(e.is & TYPE)) {
                        a.body.reset();                 // it has all before this one once more
                    }
                    continue;
                }
                if (number > a.said && !sent.empty()) {
                    a.said = number;
                    for (Message& m: sent) {
                        LOGOS_TRY_VOID(deliver(a, std::move(m)));
                    }
                }
            }
            n++;
            stats.taken++;
            stats.again += number <= a.behind;
            a.ticks -= a.entries[a.took].is & TICK;     // it may have sent to itself
            a.took_bytes += a.entries[a.took].bytes.size() + 8;
            a.took++;
        }
        weigh(a, a.body ? a.body->bytes() : 0);
        if (const auto it = crossing.find(a.number); it != crossing.end() && it->second <= a.reached()) {
            crossing.erase(it);
        }
        if (a.body) {
            touch(a);
            a.asks = a.body->asks();
            // Of a format 2 row, behind, it may tell of a time whose entry it has not had again.
            set_wake(a, !a.ticks && !(a.row.old && a.reached() < a.behind) ? a.body->wake() : std::nullopt);
            if (was_behind && a.reached() >= a.behind && a.asks) {
                push(a, OPENED, {});
            }
        }
        return n;
    }

    std::unexpected<Error> differs(const Live& a, uint64_t number, std::string_view why) const
    {
        return make_error(ErrorCode::CORRUPT_DATA, "the actor {} {} its entry {} in the first run of a turn, and does not in another one: {}",
                          actor_of(settings.index, a.number), run == Run::AGAIN ? "took" : "may have taken", number, why);
    }

    // Whether a turn would do something at any time. States that could be written are nothing: no actor sees that.
    bool has_to_do() const
    {
        return !ready.empty() || !coming.empty() || !gone.empty() || !links_now.empty() || last_actor != actors_written || !opening.empty() || walk
            || !callers_now.empty() || !callers_gone.empty() || !new_told.empty() || !out.add.empty() || !bad.add.empty() || std::ranges::any_of(touched, &Live::is_new);
    }

    std::optional<int64_t> next_try() const noexcept
    {
        std::optional<int64_t> t;
        for (const auto& [n, x]: try_again) {
            if (x.at != std::numeric_limits<int64_t>::max()) {
                t = t ? std::min(*t, x.at) : x.at;
            }
        }
        return t;
    }
    // Those whose time has come: from the store, as an open finds them.
    Expected<void> go_on_with_stuck(int64_t now)
    {
        for (auto& [n, x]: try_again) {
            if (x.at > now) {
                continue;
            }
            const auto it = live.find(n);
            if (it != live.end()) {
                Live& was = *it->second;
                if (was.stuck.empty() || was.touched) {
                    continue;                   // what it has is not in the store yet
                }
                weigh(was, 0);
                remember(was);
                used.erase(was.used);
                live.erase(it);
            }
            were_stuck.insert(n);
            auto found = actor(n);
            were_stuck.erase(n);
            LOGOS_TRY(Live* const a, std::move(found));
            x.at = std::numeric_limits<int64_t>::max();     // until it is known whether it can be read
            if (!a) {
                continue;
            }
            Live& l = *a;
            if (l.wake) {
                wakes.emplace(*l.wake, n);
            }
            touch(l);
            if (l.waits()) {
                make_ready(l);
            }
        }
        return {};
    }

    // A new turn: it is in the log before anything of it is done. With others in the group it may not be done when this returns (go_on()).
    Expected<size_t> turn(int64_t now)
    {
        tried = 0;
        run = Run::NEW;
        outcome = {};
        rules = {now, settings.turn, settings.follow, settings.refused_kept, settings.shards, made};
        if (!try_again.empty()) [[unlikely]] {
            LOGOS_TRY_VOID(go_on_with_stuck(now));
        }
        const bool does = said || has_to_do() || (!wakes.empty() && wakes.begin()->first <= now);
        logged_turn = log && does;
        if (does && !callers.empty()) {
            forget_callers(now);
        }
        if (logged_turn) {
            const auto bytes = calls.with(rules);
            tried = log->end();
            LOGOS_TRY(asked, log->propose(turn_log::TURN, bytes));
            tried = asked.index;
            waited = asked;
            waits = Waits::ENTRY;
            since_point += bytes.size();
        }
        calls.clear();
        called = said = false;
        turn_taken = 0;
        if (logged_turn) {
            LOGOS_TRY_VOID(go_on());
        }
        else {
            LOGOS_TRY(turn_taken, work(now));
            LOGOS_TRY_VOID(finish());
        }
        return turn_taken;
    }

    // ---- Whoever numbers its calls

    void new_caller(uint64_t number)
    {
        callers.try_emplace(number);
        callers_now.insert(number);
    }
    // `bytes`: up to where it has the answers, and this one's.
    Expected<void> call_done(uint64_t caller, uint64_t number, std::span<const uint8_t> bytes)
    {
        const auto it = callers.find(caller);
        PackReader r(bytes);
        const uint64_t has = r.number();
        const auto answer = rest_of(r, bytes);
        if (it == callers.end() || number != it->second.last + 1 || has >= number || !r.ok) {
            return make_error(ErrorCode::CORRUPT_DATA, "the call {} of the caller {} does not come after those before it", number, caller);
        }
        Caller& c = it->second;
        c.last = number;
        c.has = std::max(c.has, has);
        c.answers.erase(c.answers.begin(), c.answers.upper_bound(c.has));
        if (!answer.empty()) {
            c.answers.emplace(number, Bytes(answer.begin(), answer.end()));
        }
        callers_now.insert(caller);
        return {};
    }
    void forget_caller(uint64_t caller)
    {
        callers.erase(caller);
        callers_now.erase(caller);
        callers_gone.insert(caller);
    }
    // The leader says so in an entry, so it is the same on all servers, whatever their settings.
    void forget_callers(int64_t now)
    {
        std::vector<uint64_t> silent;
        for (const auto& [number, c]: callers) {
            if (!callers_now.contains(number) && now - c.time > settings.callers_kept.count()) {
                silent.push_back(number);
            }
        }
        for (const uint64_t number: silent) {
            forget_caller(number);
            calls.add({.is = turn_log::Is::CALLER_GONE, .actor = number});
        }
    }

    // The turn, as far as it goes. False: an entry of it is not confirmed yet.
    Expected<bool> go_on()
    {
        if (waits == Waits::ENTRY) {
            if (!confirmed()) {
                return false;
            }
            LOGOS_TRY(turn_taken, work(rules.now));
            LOGOS_TRY_VOID(tell_outcome());
        }
        if (waits == Waits::OUTCOME && !confirmed()) {
            return false;
        }
        LOGOS_TRY_VOID(finish());
        return true;
    }
    bool confirmed() noexcept
    {
        if (log->fate(waited) != replication::Group::Fate::THERE) {
            return false;
        }
        log->has(waited);
        last = waited.index;
        waits = Waits::NOTHING;
        return true;
    }
    // Nobody sees what a turn did before the log has what it refused. A long one says that it refused nothing: a last turn that says nothing was
    // short, and so its steps have more than enough time in another run.
    Expected<void> tell_outcome()
    {
        if (outcome.empty() && !slow) {
            return {};
        }
        const Bytes bytes = outcome.bytes();
        LOGOS_TRY(waited, log->propose(turn_log::OUTCOME, bytes));
        waits = Waits::OUTCOME;
        since_point += bytes.size();
        stats.outcomes++;
        return {};
    }
    Expected<void> finish()
    {
        if (logged_turn) {
            made = checksum();
            if (const uint64_t first = std::exchange(first_made, 0); first && made != first) {
                return make_error(ErrorCode::CORRUPT_DATA, "it made something else here than where it ran first");
            }
        }
        LOGOS_TRY_VOID(commit(false, logged_turn));
        stats.turns++;
        return {};
    }

    // Of what others see of a turn, before its commit.
    uint64_t checksum() const noexcept
    {
        uint64_t h = 0x9e3779b97f4a7c15;
        const auto mix = [&](uint64_t v) {
            h = (h ^ v) * 0xff51afd7ed558ccd;
            h ^= h >> 32;
        };
        mix(uint64_t(time));
        mix(turn_taken);
        mix(wakes.empty() ? 0 : uint64_t(wakes.begin()->first));
        for (const Own* const q: {&out, &bad}) {
            mix(q->last);
            for (const Bytes& v: q->add) {
                mix(v.size());
                size_t i = 0;
                for (; i + 8 <= v.size(); i += 8) {
                    uint64_t word;
                    std::memcpy(&word, v.data() + i, 8);
                    mix(word);
                }
                uint64_t rest = 0;
                std::memcpy(&rest, v.data() + i, v.size() - i);
                mix(rest);
            }
        }
        return h | 1;
    }

    Expected<Went> went(Expected<void> heard)
    {
        if (!heard) {
            return undone(std::move(heard.error()));
        }
        if (log && log->replaced()) {
            broken = "the leader's state has come, and is not opened yet";
            return Went{.replaced = true};
        }
        if (!useless.empty()) {
            return Went{};
        }
        const bool led = leading;
        auto w = spoiled.empty() ? progress() : make_error(ErrorCode::CORRUPT_DATA, "{}", spoiled);
        // Whoever leads is right, or finds a row that it can't read, and then another one leads.
        if (!w && !log->only_voter() && error_code(w.error()) == ErrorCode::CORRUPT_DATA) {
            LOGOS_TRY_VOID(is_useless(to_string(w.error())));
            return Went{.lost = led};
        }
        return w ? std::move(w) : undone(std::move(w.error()));
    }
    // It is written down before anything else: what is wrong here may be older than the last point, and would not be found again.
    Expected<void> is_useless(std::string why)
    {
        useless = why.empty() ? "it is damaged" : std::move(why);
        waits = Waits::NOTHING;
        leading = false;
        if (auto st = change([&](auto& txn) {
            txn.set_consistency_point(ConsistencyPoint::YES);
            put(*find<Values>(txn, id_of(ACTORS, side)), key(SELF, USELESS), std::span(reinterpret_cast<const uint8_t*>(useless.data()), useless.size()));
        }); !st) {
            return undone(std::move(st.error()));
        }
        log->want_state(true);
        return {};
    }

    // ---- A state for another server, and from one (docs/shard-copies-design.md, "SC-d in detail"): the rows of the three containers in their order,
    // and then the records of the list

    struct ShardStates final: replication::States {
        Impl& s;
        explicit ShardStates(Impl& impl): s(impl) {}

        struct Rows final: Copy {
            std::unique_ptr<Last> last;
            bool has_list{};
            uint64_t which{}, hi{}, lo{};       // the next one is not before this key

            Expected<Bytes> next(size_t most) override
            {
                PackWriter w;
                Bytes buf;
                LOGOS_TRY_VOID(catch_as_error([&] {
                    for (; which < CONTAINERS; which++, hi = lo = 0) {
                        for (auto cur = ctr::lower_bound(*last->ctrs[which], key(hi, lo)); cur; cur.advance()) {
                            const UUID k = cur.key();
                            hi = k.hi();
                            lo = k.lo();
                            if (w.out.size() >= most) {
                                return;
                            }
                            w.byte(uint8_t(which));
                            w.number(hi);
                            w.fixed(lo);
                            const auto bytes = entry_bytes(cur, buf);
                            w.text({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
                        }
                    }
                }));
                if (which == LIST && has_list && w.out.size() < most) {
                    LOGOS_TRY_VOID(caught([&]() -> Expected<void> {
                        if (!last->list) {
                            last->list = find<EntryLog>(last->snapshot, list_of(last->side));
                        }
                        LOGOS_TRY(const uint64_t begin, last->list->begin());
                        bool whole = true;
                        LOGOS_TRY_VOID(last->list->read(std::max(hi, begin), [&](const LogEntry& e, std::span<const uint8_t> bytes) {
                            hi = e.index;
                            if (w.out.size() >= most) {
                                return whole = false;
                            }
                            w.byte(uint8_t(LIST));
                            w.number(hi);
                            w.fixed(0);
                            w.text({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
                            return true;
                        }));
                        which += whole;
                        return {};
                    }));
                }
                return std::move(w.out);
            }
        };
        Expected<std::unique_ptr<Copy>> copy() override
        {
            // One that was elected has turns to run yet, and the first of them may say that this state is wrong. It may need the other server for that
            // turn to be confirmed; what it says of the one before is so in any case.
            if (!s.leading) {
                LOGOS_TRY(const auto e, s.log->ahead());
                if (e && e->kind == turn_log::TURN) {
                    LOGOS_TRY(const auto t, turn_log::Turn::of(e->bytes));
                    if (s.differs_before(t.head.before)) {
                        return nullptr;
                    }
                }
            }
            auto rows = std::make_unique<Rows>();
            LOGOS_TRY(rows->last, catch_as_error([&] { return std::make_unique<Last>(*s.store, s.side); }));
            rows->has_list = s.has_list;
            LOGOS_TRY(const auto log, log_state(*rows->last));
            if (!log) {
                return damaged("own row", s.settings.index);
            }
            rows->state = log->state;
            return rows;
        }

        Bytes own;                              // the shard's row, till all others are there
        replication::State coming;
        bool begun{};                           // since the shard was opened

        Expected<void> begin(const replication::State& state) override
        {
            coming = state;
            if (begun) {
                for (uint64_t i = 0; i < CONTAINERS; i++) {
                    s.leftover.push_back(id_of(i, s.last_side));
                }
                s.leftover.push_back(list_of(s.last_side));
            }
            begun = true;
            s.last_side++;
            return s.change([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::NO);
                for (uint64_t i = 0; i < CONTAINERS; i++) {
                    memoria::create<Values>(txn, Values(), id_of(i, s.last_side));
                }
                memoria::create<EntryLog>(txn, EntryLog(), list_of(s.last_side));
            });
        }
        Expected<void> add(std::span<const uint8_t> bytes) override
        {
            return s.change([&](auto& txn) -> Expected<void> {
                txn.set_consistency_point(ConsistencyPoint::NO);
                PackReader r(bytes);
                std::optional<uint64_t> of;
                decltype(find<Values>(txn, CtrID())) ctr;
                std::vector<LogRecord> list;
                while (r.more()) {
                    const uint64_t which = r.byte(), hi = r.number(), lo = r.fixed();
                    const std::string_view text = r.text();
                    const std::span value(reinterpret_cast<const uint8_t*>(text.data()), text.size());
                    if (r.ok && which == LIST) {
                        list.push_back({.data = value});
                        continue;
                    }
                    if (!r.ok || which >= CONTAINERS) {
                        return make_error(ErrorCode::CORRUPT_DATA, "another server's state cannot be read");
                    }
                    if (which == ACTORS && hi == SELF) {
                        own.assign(value.begin(), value.end());
                        continue;
                    }
                    if (of != which) {
                        ctr = find<Values>(txn, id_of(which, s.last_side));
                        of = which;
                    }
                    put(*ctr, key(hi, lo), value);
                }
                if (!list.empty()) {
                    LOGOS_TRY_VOID(find<EntryLog>(txn, list_of(s.last_side))->append(list));
                }
                return {};
            });
        }
        Expected<void> end() override
        {
            LOGOS_TRY(auto log, log_state(own, s.settings.index));
            if (!log || log->state != coming) {
                return make_error(ErrorCode::CORRUPT_DATA, "another server's state is not of the entry {}", coming.index);
            }
            log->taken = true;
            PackReader r(own);
            (void)r.number();
            const uint64_t last_actor = r.number();
            const int64_t time = int64_t(r.fixed());
            const uint64_t places = r.number(), forget = r.number();
            const Bytes row = own_row(last_actor, time, places, forget, log);
            // Twice, since a store whose last point is not whole opens at the one before, and the log begins after this state.
            for (int i = 0; i < 2; i++) {
                LOGOS_TRY_VOID(s.change([&](auto& txn) {
                    txn.set_consistency_point(ConsistencyPoint::YES);
                    put(*find<Values>(txn, id_of(ACTORS, s.last_side)), key(SELF, 0), row);
                }));
            }
            return {};
        }
    };
    ShardStates states{*this};

    // Which containers are the shard's. The others go: a state that did not come to its end, or the one before.
    Expected<void> find_side(const auto& names)
    {
        std::set<uint64_t> sides;
        for (const CtrID& name: names) {
            sides.insert(*side_of(name));
        }
        last_side = *sides.rbegin();
        LOGOS_TRY_VOID(catch_as_error([&] {
            const auto snapshot = store->open();
            for (const uint64_t one: sides | std::views::reverse) {         // the one before may be there no more, or be one that can't be read
                if (std::ranges::find(names, id_of(ACTORS, one)) != names.end()) {
                    const auto rows = find<Values>(snapshot, id_of(ACTORS, one));
                    if (const auto cur = ctr::lower_bound(*rows, key(SELF, 0)); cur && UUID(cur.key()).hi() == SELF && UUID(cur.key()).lo() == 0) {
                        side = one;
                        return;
                    }
                }
            }
        }));
        has_list = std::ranges::find(names, list_of(side)) != names.end();
        for (const CtrID& name: names) {
            if (side_of(name) != side) {
                leftover.push_back(name);
            }
        }
        return {};
    }

    // The containers that count no more go in parts, one with each tick: all at once would hold up the thread, for seconds if they have gigabytes.
    std::vector<CtrID> leftover;
    uint64_t part{1000};                // entries

    void remove_leftover()
    {
        if (leftover.empty()) {
            return;
        }
        const auto began = std::chrono::steady_clock::now();
        bool whole = false;
        const auto remove = [&](uint64_t most) {
            return change([&](auto& txn) {
                if (is_list(leftover.back())) {     // its blocks are freed unread
                    whole = true;
                    txn.set_consistency_point(leftover.size() == 1 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                    txn.drop_ctr(leftover.back());
                    return;
                }
                const auto ctr = find<Values>(txn, leftover.back());
                whole = ctr->size() <= most;
                txn.set_consistency_point(whole && leftover.size() == 1 ? ConsistencyPoint::YES : ConsistencyPoint::NO);
                if (whole) {
                    txn.drop_ctr(leftover.back());
                }
                else {
                    ctr->remove_keys(0, most);
                }
            });
        };
        auto st = remove(part);
        if (!st) {                      // a leaf that can't be read is none that a drop of the whole container reads
            st = remove(~uint64_t{0});
        }
        if (!st) {
            std::fprintf(stderr, "actors: the shard %llu can't remove what it had before a state of another server; it is tried again when the shard is opened: %s\n",
                         (unsigned long long)settings.index, to_string(st.error()).c_str());
        }
        if (whole || !st) {
            leftover.pop_back();
        }
        const auto took = std::chrono::steady_clock::now() - began;
        if (took < std::chrono::milliseconds(15)) {
            part *= 2;
        }
        else if (took > std::chrono::milliseconds(30) && part > 1) {
            part /= 2;
        }
    }
    Expected<Went> progress()
    {
        Went w;
        if (!log) {
            return w;
        }
        const bool leads = log->leads();
        // Between two terms that a server leads there is a time when it does not, and this is asked after each message.
        if (!leads && (leading || waits != Waits::NOTHING)) {       // or it was about to lead
            w.lost = leading;
            leading = false;
            LOGOS_TRY_VOID(as_stored());
        }
        if (waits != Waits::NOTHING) {
            LOGOS_TRY(const bool done, go_on());
            if (!done || leading) {
                w.turned = done;
                return w;
            }
        }
        if (!leading) {
            LOGOS_TRY_VOID(run_log(leads));
            if (leads && waits == Waits::NOTHING) {
                LOGOS_TRY_VOID(begin_to_lead());
            }
        }
        return w;
    }
    // Everything that is not in the store's last commit is forgotten, and the entries after that are run again.
    Expected<void> as_stored()
    {
        waits = Waits::NOTHING;
        calls.clear();
        called = said = false;
        run = Run::NEW;
        outcome = {};
        out.take = bad.take = 0;
        log->back(stored);
        return start(false);
    }
    // All turns of the log are done.
    Expected<void> begin_to_lead()
    {
        LOGOS_TRY_VOID(start(true));
        calls.add({turn_log::Is::OPENED});          // it goes with the next turn that has something to do
        run = Run::NEW;
        leading = true;
        return {};
    }

    // The log's turns that the store does not have. What came of each is in the entry after it. The last one waits for it, unless this server leads
    // and so knows that there is none.
    Expected<void> run_log(bool leads)
    {
        while (leads || held_back != log->confirmed())
        {
            const uint64_t before = log->index();
            LOGOS_TRY(const auto e, log->next());
            if (!e) {
                break;
            }
            if (e->kind != turn_log::TURN) {
                return make_error(ErrorCode::CORRUPT_DATA, "the log's entry {} is of the kind {}, where a turn is to be", e->index, e->kind);
            }
            const uint64_t index = e->index;
            const Bytes bytes(e->bytes.begin(), e->bytes.end());
            LOGOS_TRY(auto then, log->peek());
            if (!then && !leads) {
                log->back(before);
                held_back = log->confirmed();
                break;
            }
            since_point += bytes.size();
            run = then ? Run::AGAIN : Run::LAST;
            outcome = {};
            met = 0;
            has_run(index);
            if (then && then->kind == turn_log::OUTCOME) {
                LOGOS_TRY(outcome, turn_log::Outcome::of(then->bytes));
                has_run(then->index);
                LOGOS_TRY_VOID(log->next());
                LOGOS_TRY(then, log->peek());
            }
            if (then && then->kind == turn_log::TURN) {
                LOGOS_TRY(const auto t, turn_log::Turn::of(then->bytes));
                first_made = t.head.before;
            }
            if (auto st = once_more(bytes); !st) {
                return make_error(error_code(st.error()), "the log's entry {}: {}", index, st.error().message());
            }
            stats.run_again++;
            if (waits != Waits::NOTHING) {
                return {};
            }
        }
        run = Run::NEW;
        return {};
    }
    void has_run(uint64_t entry)
    {
        last = entry;
        ran.push_back(entry);
        if (ran.size() > RAN) {
            ran.pop_front();
        }
    }
    bool differs_before(uint64_t before) const noexcept { return before && made && before != made; }
    Expected<void> once_more(std::span<const uint8_t> bytes)
    {
        LOGOS_TRY(auto t, turn_log::Turn::of(bytes));
        if (differs_before(t.head.before)) {
            return make_error(ErrorCode::CORRUPT_DATA, "the turn before it made something else here than where it ran first");
        }
        rules = t.head;
        for (turn_log::Call c; t.next(c);) {
            LOGOS_TRY_VOID(call(c));
        }
        if (!t.ok()) {
            return make_error(ErrorCode::CORRUPT_DATA, "it is no turn");
        }
        called = said = false;
        logged_turn = true;
        LOGOS_TRY(turn_taken, work(rules.now));
        if (run == Run::AGAIN) {
            if (met != outcome.refused.size() + outcome.stopped.size()) {
                return make_error(ErrorCode::CORRUPT_DATA, "the first run of the turn refused {} entries and stopped {} actors, and another one came to {} of them",
                                  outcome.refused.size(), outcome.stopped.size(), met);
            }
        }
        else {
            LOGOS_TRY_VOID(tell_outcome());
        }
        LOGOS_TRY_VOID(go_on());
        return {};
    }
    Expected<void> call(const turn_log::Call& c)
    {
        using turn_log::Is;
        switch (c.is) {
        case Is::OPENED:
            return start(true);
        case Is::RESERVE:
            last_actor += c.number;
            return {};
        case Is::MAKE:
            return make(c.text, actor_of(settings.index, c.actor));
        case Is::UNMAKE: {
            LOGOS_TRY(Live* const a, actor(c.actor));
            if (!a) {
                return make_error(ErrorCode::CORRUPT_DATA, "the actor {} went, and is not there", c.actor);
            }
            unmake(*a);
            return {};
        }
        case Is::SEND:
            coming.push_back({c.actor, Bytes(c.bytes.begin(), c.bytes.end())});
            return {};
        case Is::FOLLOW:
            follow(c.text);
            return {};
        case Is::BRING: {
            LOGOS_TRY(Live* const a, actor(c.actor));
            if (a) {
                bring(*a);
            }
            return {};
        }
        case Is::LINK:
            links_now[c.actor] = c.number;
            return {};
        case Is::FORWARD:
            forward(c.actor, c.bytes, c.text);
            return {};
        case Is::LOSE:
            refuse(c.actor, 0, int64_t(c.number), c.text, c.bytes);
            return {};
        case Is::TAKEN:
            out.take = std::max(out.take, c.number);
            return {};
        case Is::FORGET:
            bad.take = std::max(bad.take, c.number);
            return {};
        case Is::CALLER:
            new_caller(c.actor);
            return {};
        case Is::CALLED:
            return call_done(c.actor, c.number, c.bytes);
        case Is::CALLER_GONE:
            forget_caller(c.actor);
            return {};
        }
        return {};
    }

    void unmake(Live& a)
    {
        const uint64_t n = a.number;
        remember(a);                                    // till the commit
        set_wake(a, std::nullopt);
        count_less(a.type);
        crossing.erase(n);
        std::erase(touched, &a);
        weigh(a, 0);
        used.erase(a.used);
        live.erase(n);
        try_again.erase(n);
        if (is_ready.erase(n)) {
            std::erase(ready, n);
        }
        gone.insert(n);
    }
    uint64_t forward(uint64_t actor, std::span<const uint8_t> message, std::string_view type)
    {
        PackWriter w;
        w.number(type.empty() ? OUTSIDE : MAKER);
        w.number(actor);
        if (!type.empty()) {
            w.text(type);
        }
        put_rest(w, message);
        return out.put(std::move(w.out));
    }

    // The steps of a turn; what came of them is in memory.
    Expected<size_t> work(int64_t now)
    {
        // Time goes on with what is done, so that it is the same for whoever does the same.
        if (has_to_do() || (!wakes.empty() && wakes.begin()->first <= now)) {
            time = std::max(time, now);
        }
        for (const uint64_t n: callers_now) {
            callers[n].time = time;
        }
        for (Coming& c: std::exchange(coming, {})) {
            LOGOS_TRY(Live* const a, actor(c.actor));
            if (!a) {
                refuse(actor_of(settings.index, c.actor), 0, time, "there is no such actor", c.bytes);
                continue;
            }
            a->coming -= a->coming > 0;
            bring(*a);
            push(*a, 0, std::move(c.bytes));
        }
        for (const uint64_t n: std::exchange(opening, {})) {
            LOGOS_TRY(Live* const a, actor(n));
            if (a && !(a->row.old && a->waits())) {     // that one gets it after what it finds waiting
                push(*a, OPENED, {});
            }
        }
        if (walk) {
            LOGOS_TRY_VOID(go_on_walking());
        }
        while (!wakes.empty() && wakes.begin()->first <= time) {
            const uint64_t n = wakes.begin()->second;
            LOGOS_TRY(Live* const a, actor(n));
            if (!a) {
                return make_error(ErrorCode::CORRUPT_DATA, "the actor {} is waited for, and is not there", n);
            }
            if (a->wake) {                              // it may have found entries that wait
                set_wake(*a, std::nullopt);
                push(*a, TICK, {});
            }
        }
        size_t taken = 0;
        const auto began = std::chrono::steady_clock::now();
        while (taken < rules.turn && !ready.empty()) {
            const uint64_t n = ready.front();
            ready.pop_front();
            is_ready.erase(n);
            LOGOS_TRY(Live* const a, actor(n));
            if (!a) {
                if (gone.contains(n)) {
                    continue;
                }
                return make_error(ErrorCode::CORRUPT_DATA, "there are entries for the actor {}, and it is not there", n);
            }
            LOGOS_TRY(const size_t some, take(*a, std::min<size_t>(SLICE, rules.turn - taken)));
            taken += some;
            if (!a->stuck.empty()) {
                continue;                               // it keeps its place, for the next open
            }
            if (!is_ready.contains(n)) {                // else it wrote to itself
                a->place = 0;
                touch(*a);                              // it may have had nothing, and not have been loaded
                if (a->waits()) {
                    make_ready(*a);
                }
            }
        }
        slow = std::chrono::steady_clock::now() - began > LONG;
        return taken;
    }

    // The new entries, what goes out, and the states that are due, or all.
    // `logged`: a turn of the log. The store has each of them, also one that changed nothing: what is read from the store when this server begins to lead
    // is the state after the last one.
    Expected<void> commit(bool all, bool logged = false)
    {
        if (all) {
            for (const auto& [n, a]: live) {
                if (a->took > 0 || a->row_at) {
                    touch(*a);
                }
            }
        }
        size_t over = live.size() > settings.loaded ? live.size() - settings.loaded : 0;
        size_t heavy = 0;
        std::chrono::steady_clock::time_point now;
        if (settings.memory && held > settings.memory && (!settings.together || settings.together->bytes.load(std::memory_order_relaxed) > settings.together->most)) {
            heavy = held - settings.memory;
            now = std::chrono::steady_clock::now();
        }
        for (auto it = used.begin(); (over > 0 || heavy > 0) && it != used.end(); ++it) {
            Live& a = **it;
            if (over == 0 && now - a.busy < settings.stays * int64_t(a.weighs)) {
                continue;
            }
            if (!a.waits() && a.stuck.empty()) {
                a.leaves = true;
                touch(a);
                over -= over > 0;
                heavy -= std::min(heavy, a.weighs);
            }
        }
        LOGOS_TRY_VOID(shorten());
        std::vector<std::pair<Live*, Row>> rows;
        bool writes = logged || !list_change.aside.empty() || (all && since_point > 0) || !gone.empty() || !links_now.empty() || !callers_now.empty() || !callers_gone.empty() || last_actor != actors_written || !new_told.empty() || new_former || walk_written != std::pair(walked, walk);
        for (Live* const a: touched) {
            a->keeps = a->took > 0 && a->body && (all || a->leaves || a->frees || a->crossed || a->took >= settings.keep_entries || a->took_bytes >= settings.keep_bytes);
            Row row = a->row;
            row.said = a->said;
            row.reached = a->reached();
            row.place = a->place;
            row.given = a->seen;
            row.stuck = a->stuck;
            if (a->stuck.empty()) {                 // else it is as it was, for the next open
                row.wake = a->wake;
                row.asks = a->asks;
                const auto it = crossing.find(a->number);
                row.crosses = it == crossing.end() ? 0 : it->second;
            }
            // One of format 2 stays one till it took all that it had then.
            row.old = a->row.old && a->reached() < a->behind;
            if (a->keeps) {
                row.done = a->reached();
                row.time = a->entries[a->took - 1].time;
                row.type = a->type;
                row.seen = a->met;
            }
            if (a->is_new || row != a->row || (a->row_at && row_aside(*a, all))) {
                rows.emplace_back(a, std::move(row));
                writes = true;
            }
            const size_t from = a->keeps ? a->took : 0;
            writes = writes || std::ranges::any_of(a->entries.begin() + ptrdiff_t(from), a->entries.end(), [](const Held& e) { return !e.written; });
        }
        if (rules.refused_kept && !bad.add.empty() && bad.last + bad.add.size() > rules.refused_kept) {
            bad.take = std::max(bad.take, bad.last + bad.add.size() - rules.refused_kept);
        }
        for (const Own* const q: {&out, &bad}) {
            writes = writes || !q->add.empty() || std::min(q->take, q->last) > q->done;
        }
        if (writes) {
            plan_list(all, rows);
            const auto now = std::chrono::steady_clock::now();
            const bool point = log ? all || since_point >= settings.point_bytes || now - last_point >= settings.point_time : settings.durable;
            LOGOS_TRY_VOID(change([&](auto& txn) -> Expected<void> {
                txn.set_consistency_point(point ? ConsistencyPoint::YES : log ? ConsistencyPoint::NO : ConsistencyPoint::AUTO);
                const auto actors = find<Values>(txn, id_of(ACTORS, side));
                const auto queues = find<Values>(txn, id_of(QUEUES, side));
                const auto states = find<Values>(txn, id_of(STATES, side));
                LOGOS_TRY_VOID(write(*actors, *queues, *states, rows));
                return write_list(txn);
            }));
            stats.commits++;
            settle_list();
            last_commit.reset();
            stored = log ? log->index() : 0;
            if (log && point) {
                log->point(log->state());
                since_point = 0;
                last_point = now;
                stats.points++;
            }
        }
        settle(rows);
        return {};
    }

    static void put(Ctr& ctr, const UUID& k, std::span<const uint8_t> v) { ctr.upsert(k, Span<const uint8_t>(v.data(), v.size())); }

    Expected<void> write(Ctr& actors, Ctr& queues, Ctr& states, const std::vector<std::pair<Live*, Row>>& rows)
    {
        for (const auto& [a, row]: rows) {
            if (a->keeps) {
                if (a->went_over) {             // the state is of the former type
                    LOGOS_TRY_VOID(catch_as_error([&] { states.remove_all(key(a->number, 0), key(a->number + 1, 0)); }));
                }
                ActorShelf shelf(states, a->number);
                LOGOS_TRY_VOID(a->body->write(shelf));
            }
        }
        return catch_as_error([&] {
            for (const auto& [a, row]: rows) {
                if (a->keeps && std::ranges::any_of(a->entries | std::views::take(a->took), [](const Held& e) { return e.stored && !e.at; })) {
                    queues.remove_all(key(a->number, 0), key(a->number, row.done + 1));
                }
            }
            for (const auto& [k, v]: list_change.rows_into_tree) {
                put(actors, k, v);
            }
            for (const auto& [k, v]: list_change.into_tree) {
                put(queues, k, v);
            }
            for (const uint64_t n: gone) {
                for (Ctr* const ctr: {&actors, &queues, &states}) {
                    ctr->remove_all(key(n, 0), key(n + 1, 0));
                }
            }
            for (const Own* const q: {&out, &bad}) {
                const uint64_t n = q == &out ? OUT : REFUSED, done = std::min(q->take, q->last);
                if (done > q->done) {
                    queues.remove_all(key(n, 0), key(n, done + 1));
                    PackWriter w;
                    w.number(done);
                    put(actors, key(n, 0), w.out);
                }
                uint64_t number = q->last;
                for (const Bytes& v: q->add) {
                    put(queues, key(n, ++number), v);
                }
            }
            for (const auto& [shard, number]: links_now) {
                PackWriter w;
                w.number(number);
                put(actors, key(LINKS + shard, 0), w.out);
            }
            for (const uint64_t n: callers_now) {
                put(actors, key(CALLERS, n), callers.at(n).bytes());
            }
            for (const uint64_t n: callers_gone) {
                actors.remove_all(key(CALLERS, n), key(CALLERS, n + 1));
            }
            put(actors, key(SELF, 0), own_row(last_actor, time, places, bad.take, log ? std::optional(LogState{log->state(), true, false, made}) : std::nullopt));
            for (const Told& t: new_told) {
                PackWriter w;
                w.text(t.type);
                put(actors, key(TOLD, t.number), w.out);
            }
            for (const uint64_t n: old_told) {
                actors.remove_all(key(TOLD, n), key(TOLD, n + 1));
            }
            if (walk_written != std::pair(walked, walk)) {
                PackWriter w;
                w.number(walked);
                w.number(walk.value_or(0));
                put(actors, key(TOLD, 0), w.out);
            }
            if (new_former) {
                PackWriter w;
                for (const std::string& type: former) {
                    w.text(type);
                }
                put(actors, key(TOLD, FORMER), w.out);
            }
        });
    }
    // What the store has of the log, if the shard has one; `made`: the log is there.
    struct LogState {
        replication::State state;
        bool made{}, taken{};           // `taken`: the state is another server's, and nothing was written since it came
        uint64_t sum{};                 // `made` of the last turn: after a crash it may be the state of the last point that differs
    };
    // `forget`: the refused entries that go with the next commit.
    static Bytes own_row(uint64_t last_actor, int64_t time, uint64_t places, uint64_t forget, const std::optional<LogState>& log)
    {
        PackWriter w;
        w.number(FORMAT);
        w.number(last_actor);
        w.fixed(uint64_t(time));
        w.number(places);
        w.number(forget);
        w.byte(log ? log->taken ? 3 : log->made ? 2 : 1 : 0);
        if (log) {
            const auto& [index, term, at] = log->state;
            w.number(index);
            w.number(term);
            w.number(at.index);
            for (const auto* const ids: {&at.members.voters, &at.members.learners}) {
                w.number(ids->size());
                for (const uint64_t id: *ids) {
                    w.number(id);
                }
            }
            w.fixed(log->sum);
        }
        return std::move(w.out);
    }
    static Expected<std::optional<LogState>> log_state(const Last& last)
    {
        Bytes buf;
        std::optional<LogState> log;
        LOGOS_TRY_VOID(catch_as_error([&]() -> Expected<void> {
            const auto cur = ctr::lower_bound(*last.ctrs[ACTORS], key(SELF, 0));
            LOGOS_TRY(log, log_state(cur && UUID(cur.key()) == key(SELF, 0) ? entry_bytes(cur, buf) : std::span<const uint8_t>(), 0));
            return {};
        }));
        return log;
    }
    static Expected<std::optional<LogState>> log_state(std::span<const uint8_t> v, uint64_t index)
    {
        std::optional<LogState> log;
        PackReader r(v);
        const uint64_t format = r.number();
        (void)r.number();
        if (r.ok && format > FORMAT_OLDEST && format <= FORMAT) {           // else start() says what is to be said
            (void)r.fixed();
            (void)r.number();
            (void)r.number();
            if (const uint8_t has = r.byte()) {
                log.emplace();
                log->made = has >= 2;
                log->taken = has == 3;
                log->state.index = r.number();
                log->state.term = r.number();
                log->state.members.index = r.number();
                for (auto* const ids: {&log->state.members.members.voters, &log->state.members.members.learners}) {
                    ids->resize(r.count());
                    for (auto& id: *ids) {
                        id = r.number();
                    }
                }
                log->sum = r.more() ? r.fixed() : 0;
            }
        }
        return r.ok ? Expected<std::optional<LogState>>(std::move(log)) : damaged("own row", index);
    }

    // All of it is in the store.
    void settle(std::vector<std::pair<Live*, Row>>& rows)
    {
        for (auto& [a, row]: rows) {
            a->row = std::move(row);
            a->is_new = a->writes_row = false;
            if (a->keeps) {
                a->body->done(true);
                a->entries.erase(a->entries.begin(), a->entries.begin() + ptrdiff_t(a->took));
                a->took = 0;
                a->took_bytes = 0;
                a->crossed = a->went_over = false;
                stats.states++;
            }
        }
        for (Live* const a: std::exchange(touched, {})) {
            a->touched = a->keeps = a->frees = false;
            for (Held& e: a->entries) {
                e.stored = e.written = true;
            }
            if (a->leaves) {
                a->leaves = false;
                weigh(*a, 0);
                remember(*a);
                used.erase(a->used);
                live.erase(a->number);                  // its time in wakes stays
            }
        }
        gone.clear();
        for (const auto& [shard, number]: std::exchange(links_now, {})) {
            links[shard] = number;
        }
        for (const uint64_t n: std::exchange(callers_now, {})) {
            callers.at(n).over = callers.at(n).last;
        }
        callers_gone.clear();
        actors_written = last_actor;
        new_told.clear();
        old_told.clear();
        walk_written = {walked, walk};
        new_former = false;
        for (Own* const q: {&out, &bad}) {
            q->done = std::max(q->done, std::min(q->take, q->last));
            q->last += q->add.size();
            q->add.clear();
        }
    }
};

Shard::Shard(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
Shard::~Shard() noexcept = default;

namespace {

SWMRParams store_params(const Shard::Settings& settings, SWMRParams params = SWMRParams())
{
    params.cache_size(settings.cache_mb << 20);
    if (settings.two_flushes) {
        params.single_flush(false);
    }
    return params;
}

Expected<void> begin(const Shard::Settings& settings)
{
    static std::once_flag init;
    std::call_once(init, [] { InitMemoriaExplicit(); });

    if (settings.shards > uint64_t{1} << SHARD_BITS || settings.index >= settings.shards || !settings.turn || !settings.keep_entries || !settings.follow) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a shard's index is below {}, and its turn, keep_entries and follow are not 0",
                          std::min(settings.shards, uint64_t{1} << SHARD_BITS));
    }
    return {};
}

}

Expected<std::unique_ptr<Shard>> Shard::open(store::BlockDevicePtr device, bool fresh, const Settings& settings, Maker maker, store::BlockDevicePtr log)
{
    LOGOS_TRY_VOID(begin(settings));
    if (settings.log && !log) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a shard with a log needs a device for it");
    }
    auto impl = std::make_unique<Impl>();
    impl->settings = settings;
    impl->last_point -= settings.point_time * settings.index / settings.shards;
    impl->maker = std::move(maker);
    const std::string name = device->describe();
    const auto params = store_params(settings);
    LOGOS_TRY_VOID(catch_as_error([&] { impl->store = fresh ? create_oltp_store(std::move(device), params) : open_oltp_store(std::move(device), params); }));
    return start(std::move(impl), name, [&](bool) -> Expected<store::BlockDevicePtr> { return std::move(log); });
}

Expected<std::unique_ptr<Shard>> Shard::open(const std::string& path, const Settings& settings, Maker maker)
{
    LOGOS_TRY_VOID(begin(settings));
    auto impl = std::make_unique<Impl>();
    impl->settings = settings;
    impl->maker = std::move(maker);
    std::error_code ec;
    const bool there = std::filesystem::exists(path, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
    }
    if (there) {
        LOGOS_TRY(const bool ours, catch_as_error([&] { return is_oltp_store(U8String(path)); }));
        if (!ours) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not a shard of actors", path);
        }
    }
    LOGOS_TRY_VOID(catch_as_error([&] {
        impl->store = there ? open_oltp_store(U8String(path), store_params(settings)) : create_oltp_store(U8String(path), store_params(settings, SWMRParams(4)));
    }));
    return start(std::move(impl), path, [&](bool fresh) -> Expected<store::BlockDevicePtr> {
        LOGOS_TRY(store::BlockDevicePtr log, store::FileDevice::open(path + ".log", {.create = fresh, .initial_size = fresh ? LOG_SIZE : 0}));
        return log;
    });
}

Expected<std::unique_ptr<Shard>> Shard::start(std::unique_ptr<Impl> impl, const std::string& path, const std::function<Expected<store::BlockDevicePtr>(bool)>& log)
{
    LOGOS_TRY_VOID(catch_as_error([&] {
        impl->store->set_async(!impl->settings.durable);
        impl->store_loss = impl->store->dropped_point().to_std_string();
    }));
    replication::Group::Settings group{.cache_mb = impl->settings.log_cache_mb};
    if (const auto& others = impl->settings.others) {
        group.id = others->self;
        group.voters = others->servers;
        group.joins = others->joins;
        group.send = others->send;
        group.keep = others->keep;
        group.keep_bytes = others->keep_bytes;
        group.message_bytes = others->message_bytes;
        group.states = &impl->states;
        group.chance = others->chance;
        group.tick = others->tick;
    }
    LOGOS_TRY(const auto names, catch_as_error([&] { return impl->store->open()->container_names(); }));
    if (names.empty()) {                // new, or its maker stopped before the first commit
        LOGOS_TRY_VOID(impl->change([&](auto& txn) {
            txn.set_consistency_point(ConsistencyPoint::YES);
            memoria::create<EntryLog>(txn, EntryLog(), list_of(0));
            impl->has_list = true;
            for (uint64_t i = 0; i < CONTAINERS; i++) {
                const auto ctr = memoria::create<Values>(txn, Values(), id_of(i, 0));
                if (i == ACTORS) {
                    Impl::put(*ctr, key(SELF, 0), Impl::own_row(FIRST_ACTOR - 1, std::numeric_limits<int64_t>::min(), 0, 0,
                        impl->settings.log ? std::optional(Impl::LogState{replication::Group::first_state(group), false}) : std::nullopt));
                    if (group.joins) {
                        Impl::put(*ctr, key(SELF, USELESS), std::span(reinterpret_cast<const uint8_t*>(NEW.data()), NEW.size()));
                    }
                }
            }
        }));
    }
    else if (!std::ranges::all_of(names, [](const CtrID& name) { return side_of(name).has_value(); })) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with something else in it, not a shard of actors", path);
    }
    else {
        LOGOS_TRY_VOID(impl->find_side(names));
    }
    auto st = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(impl->read(ACTORS));
        LOGOS_TRY(const auto has, Impl::log_state(*impl->last_commit));
        if (!has) {
            return impl->start(true);
        }
        // The log is durable before the commit that says so begins. Where the store left that commit the log is there, and may have turns.
        impl->stored = has->state.index;
        const bool make_log = !has->made && (names.empty() || impl->store_loss.empty());
        LOGOS_TRY(auto device, log(make_log));
        if (!device) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the shard has a log, and is opened without it");
        }
        impl->had = impl->last = has->state.index;
        group.taken = has->taken;
        LOGOS_TRY(impl->log, replication::Group::open(std::move(device), make_log, has->state, group));
        if (!has->made) {
            // From here on a log that is not there is an error.
            LOGOS_TRY_VOID(impl->change([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                const auto actors = find<Values>(txn, id_of(ACTORS, impl->side));
                Impl::put(*actors, key(SELF, 0), Impl::own_row(FIRST_ACTOR - 1, std::numeric_limits<int64_t>::min(), 0, 0, Impl::LogState{has->state, true}));
            }));
            impl->last_commit.reset();
        }
        // The only voter leads at once, unless its log lost its end: then the last one that had a vote beside it is asked.
        if (!impl->log->only_voter() || !impl->log->leads()) {
            impl->leading = false;                          // it asks the others first: progress()
            LOGOS_TRY_VOID(impl->each(ACTORS, SELF, USELESS, [&](uint64_t, std::span<const uint8_t> v) -> Expected<bool> {
                impl->useless.assign(v.begin(), v.end());
                return false;
            }));
            if (!impl->useless.empty()) {
                impl->log->want_state(true);
                return {};
            }
            auto good = impl->start(false);
            return good || impl->log->only_voter() || error_code(good.error()) != ErrorCode::CORRUPT_DATA ? std::move(good) : impl->is_useless(to_string(good.error()));
        }
        LOGOS_TRY(const auto more, impl->log->peek());
        if (more) {
            LOGOS_TRY_VOID(impl->start(false));
            LOGOS_TRY_VOID(impl->run_log(true));
        }
        return impl->begin_to_lead();
    }();
    if (!st) {
        return make_error(error_code(st.error()), "{}: {}", path, st.error().message());
    }
    return std::unique_ptr<Shard>(new Shard(std::move(impl)));
}

uint64_t Shard::reserve(uint64_t n) noexcept
{
    const uint64_t first = impl_->last_actor + 1;
    impl_->last_actor += n;                 // the next commit writes it
    impl_->note({.is = turn_log::Is::RESERVE, .number = n});
    return actor_of(impl_->settings.index, first);
}

Expected<uint64_t> Shard::make(std::string_view type)
{
    Impl& s = *impl_;
    LOGOS_TRY_VOID(s.whole());
    const uint64_t actor = actor_of(s.settings.index, s.last_actor + 1);
    LOGOS_TRY_VOID(s.make(type, actor));
    s.last_actor++;
    s.note({.is = turn_log::Is::RESERVE, .number = 1});
    s.note({.is = turn_log::Is::MAKE, .actor = number_of(actor), .text = type});
    return actor;
}

Expected<void> Shard::make(std::string_view type, uint64_t actor)
{
    Impl& s = *impl_;
    LOGOS_TRY_VOID(s.whole());
    const uint64_t n = number_of(actor);
    if (shard_of(actor) != s.settings.index || n < FIRST_ACTOR || n > s.last_actor) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the number {} was not reserved for an actor here", actor);
    }
    LOGOS_TRY(const Live* const there, s.actor(n));
    if (there || s.gone.contains(n)) {
        return make_error(ErrorCode::CONFLICT, "there is an actor {} already", actor);
    }
    LOGOS_TRY_VOID(s.make(type, actor));
    s.note({.is = turn_log::Is::MAKE, .actor = n, .text = type});
    return {};
}

Expected<void> Shard::unmake(uint64_t actor)
{
    Impl& s = *impl_;
    LOGOS_TRY_VOID(s.whole());
    const uint64_t n = number_of(actor);
    LOGOS_TRY(Live* const a, shard_of(actor) == s.settings.index ? s.actor(n) : Expected<Live*>(nullptr));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    s.unmake(*a);
    s.note({.is = turn_log::Is::UNMAKE, .actor = n});
    return {};
}

Expected<void> Shard::send(uint64_t actor, Bytes message, bool in_any_case)
{
    Impl& s = *impl_;
    LOGOS_TRY_VOID(s.whole());
    LOGOS_TRY(Live* const a, s.asked_for(actor));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    if (!in_any_case && a->entries.size() - a->took + a->coming >= s.settings.longest) {
        return make_error(ErrorCode::OUT_OF_SPACE, "{} messages wait for the actor {}, and no more are taken", s.settings.longest, actor);
    }
    a->coming++;
    s.note({.is = turn_log::Is::SEND, .actor = number_of(actor), .bytes = message});
    s.coming.push_back({number_of(actor), std::move(message)});
    return {};
}

Expected<uint64_t> Shard::room(uint64_t actor)
{
    Impl& s = *impl_;
    LOGOS_TRY(const Live* const a, s.asked_for(actor));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    const size_t waits = a->entries.size() - a->took + a->coming;
    return waits < s.settings.longest ? s.settings.longest - waits : 0;
}

Expected<std::string> Shard::type(uint64_t actor)
{
    LOGOS_TRY(const Live* const a, impl_->asked_for(actor));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    return a->type;
}

void Shard::follow(std::string_view type)
{
    impl_->follow(type);
    impl_->note({.is = turn_log::Is::FOLLOW, .text = type});
}

Expected<void> Shard::bring(uint64_t actor)
{
    LOGOS_TRY(Live* const a, impl_->asked_for(actor));
    if (a) {
        const uint64_t last = a->last();
        impl_->bring(*a);
        if (a->last() != last) {
            impl_->note({.is = turn_log::Is::BRING, .actor = a->number});
        }
    }
    return {};
}

bool Shard::following() const noexcept { return impl_->walk || !impl_->crossing.empty(); }

const std::map<std::string, uint64_t, std::less<>>& Shard::types() const noexcept { return impl_->types; }

std::map<std::string, std::string, std::less<>> Shard::told() const
{
    std::map<std::string, std::string, std::less<>> all;
    for (const auto& [kind, list]: impl_->told) {
        all.emplace(kind, list.back().type);
    }
    return all;
}

uint64_t Shard::received(uint64_t shard) const noexcept
{
    for (const auto* const l: {&impl_->links_now, &impl_->links}) {
        if (const auto it = l->find(shard); it != l->end()) {
            return it->second;
        }
    }
    return 0;
}

uint64_t Shard::let_go() const noexcept { return impl_->out.done; }

uint64_t Shard::forward(uint64_t actor, Bytes message, std::string_view type)
{
    impl_->note({.is = turn_log::Is::FORWARD, .actor = actor, .text = type, .bytes = message});
    return impl_->forward(actor, message, type);
}

void Shard::lose(uint64_t actor, int64_t now, std::string_view why, std::span<const uint8_t> message)
{
    const int64_t time = std::max(impl_->time, now);
    impl_->refuse(actor, 0, time, why, message);
    impl_->note({.is = turn_log::Is::LOSE, .actor = actor, .number = uint64_t(time), .text = why, .bytes = message});
}

Expected<bool> Shard::receive(uint64_t shard, uint64_t number, uint64_t actor, Bytes message, std::string_view type)
{
    Impl& s = *impl_;
    LOGOS_TRY_VOID(s.whole());
    if (shard >> SHARD_BITS || shard_of(actor) != s.settings.index) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a message of the shard {} for the actor {} came to the shard {}", shard, actor, s.settings.index);
    }
    const auto now = s.links_now.find(shard);
    const auto was = s.links.find(shard);
    if (number <= (now != s.links_now.end() ? now->second : was != s.links.end() ? was->second : 0)) {
        return false;
    }
    if (!type.empty()) {
        if (auto st = make(type, actor); !st) {
            lose(actor, s.time, st.error().message(), message);
            s.links_now[shard] = number;
            s.note({.is = turn_log::Is::LINK, .actor = shard, .number = number});
            return true;
        }
    }
    s.links_now[shard] = number;
    s.note({.is = turn_log::Is::LINK, .actor = shard, .number = number});
    s.note({.is = turn_log::Is::SEND, .actor = number_of(actor), .bytes = message});
    s.coming.push_back({number_of(actor), std::move(message)});
    return true;
}

Expected<size_t> Shard::turn(int64_t now)
{
    LOGOS_TRY_VOID(impl_->whole());
    auto n = impl_->turn(now);
    return n ? std::move(n) : impl_->undone(std::move(n.error()));
}

Expected<Shard::Went> Shard::hear(const replication::Message& message)
{
    LOGOS_TRY_VOID(impl_->sound());
    if (!impl_->log) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a message for a shard that has no log");
    }
    return impl_->went(impl_->log->hear(message));
}

Expected<Shard::Went> Shard::tick()
{
    LOGOS_TRY_VOID(impl_->sound());
    impl_->remove_leftover();
    return impl_->log ? impl_->went(impl_->log->tick()) : Went{};
}

bool Shard::leads() const noexcept { return impl_->leading; }
uint64_t Shard::leader() const noexcept { return !impl_->log ? 0 : impl_->log->leader(); }
uint64_t Shard::done() const noexcept { return impl_->log ? impl_->log->index() : 0; }
const std::string& Shard::useless() const noexcept { return impl_->useless; }
void Shard::ask_for_state(bool ask) noexcept
{
    if (!impl_->useless.empty()) {
        impl_->log->want_state(ask);
    }
}
bool Shard::under_way() const noexcept { return impl_->waits != Impl::Waits::NOTHING; }

Shard::Fate Shard::fate() const noexcept
{
    using enum replication::Group::Fate;
    const auto fate = impl_->log && impl_->asked.index ? impl_->log->fate(impl_->asked) : THERE;
    return fate == OPEN ? Fate::OPEN : fate == THERE ? Fate::THERE : Fate::GONE;
}

Expected<void> Shard::hand_over(uint64_t to)
{
    LOGOS_TRY_VOID(impl_->whole());
    if (!impl_->log) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the shard {} has no log, and no other server has it", impl_->settings.index);
    }
    return impl_->log->hand_over(to);           // it writes nothing
}
uint64_t Shard::hands_to() const noexcept { return impl_->log ? impl_->log->hands_to() : 0; }
std::optional<uint64_t> Shard::lacks(uint64_t server, bool soon) { return impl_->log ? impl_->log->lacks(server, soon) : std::nullopt; }
std::vector<uint64_t> Shard::voters() const { return impl_->log ? impl_->log->members().voters : std::vector<uint64_t>(); }
std::vector<uint64_t> Shard::learners() const { return impl_->log ? impl_->log->members().learners : std::vector<uint64_t>(); }
bool Shard::out() const noexcept
{
    return impl_->log && impl_->settings.others && !impl_->log->members().voters.empty() && !impl_->log->members().has(impl_->settings.others->self);
}
bool Shard::changed() const noexcept { return !impl_->log || impl_->log->changed(); }

Expected<void> Shard::change(replication::Change what, uint64_t server)
{
    LOGOS_TRY_VOID(impl_->whole());
    if (!impl_->log || !impl_->settings.others) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no other server can have the shard {}", impl_->settings.index);
    }
    const replication::Members before = impl_->log->members();
    auto st = impl_->log->change(what, server);
    if (!st && impl_->log->members() != before) {           // else nothing was done
        return impl_->undone(std::move(st.error()));
    }
    return st;
}

Expected<Shard::Round> Shard::ask_round()
{
    LOGOS_TRY_VOID(impl_->sound());
    if (!impl_->leading) {
        return make_error(ErrorCode::REFUSED, "this server does not lead the shard {}, {} does", impl_->settings.index, leader());
    }
    if (!impl_->log) {
        return Round{};
    }
    auto r = impl_->log->ask_round();
    if (r) {
        return Round{r->number, r->term};
    }
    return error_code(r.error()) == ErrorCode::REFUSED ? std::unexpected(std::move(r.error())) : impl_->undone(std::move(r.error()));
}
// Nothing changes the state between this and whoever looks at it: they are of one thread.
bool Shard::leads_surely() const noexcept
{
    if (!impl_->log) return true;
    const replication::Proof& proof = impl_->log->proof();
    return impl_->leading && proof.holds(impl_->log->term(), proof.now());
}

bool Shard::is_there(const Round& round) const noexcept { return !impl_->log || impl_->log->is_there({round.number, round.term}); }

uint64_t Shard::new_caller() noexcept
{
    const uint64_t number = number_of(reserve(1));      // never given again
    impl_->new_caller(number);
    impl_->note({.is = turn_log::Is::CALLER, .actor = number});
    return number;
}

Shard::Call Shard::call(uint64_t caller, uint64_t number) const noexcept
{
    const auto it = impl_->callers.find(caller);
    if (it == impl_->callers.end()) {
        return Call::UNKNOWN;
    }
    const Caller& c = it->second;
    return number > c.last + 1 ? Call::EARLY : number > c.last ? Call::NEXT : number > c.over ? Call::WAITS : Call::DONE;
}

void Shard::called(uint64_t caller, uint64_t number, uint64_t has, Bytes answer)
{
    PackWriter w;
    w.number(std::min(has, number - 1));
    put_rest(w, answer);
    if (impl_->call_done(caller, number, w.out)) {         // else it was not the NEXT one
        impl_->note({.is = turn_log::Is::CALLED, .actor = caller, .number = number, .bytes = w.out});
    }
}

Bytes Shard::answer(uint64_t caller, uint64_t number) const
{
    const auto c = impl_->callers.find(caller);
    if (c == impl_->callers.end()) {
        return {};
    }
    const auto a = c->second.answers.find(number);
    return a == c->second.answers.end() ? Bytes() : a->second;
}

std::vector<std::string> Shard::callers() const
{
    std::vector<std::string> all;
    for (const auto& [n, c]: impl_->callers) {
        std::string line = std::format("{}: {} {} {}", n, c.last, c.has, c.time);
        for (const auto& [number, a]: c.answers) {
            line += std::format(" {}={}", number, std::string(a.begin(), a.end()));
        }
        all.push_back(std::move(line));
    }
    return all;
}

const std::string& Shard::broken() const noexcept { return impl_->broken; }

uint64_t Shard::tried() const noexcept { return impl_->tried; }

bool Shard::has(uint64_t entry) const noexcept { return entry && (entry <= impl_->had || std::ranges::find(impl_->ran, entry) != impl_->ran.end()); }

uint64_t Shard::last() const noexcept { return impl_->last; }

bool Shard::logged() const noexcept { return bool(impl_->log); }

const std::string& Shard::loss() const noexcept
{
    return impl_->log ? impl_->log->loss() : impl_->store_loss;
}

size_t Shard::next_bytes() const noexcept { return impl_->calls.bytes(); }
bool Shard::busy() const noexcept
{
    return impl_->has_to_do() || !impl_->touched.empty();
}

std::optional<int64_t> Shard::wake() const noexcept
{
    auto t = impl_->wakes.empty() ? std::nullopt : std::optional(impl_->wakes.begin()->first);
    if (!impl_->try_again.empty()) [[unlikely]] {
        if (const auto a = impl_->next_try()) {
            t = t ? std::min(*t, *a) : *a;
        }
    }
    return t;
}

Expected<void> Shard::keep()
{
    LOGOS_TRY_VOID(impl_->sound());
    if (!useless().empty()) {
        return {};
    }
    if (impl_->called || under_way()) {
        return make_error(ErrorCode::CONFLICT, "the shard was given something since its last turn, and has to have one before its actors are kept");
    }
    auto st = impl_->commit(true);
    return st ? std::move(st) : impl_->undone(std::move(st.error()));
}

Expected<void> Shard::look(uint64_t actor, const std::function<void(Body&)>& fn)
{
    Impl& s = *impl_;
    if (!useless().empty()) {
        return make_error(ErrorCode::REFUSED, "the state of the shard {} is of no use on this server: {}", s.settings.index, useless());
    }
    LOGOS_TRY(Live* const a, s.asked_for(actor));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    // Those that the store had may have been taken before it was closed.
    auto st = [&]() -> Expected<void> {
        if (!a->body && a->stuck.empty() && (a->unread.empty() || !s.log)) {
            LOGOS_TRY(a->unread, s.load(*a));
        }
        while (a->row.old && a->body && a->reached() < a->behind) {
            LOGOS_TRY_VOID(s.take(*a, size_t(a->behind - a->reached())));
        }
        return {};
    }();
    if (!st) {
        return s.log ? s.or_elsewhere(std::move(st)) : s.undone(std::move(st.error()));      // a look is no turn
    }
    if (!a->body) {
        return make_error(ErrorCode::CORRUPT_DATA, "the actor {} cannot be read: {}", actor, a->stuck.empty() ? a->unread : a->stuck);
    }
    fn(*a->body);
    return {};
}

Expected<void> Shard::actors(const std::function<bool(uint64_t, std::string_view)>& fn)
{
    return impl_->each_row(FIRST_ACTOR, [&](uint64_t n, const Row& row) -> Expected<bool> {
        return impl_->gone.contains(n) || fn(actor_of(impl_->settings.index, n), row.type);
    });
}

Expected<void> Shard::outgoing(uint64_t after, const std::function<bool(const Out&)>& fn)
{
    return impl_->each(QUEUES, OUT, std::max(after, impl_->out.done) + 1, [&](uint64_t number, std::span<const uint8_t> v) -> Expected<bool> {
        PackReader r(v);
        const uint64_t from = r.number(), to = r.number();
        const std::string_view type = from == MAKER ? std::string_view(r.text()) : std::string_view();
        if (!r.ok) {
            return damaged("outgoing message", number);
        }
        return fn({number, from == MAKER ? OUTSIDE : from, to, rest_of(r, v), type});
    });
}

void Shard::taken(uint64_t up_to) noexcept
{
    up_to = std::min(up_to, impl_->out.last);
    if (up_to > impl_->out.take) {
        impl_->out.take = up_to;
        impl_->note({.is = turn_log::Is::TAKEN, .number = up_to}, false);
    }
}

Expected<void> Shard::refused(const std::function<bool(const Refused&)>& fn)
{
    return impl_->each(QUEUES, REFUSED, std::max(impl_->bad.done, impl_->bad.take) + 1, [&](uint64_t number, std::span<const uint8_t> v) -> Expected<bool> {
        PackReader r(v);
        const uint64_t actor = r.number(), entry = r.number();
        const int64_t time = get_int(r);
        const auto why = r.text();
        if (!r.ok) {
            return damaged("refused message", number);
        }
        return fn({number, actor, entry, time, why, rest_of(r, v)});
    });
}

void Shard::forget_refused(uint64_t up_to) noexcept
{
    up_to = std::min(up_to, impl_->bad.last);
    if (up_to > impl_->bad.take) {
        impl_->bad.take = up_to;
        impl_->note({.is = turn_log::Is::FORGET, .number = up_to}, false);
    }
}

std::vector<std::pair<uint64_t, std::string>> Shard::stuck() const
{
    std::vector<std::pair<uint64_t, std::string>> all;
    for (const auto& [n, a]: impl_->live) {
        if (const std::string& why = a->stuck.empty() ? a->unread : a->stuck; !why.empty()) {
            all.emplace_back(actor_of(impl_->settings.index, n), why);
        }
    }
    std::ranges::sort(all);
    return all;
}

Expected<void> Shard::check() { return impl_->check_list(); }

Shard::Stats Shard::stats() const noexcept
{
    Stats st = impl_->stats;
    st.loaded = impl_->live.size();
    st.bytes = impl_->held;
    st.leftover = impl_->leftover.size();
    st.listed = impl_->list_bytes;
    if (impl_->log) {
        st.logged = impl_->log->end() - impl_->log->begin();
    }
    return st;
}

}
