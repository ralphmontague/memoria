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
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/circuit/packed.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/memoria.hpp>
#include <memoria/memoria_app_init.hpp>

#include <algorithm>
#include <deque>
#include <filesystem>
#include <list>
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
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Store = IOLTPStore<CoreApiProfile>;

// Raised by hand when the values are others: such a store is refused.
// Format 2 is read too: its rows end before `reached`, and its shard's own row before the time.
constexpr uint64_t FORMAT = 3, FORMAT_BEFORE = 2;

enum Of: uint64_t { ACTORS, QUEUES, STATES, CONTAINERS };

CtrID id_of(uint64_t which)
{
    CtrID id(1, 0x4d41, 0x4143, which + 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}

// The numbers in a shard that are no actors: its two queues, itself, the types that it was told, and what it took from other shards.
constexpr uint64_t OUT = 0, REFUSED = 1, SELF = 2, TOLD = 3, LINKS = uint64_t{1} << SHARD_BITS, FIRST_ACTOR = 2 * LINKS;

// Actors' entries by a few each, so that one with many does not hold up the others.
constexpr size_t SLICE = 16;

// A turn of a shard with a log that took longer has an outcome in any case.
constexpr std::chrono::milliseconds LONG{100};

// A new log's file, at first.
constexpr uint64_t LOG_SIZE = 4 << 20;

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

struct Held {
    int64_t time;
    uint8_t is;
    Bytes bytes;
    bool stored;                        // it is in the store
    bool written;                       // and as it is here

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
    size_t weighs{};                    // of the body, as Impl::held has it
    std::chrono::steady_clock::time_point busy;    // when it last took something
    std::list<Live*>::iterator used;

    uint64_t last() const noexcept { return row.done + entries.size(); }
    uint64_t reached() const noexcept { return row.done + took; }
    bool waits() const noexcept { return took < entries.size(); }
};

UUID key(uint64_t hi, uint64_t lo) { return UUID::make(hi, lo); }

// An actor's part of the states.
class ActorShelf final: public circuit::Shelf {
public:
    ActorShelf(Ctr& ctr, uint64_t actor): ctr_(ctr), written_(&ctr), actor_(actor) {}
    ActorShelf(const Ctr& ctr, uint64_t actor): ctr_(ctr), actor_(actor) {}

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        Expected<void> st{};
        Bytes buf;
        LOGOS_TRY_VOID(catch_as_error([&] {
            for (auto cur = ctr::lower_bound(ctr_, at(from)); cur && cur.key() < at(to); cur.advance()) {
                auto more = fn(int64_t(UUID(cur.key()).lo() ^ SIGN), entry_bytes(cur, buf));
                if (!more) {
                    st = std::unexpected(std::move(more.error()));
                }
                if (!more || !*more) {
                    return;
                }
            }
        }));
        return st;
    }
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
    std::vector<uint64_t> ran;          // the turns after that
    // A turn is new; or it is one of the log's, and `outcome` is known; or it is the log's last one, and nobody knows.
    enum class Run { NEW, AGAIN, LAST } run{Run::NEW};
    turn_log::Outcome outcome;
    size_t met{};                       // so many of its steps, when it was known
    uint64_t since_point{};             // bytes of the log
    std::chrono::steady_clock::time_point last_point{std::chrono::steady_clock::now()};
    std::unordered_set<uint64_t> were_stuck;    // while the shard is opened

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

        explicit Last(Store& store): snapshot(store.open())
        {
            for (uint64_t i = 0; i < CONTAINERS; i++) {
                ctrs[i] = find<Values>(snapshot, id_of(i));
            }
        }
    };
    std::unique_ptr<Last> last_commit;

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

    Expected<const Ctr*> read(Of which)
    {
        if (!last_commit) {
            LOGOS_TRY(last_commit, catch_as_error([&] { return std::make_unique<Last>(*store); }));
        }
        return &*last_commit->ctrs[which];
    }

    // The entries with keys (hi, from) to (hi, end), while `fn` says true.
    Expected<void> each(Of which, uint64_t hi, uint64_t from, const std::function<Expected<bool>(uint64_t, std::span<const uint8_t>)>& fn)
    {
        LOGOS_TRY(const Ctr* const ctr, read(which));
        Expected<void> st{};
        Bytes buf;
        LOGOS_TRY_VOID(catch_as_error([&] {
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
        }));
        return st;
    }

    // ---- What the store has, at an open and after a turn that failed

    // `opened`: actors hear of it, and those that were stuck are tried once more. Not so before the turns of the log were run.
    Expected<void> start(bool opened)
    {
        for (const auto& [n, a]: live) {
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
            if (format == FORMAT) {
                time = int64_t(r.fixed());
                places = r.number();
                forget = r.number();
            }
            return r.ok ? Expected<bool>(false) : damaged("own row", settings.index);
        }));
        if (format != FORMAT && format != FORMAT_BEFORE) {
            return make_error(ErrorCode::UNSUPPORTED, "the shard was written in format {}, and this version of the program knows {}", format, FORMAT);
        }
        actors_written = last_actor;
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
                else if (n >= LINKS && n < FIRST_ACTOR) {
                    links[n - LINKS] = r.number();
                }
                else if (n >= FIRST_ACTOR) {
                    auto row = Row::of(bytes, n);
                    if (!row) {
                        st = std::unexpected(std::move(row.error()));
                        return;
                    }
                    types[row->type]++;
                    if (!row->stuck.empty()) {
                        if (!opened) {
                            continue;
                        }
                        were_stuck.insert(n);
                    }
                    if (row->wake) {
                        wakes.emplace(*row->wake, n);
                    }
                    if (row->asks && opened) {
                        opening.push_back(n);
                    }
                    if (row->place) {
                        places_of.emplace_back(row->place, n);
                    }
                    if (row->crosses) {
                        crossing[n] = row->crosses;
                    }
                    if (row->old) {
                        old.insert(n);
                    }
                }
                if (!r.ok) {
                    st = damaged("row", n);
                    return;
                }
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

    Expected<void> whole() const
    {
        return broken.empty() ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "the shard has to be opened again after an error: {}", broken);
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
        LOGOS_TRY(const Ctr* const ctr, read(ACTORS));
        Expected<void> st{};
        Bytes buf;
        LOGOS_TRY_VOID(catch_as_error([&] {
            auto cur = ctr::lower_bound(*ctr, key(next, 0));
            for (; cur && given < settings.follow && rows < settings.follow * 64; cur.advance(), rows++) {
                const uint64_t n = UUID(cur.key()).hi();
                const auto row = Row::of(entry_bytes(cur, buf), n);
                if (!row) {
                    st = damaged("row of the actor", n);
                    return;
                }
                next = n + 1;
                const auto in = live.find(n);           // it may know better than its row
                const std::string& type = in != live.end() ? in->second->type : row->type;
                const uint64_t seen = in != live.end() ? in->second->seen : row->given;
                if (const auto it = told.find(kind_of(type)); it != told.end() && it->second.back().number > seen) {
                    behind.push_back(n);
                    given++;
                }
            }
            over = !cur;
        }));
        LOGOS_TRY_VOID(std::move(st));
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
        bool there = false;
        LOGOS_TRY_VOID(each(ACTORS, n, 0, [&](uint64_t, std::span<const uint8_t> v) -> Expected<bool> {
            LOGOS_TRY(a->row, Row::of(v, n));
            there = true;
            return false;
        }));
        if (!there) {
            return nullptr;
        }
        LOGOS_TRY_VOID(each(QUEUES, n, a->row.done + 1, [&](uint64_t number, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            const uint8_t is = r.byte();
            const int64_t at = get_int(r);
            if (!r.ok || number != a->last() + 1) {
                return damaged("queue of the actor", n);
            }
            const auto bytes = rest_of(r, v);
            a->entries.push_back({at, is, Bytes(bytes.begin(), bytes.end()), true, true});
            return true;
        }));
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
        const std::string type = a.type;
        const auto made = [&]() -> Expected<void> {
            a.met = a.row.seen;
            a.crossed = a.went_over = false;
            set_type(a, a.row.type);
            LOGOS_TRY(a.body, maker(a.type, actor_of(settings.index, a.number)));
            LOGOS_TRY(const Ctr* const states, read(STATES));
            ActorShelf shelf(*states, a.number);
            LOGOS_TRY(const bool there, a.body->open(shelf));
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
        if (shard_of(m.to) >= settings.shards) {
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
                    break;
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
            || !new_told.empty() || !out.add.empty() || !bad.add.empty() || std::ranges::any_of(touched, &Live::is_new);
    }

    // A new turn: it is in the log before anything of it is done.
    Expected<size_t> turn(int64_t now)
    {
        tried = 0;
        if (log && (said || has_to_do() || (!wakes.empty() && wakes.begin()->first <= now))) {
            const auto bytes = calls.with({now, settings.turn, settings.follow, settings.refused_kept, settings.shards});
            tried = log->end();
            LOGOS_TRY(tried, log->add(turn_log::TURN, bytes));
            last = tried;
            since_point += bytes.size();
        }
        calls.clear();
        called = said = false;
        outcome = {};
        return work(now);
    }

    // The log's turns that the store does not have. What came of each is in the entry after it; the last one may have none.
    Expected<void> run_again()
    {
        while (true)
        {
            LOGOS_TRY(const auto e, log->next());
            if (!e) {
                break;
            }
            if (e->kind != turn_log::TURN) {
                return make_error(ErrorCode::CORRUPT_DATA, "the log's entry {} is of the kind {}, where a turn is to be", e->index, e->kind);
            }
            const uint64_t index = e->index;
            const Bytes bytes(e->bytes.begin(), e->bytes.end());
            since_point += bytes.size();
            LOGOS_TRY(const auto then, log->peek());
            run = then ? Run::AGAIN : Run::LAST;
            outcome = {};
            met = 0;
            last = index;
            ran.push_back(last);
            if (then && then->kind == turn_log::OUTCOME) {
                LOGOS_TRY(outcome, turn_log::Outcome::of(then->bytes));
                last = then->index;
                ran.push_back(last);
                LOGOS_TRY_VOID(log->next());
            }
            if (auto st = once_more(bytes); !st) {
                return make_error(error_code(st.error()), "the log's entry {}: {}", index, st.error().message());
            }
            stats.run_again++;
        }
        run = Run::NEW;
        return {};
    }
    Expected<void> once_more(std::span<const uint8_t> bytes)
    {
        LOGOS_TRY(auto t, turn_log::Turn::of(bytes));
        const Settings own = settings;
        settings.turn = size_t(t.head.turn);
        settings.follow = size_t(t.head.follow);
        settings.refused_kept = size_t(t.head.refused_kept);
        settings.shards = t.head.shards;
        auto st = [&]() -> Expected<void> {
            for (turn_log::Call c; t.next(c);) {
                LOGOS_TRY_VOID(call(c));
            }
            if (!t.ok()) {
                return make_error(ErrorCode::CORRUPT_DATA, "it is no turn");
            }
            called = said = false;
            LOGOS_TRY_VOID(work(t.head.now));
            if (run == Run::AGAIN && met != outcome.refused.size() + outcome.stopped.size()) {
                return make_error(ErrorCode::CORRUPT_DATA, "the first run of the turn refused {} entries and stopped {} actors, and another one came to {} of them",
                                  outcome.refused.size(), outcome.stopped.size(), met);
            }
            return {};
        }();
        settings.turn = own.turn;
        settings.follow = own.follow;
        settings.refused_kept = own.refused_kept;
        settings.shards = own.shards;
        return st;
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
        }
        return {};
    }

    void unmake(Live& a)
    {
        const uint64_t n = a.number;
        set_wake(a, std::nullopt);
        count_less(a.type);
        crossing.erase(n);
        std::erase(touched, &a);
        weigh(a, 0);
        used.erase(a.used);
        live.erase(n);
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

    Expected<size_t> work(int64_t now)
    {
        // Time goes on with what is done, so that it is the same for whoever does the same.
        if (has_to_do() || (!wakes.empty() && wakes.begin()->first <= now)) {
            time = std::max(time, now);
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
        while (taken < settings.turn && !ready.empty()) {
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
            LOGOS_TRY(const size_t some, take(*a, std::min(SLICE, settings.turn - taken)));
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
        // Nobody sees what a turn did before the log has what it refused. A long one says that it refused nothing: a last turn that says nothing was
        // short, and so its steps have more than enough time in another run.
        if (log && run != Run::AGAIN && (!outcome.empty() || std::chrono::steady_clock::now() - began > LONG)) {
            const Bytes bytes = outcome.bytes();
            LOGOS_TRY(last, log->add(turn_log::OUTCOME, bytes));
            since_point += bytes.size();
            stats.outcomes++;
        }
        LOGOS_TRY_VOID(commit(false));
        stats.turns++;
        return taken;
    }

    // The new entries, what goes out, and the states that are due, or all.
    Expected<void> commit(bool all)
    {
        if (all) {
            for (const auto& [n, a]: live) {
                if (a->took > 0) {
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
        std::vector<std::pair<Live*, Row>> rows;
        bool writes = (all && since_point > 0) || !gone.empty() || !links_now.empty() || last_actor != actors_written || !new_told.empty() || new_former || walk_written != std::pair(walked, walk);
        for (Live* const a: touched) {
            a->keeps = a->took > 0 && a->body && (all || a->leaves || a->crossed || a->took >= settings.keep_entries || a->took_bytes >= settings.keep_bytes);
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
            if (a->is_new || row != a->row) {
                rows.emplace_back(a, std::move(row));
                writes = true;
            }
            const size_t from = a->keeps ? a->took : 0;
            writes = writes || std::ranges::any_of(a->entries.begin() + ptrdiff_t(from), a->entries.end(), [](const Held& e) { return !e.written; });
        }
        if (settings.refused_kept && !bad.add.empty() && bad.last + bad.add.size() > settings.refused_kept) {
            bad.take = std::max(bad.take, bad.last + bad.add.size() - settings.refused_kept);
        }
        for (const Own* const q: {&out, &bad}) {
            writes = writes || !q->add.empty() || std::min(q->take, q->last) > q->done;
        }
        if (writes) {
            const auto now = std::chrono::steady_clock::now();
            const bool point = log ? all || since_point >= settings.point_bytes || now - last_point >= settings.point_time : settings.durable;
            LOGOS_TRY_VOID(store->write([&](auto& txn) -> Expected<void> {
                txn.set_consistency_point(point ? ConsistencyPoint::YES : log ? ConsistencyPoint::NO : ConsistencyPoint::AUTO);
                const auto actors = find<Values>(txn, id_of(ACTORS));
                const auto queues = find<Values>(txn, id_of(QUEUES));
                const auto states = find<Values>(txn, id_of(STATES));
                return write(*actors, *queues, *states, rows);
            }));
            stats.commits++;
            last_commit.reset();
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
                put(actors, key(a->number, 0), row.bytes());
                if (a->keeps && a->entries.front().stored) {
                    queues.remove_all(key(a->number, 0), key(a->number, row.done + 1));
                }
            }
            for (const Live* const a: touched) {
                uint64_t number = a->row.done;
                for (const Held& e: a->entries) {
                    number++;
                    if (!e.written && (!a->keeps || number > a->reached())) {
                        put(queues, key(a->number, number), e.value());
                    }
                }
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
            put(actors, key(SELF, 0), own_row(last_actor, time, places, bad.take, log ? std::optional(LogState{log->state(), true}) : std::nullopt));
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
        bool made{};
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
        w.byte(log ? log->made ? 2 : 1 : 0);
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
        }
        return std::move(w.out);
    }
    Expected<std::optional<LogState>> log_state()
    {
        std::optional<LogState> log;
        LOGOS_TRY_VOID(each(ACTORS, SELF, 0, [&](uint64_t, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            const uint64_t format = r.number();
            (void)r.number();
            if (format != FORMAT) {
                return false;                       // start() says what is to be said
            }
            (void)r.fixed();
            (void)r.number();
            (void)r.number();
            if (const uint8_t has = r.byte()) {
                log.emplace();
                log->made = has == 2;
                log->state.index = r.number();
                log->state.term = r.number();
                log->state.members.index = r.number();
                for (auto* const ids: {&log->state.members.members.voters, &log->state.members.members.learners}) {
                    ids->resize(r.count());
                    for (auto& id: *ids) {
                        id = r.number();
                    }
                }
            }
            return r.ok ? Expected<bool>(false) : damaged("own row", settings.index);
        }));
        return log;
    }

    // All of it is in the store.
    void settle(std::vector<std::pair<Live*, Row>>& rows)
    {
        for (auto& [a, row]: rows) {
            a->row = std::move(row);
            a->is_new = false;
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
            a->touched = a->keeps = false;
            for (Held& e: a->entries) {
                e.stored = e.written = true;
            }
            if (a->leaves) {
                a->leaves = false;
                weigh(*a, 0);
                used.erase(a->used);
                live.erase(a->number);                  // its time in wakes stays
            }
        }
        gone.clear();
        for (const auto& [shard, number]: std::exchange(links_now, {})) {
            links[shard] = number;
        }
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
    const replication::Group::Settings group{1, impl->settings.log_cache_mb};
    LOGOS_TRY(const auto names, catch_as_error([&] { return impl->store->open()->container_names(); }));
    if (names.empty()) {                // new, or its maker stopped before the first commit
        LOGOS_TRY_VOID(impl->store->write([&](auto& txn) {
            txn.set_consistency_point(ConsistencyPoint::YES);
            for (uint64_t i = 0; i < CONTAINERS; i++) {
                const auto ctr = memoria::create<Values>(txn, Values(), id_of(i));
                if (i == ACTORS) {
                    Impl::put(*ctr, key(SELF, 0), Impl::own_row(FIRST_ACTOR - 1, std::numeric_limits<int64_t>::min(), 0, 0,
                        impl->settings.log ? std::optional(Impl::LogState{replication::Group::first_state(group), false}) : std::nullopt));
                }
            }
        }));
    }
    else if (names.size() != CONTAINERS || std::ranges::find(names, id_of(ACTORS)) == names.end()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with something else in it, not a shard of actors", path);
    }
    auto st = [&]() -> Expected<void> {
        LOGOS_TRY(const auto has, impl->log_state());
        if (!has) {
            return impl->start(true);
        }
        // The log is durable before the commit that says so begins. Where the store left that commit the log is there, and may have turns.
        const bool make_log = !has->made && (names.empty() || impl->store_loss.empty());
        LOGOS_TRY(auto device, log(make_log));
        if (!device) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the shard has a log, and is opened without it");
        }
        impl->had = impl->last = has->state.index;
        LOGOS_TRY(impl->log, replication::Group::open(std::move(device), make_log, has->state, group));
        if (!has->made) {
            // From here on a log that is not there is an error.
            LOGOS_TRY_VOID(impl->store->write([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                const auto actors = find<Values>(txn, id_of(ACTORS));
                Impl::put(*actors, key(SELF, 0), Impl::own_row(FIRST_ACTOR - 1, std::numeric_limits<int64_t>::min(), 0, 0, Impl::LogState{has->state, true}));
            }));
            impl->last_commit.reset();
        }
        LOGOS_TRY(const auto more, impl->log->peek());
        if (more) {
            LOGOS_TRY_VOID(impl->start(false));
            LOGOS_TRY_VOID(impl->run_again());
        }
        LOGOS_TRY_VOID(impl->start(true));
        impl->calls.add({turn_log::Is::OPENED});            // it goes with the next turn that has something to do
        return {};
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
    LOGOS_TRY(Live* const a, shard_of(actor) == s.settings.index ? s.actor(number_of(actor)) : Expected<Live*>(nullptr));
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
    LOGOS_TRY(const Live* const a, shard_of(actor) == s.settings.index ? s.actor(number_of(actor)) : Expected<Live*>(nullptr));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    const size_t waits = a->entries.size() - a->took + a->coming;
    return waits < s.settings.longest ? s.settings.longest - waits : 0;
}

Expected<std::string> Shard::type(uint64_t actor)
{
    LOGOS_TRY(const Live* const a, shard_of(actor) == impl_->settings.index ? impl_->actor(number_of(actor)) : Expected<Live*>(nullptr));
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
    LOGOS_TRY(Live* const a, shard_of(actor) == impl_->settings.index ? impl_->actor(number_of(actor)) : Expected<Live*>(nullptr));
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
    const auto it = impl_->links.find(shard);
    return it == impl_->links.end() ? 0 : it->second;
}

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

const std::string& Shard::broken() const noexcept { return impl_->broken; }

uint64_t Shard::tried() const noexcept { return impl_->tried; }

bool Shard::has(uint64_t entry) const noexcept { return entry && (entry <= impl_->had || std::ranges::find(impl_->ran, entry) != impl_->ran.end()); }

uint64_t Shard::last() const noexcept { return impl_->last; }

bool Shard::logged() const noexcept { return bool(impl_->log); }

const std::string& Shard::loss() const noexcept
{
    return impl_->log ? impl_->log->loss() : impl_->store_loss;
}

bool Shard::busy() const noexcept
{
    return impl_->has_to_do() || !impl_->touched.empty();
}

std::optional<int64_t> Shard::wake() const noexcept
{
    return impl_->wakes.empty() ? std::nullopt : std::optional(impl_->wakes.begin()->first);
}

Expected<void> Shard::keep()
{
    LOGOS_TRY_VOID(impl_->whole());
    if (impl_->called) {
        return make_error(ErrorCode::CONFLICT, "the shard was given something since its last turn, and has to have one before its actors are kept");
    }
    auto st = impl_->commit(true);
    return st ? std::move(st) : impl_->undone(std::move(st.error()));
}

Expected<void> Shard::look(uint64_t actor, const std::function<void(Body&)>& fn)
{
    Impl& s = *impl_;
    LOGOS_TRY(Live* const a, shard_of(actor) == s.settings.index ? s.actor(number_of(actor)) : Expected<Live*>(nullptr));
    if (!a) {
        return make_error(ErrorCode::NOT_FOUND, "there is no actor {} here", actor);
    }
    // Those that the store had may have been taken before it was closed.
    auto st = [&]() -> Expected<void> {
        if (!a->body && a->stuck.empty() && a->unread.empty()) {
            LOGOS_TRY(a->unread, s.load(*a));
        }
        while (a->row.old && a->body && a->reached() < a->behind) {
            LOGOS_TRY_VOID(s.take(*a, size_t(a->behind - a->reached())));
        }
        return {};
    }();
    if (!st) {
        return s.log ? std::unexpected(std::move(st.error())) : s.undone(std::move(st.error()));      // a look is no turn
    }
    if (!a->body) {
        return make_error(ErrorCode::CORRUPT_DATA, "the actor {} cannot be read: {}", actor, a->stuck.empty() ? a->unread : a->stuck);
    }
    fn(*a->body);
    return {};
}

Expected<void> Shard::actors(const std::function<bool(uint64_t, std::string_view)>& fn)
{
    LOGOS_TRY(const Ctr* const rows, impl_->read(ACTORS));
    Expected<void> st{};
    Bytes buf;
    LOGOS_TRY_VOID(catch_as_error([&] {
        for (auto cur = ctr::lower_bound(*rows, key(FIRST_ACTOR, 0)); cur; cur.advance()) {
            const uint64_t n = UUID(cur.key()).hi();
            if (impl_->gone.contains(n)) {
                continue;
            }
            const auto row = Row::of(entry_bytes(cur, buf), n);
            if (!row) {
                st = damaged("row of the actor", n);
                return;
            }
            if (!fn(actor_of(impl_->settings.index, n), row->type)) {
                return;
            }
        }
    }));
    return st;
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

Shard::Stats Shard::stats() const noexcept
{
    Stats st = impl_->stats;
    st.loaded = impl_->live.size();
    st.bytes = impl_->held;
    if (impl_->log) {
        st.logged = impl_->log->end() - impl_->log->begin();
    }
    return st;
}

}
