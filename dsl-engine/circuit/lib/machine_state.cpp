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

#include <memoria/circuit/machine_state.hpp>

#include <memoria/ee/pack.hpp>

#include "machine_log.hpp"
#include "product.hpp"

#include <algorithm>
#include <format>
#include <ranges>

namespace memoria::circuit {

using flow::Arrangement;
using flow::BatchView;
using flow::Word;

namespace {

// Raised by hand when the values are others: such a state is refused.
constexpr uint64_t FORMAT = 4;
// 3: that there had been a budget was not told: a machine that has none any more is derived again.
// 2: rules that act had no conditions for recursions that were cut.
// 1: a machine of a type could not be kept, and all that the type may have is told without its numbers.
constexpr uint64_t OLDEST = 1;
// Raised by hand when the tables' rows mean something else, and the names of patterns do not say so: they are derived again.
constexpr uint64_t ROWS = 1;

// The values' numbers: a kind, then a number of it. Up to RULES each image has them anew.
enum Kind: uint64_t { DIRECTORY, PROGRAM, MEMORY, PATTERNS, YOUNG, RULES, EDGES, TEXTS, TABLES, RECORD, END };

constexpr size_t PIECE_EDGES = 256;
constexpr uint64_t EDGE_BYTES = 17;                     // that one takes, about

// What a replay costs, in bytes of an image that is read meanwhile: a row that the nodes put out, a byte of the record.
constexpr uint64_t REPLAY_ROW = 16, REPLAY_BYTE = 8;

using Row = Machine::Row;

void put_row(PackWriter& w, const Row& row)
{
    w.number(row.size());
    for (const Word c: row) {
        w.fixed(c);
    }
}
Row row_of(PackReader& r)
{
    Row row(r.count());
    for (Word& c: row) {
        c = r.fixed();
    }
    return row;
}

void put_rows(PackWriter& w, const auto& rows)
{
    w.number(rows.size());
    for (const Row& row: rows) {
        put_row(w, row);
    }
}
template <typename Rows>
Rows rows_of(PackReader& r)
{
    Rows rows;
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        rows.insert(rows.end(), row_of(r));
    }
    return rows;
}

void put_maybe(PackWriter& w, std::optional<size_t> v) { w.number(v ? *v + 1 : 0); }
std::optional<size_t> maybe_of(PackReader& r)
{
    const uint64_t v = r.number();
    return v ? std::optional(size_t(v - 1)) : std::nullopt;
}

void put_numbers(PackWriter& w, const auto& numbers)
{
    w.number(numbers.size());
    for (const auto n: numbers) {
        w.number(n);
    }
}

// `fn` as often as is said.
void times(PackReader& r, auto&& fn)
{
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        fn();
    }
}

std::unexpected<Error> cannot_be_read(const std::string& what)
{
    return make_error(ErrorCode::CORRUPT_DATA, "the machine that was kept cannot be read: its {}", what);
}

void put_all(PackWriter& w, const std::vector<std::pair<Name, uint64_t>>& numbers, size_t from, size_t to, uint64_t last)
{
    w.number(to - from);
    for (size_t i = from; i < to; i++) {
        w.number(numbers[i].second - last);
        w.name(numbers[i].first);
        last = numbers[i].second;
    }
}
void get_all(PackReader& r, std::vector<std::pair<Name, uint64_t>>& numbers, uint64_t last)
{
    times(r, [&] {
        last += r.number();
        numbers.emplace_back(r.name(), last);
    });
}

}

// What an image is of, at the beginning of its directory.
struct MachineState::Of {
    uint64_t format{};
    std::optional<Name> type{};
    Name numbers{};                     // of the type's patterns and edges, which rows name
    bool stepped{true};                 // no: the rules wait for the first step, and there are no rows

    void read(PackReader& r)
    {
        format = r.number();
        if (format <= OLDEST || format > FORMAT) {
            return;
        }
        if (r.byte()) {
            type = r.name();
            numbers = r.name();
        }
        stepped = r.byte();
    }
    static std::string text(const Name& n) { return n.to_string().substr(0, 8); }
};

Expected<std::optional<Name>> MachineState::type_of(Shelf& to)
{
    SealedShelf shelf(to);
    LOGOS_TRY(const auto directory, bytes_of(shelf, DIRECTORY));
    if (directory.empty()) {
        return std::nullopt;
    }
    PackReader r(directory);
    Of of;
    of.read(r);
    return r.ok ? Expected<std::optional<Name>>(of.type) : cannot_be_read("directory");
}

// The machine's memory as bytes, and back. All of it is there between steps, with nothing given that waits.
struct MachineState::Saving {
    using Known = Machine::Known;
    using Kept = Machine::Kept;
    using Watch = Machine::Watch;
    using Wish = Machine::Wish;

    static void wish(PackWriter& w, const Wish& x)
    {
        w.number(x.in);
        put_maybe(w, x.out);
    }
    static Wish wish(PackReader& r)
    {
        const size_t in = r.number();
        return {in, maybe_of(r)};
    }
    static void by_phase(PackWriter& w, const std::map<size_t, size_t>& m)
    {
        w.number(m.size());
        for (const auto& [a, b]: m) {
            w.number(a);
            w.number(b);
        }
    }
    static std::map<size_t, size_t> by_phase(PackReader& r)
    {
        std::map<size_t, size_t> m;
        times(r, [&] {
            const size_t a = r.number();
            m.emplace(a, r.number());
        });
        return m;
    }

    // Keys in their order, so that the same machine has the same bytes.
    template <typename C>
    static auto keys_of(const C& own)
    {
        std::vector<typename C::key_type> keys;
        for (const auto& e: own) {
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(e)>, typename C::key_type>) {
                keys.push_back(e);
            }
            else {
                keys.push_back(e.first);
            }
        }
        std::ranges::sort(keys);
        return keys;
    }
    template <typename M>
    static auto gone_of(const M& m)
    {
        std::vector<typename M::key_type> keys;
        m.each_gone([&](const auto& k) { keys.push_back(k); });
        std::ranges::sort(keys);
        return keys;
    }

    // Something was done to it since the last step; the rules of a type wait for the first one, and are no doing of its machine.
    static bool touched(const Machine& m)
    {
        const bool as_made = m.type_ && !m.time_ && !m.fed_ && m.user_.rels.size() == m.user_.rels.below() && m.kept_.own().empty() && gone_of(m.kept_).empty();
        return m.touched_since_ && !as_made;
    }
    // What was declared, by the user and by the machine itself; of a machine of a type what came after it.
    static std::vector<uint8_t> program(const Machine& m)
    {
        PackWriter w;
        ee::Program own;
        if (m.type_) {
            for (const auto& [name, fields]: m.user_.records.own()) {
                own.records.emplace(name, fields);
            }
            for (const auto& [name, branches]: m.user_.adts.own()) {
                own.adts.emplace(name, branches);
            }
            for (const auto& [name, is]: m.user_.types.own()) {
                own.types.emplace(name, is);
            }
            for (size_t i = m.user_.rels.below(); i < m.user_.rels.size(); i++) {
                own.rels.push_back(m.user_.rels[i]);
            }
        }
        pack(w, m.type_ ? own : m.user_);
        const auto& inner = m.program_.declared();
        const Circuit& c = m.program_.circuit();
        w.number(inner.rels.size() - inner.rels.below());
        for (size_t i = inner.rels.below(); i < inner.rels.size(); i++) {
            pack(w, inner.rels[i]);
            w.number(c.stage(i));
            put_maybe(w, c.budget(i));
        }
        const auto altered = c.altered();
        w.number(altered.size());
        for (const size_t i: altered) {
            w.number(i);
            w.number(c.stage(i));
            put_maybe(w, c.budget(i));
        }
        w.byte(c.budgeted());
        w.number(m.phases_.size());
        for (const auto& p: m.phases_) {
            w.text(p);
        }
        return std::move(w.out);
    }
    // The components it can make instances of, after that; they are not of a type's name, since they change nothing in what it does.
    static void definitions(std::vector<uint8_t>& program, const Machine& m)
    {
        ee::Program own;
        for (const auto& [name, c]: m.user_.components.own()) {
            own.components.emplace(name, c);
        }
        for (const auto& [name, text]: m.user_.uses.own()) {
            own.uses.emplace(name, text);
        }
        PackWriter w;
        pack_definitions(w, own);
        program.insert(program.end(), w.out.begin(), w.out.end());
    }
    // The budgets are for later: the first one may change how rules of a type are in the circuit, whose numbers have to be known by then.
    struct Budgets {
        bool asked{};                           // there has been one, maybe of a relation that has none now
        std::vector<std::pair<size_t, std::optional<size_t>>> are;
    };
    static Expected<void> program(PackReader& r, Machine& m, const Of& of, Budgets& budgets)
    {
        ee::Program user = unpack_program(r), inner;
        inner.records = user.records;
        inner.adts = user.adts;
        const auto& own = m.program_.declared().rels;
        // Those that every machine has begin the list, and those of a type are not in it.
        const size_t known = m.type_ ? 0 : own.size(), below = own.size() - known;
        bool alike = true;
        std::vector<std::pair<size_t, std::optional<size_t>>> stages;
        times(r, [&] {
            ee::RelDecl d = unpack_relation(r);
            const size_t stage = r.number();
            stages.emplace_back(stage, maybe_of(r));
            if (stages.size() <= known) {
                alike = alike && d.name == own[stages.size() - 1].name;
            }
            else {
                inner.add_rel(std::move(d));
            }
        });
        struct Altered {
            size_t relation, stage;
            std::optional<size_t> budget;
        };
        std::vector<Altered> altered;
        if (of.format > OLDEST) {
            times(r, [&] {
                const size_t i = r.number(), stage = r.number();
                altered.push_back({i, stage, maybe_of(r)});
                alike = alike && i < below;
            });
        }
        budgets.asked = of.format > 3 && r.byte();
        std::vector<std::string> phases;
        times(r, [&] { phases.emplace_back(r.text()); });
        unpack_definitions(r, user);
        if (!r.ok || phases.empty()) {
            return cannot_be_read("program");
        }
        if (!alike || user.rels.size() < known || stages.size() < known) {
            return make_error(ErrorCode::UNSUPPORTED, "the machine was kept by another version of the program, with other relations of its own");
        }
        LOGOS_TRY_VOID(m.program_.declare(inner));
        Circuit& c = m.program_.circuit();
        for (size_t n = 0; n < stages.size(); n++) {
            const size_t i = below + n;
            c.set_key(i, m.program_.declared().rels[i].name);
            c.set_stage(i, stages[n].first);
            if (stages[n].second) {
                budgets.are.emplace_back(i, stages[n].second);
            }
        }
        for (const Altered& a: altered) {
            if (c.stage(a.relation) != a.stage) {
                c.set_stage(a.relation, a.stage);
            }
            if (c.budget(a.relation) != a.budget) {
                budgets.are.emplace_back(a.relation, a.budget);
            }
        }
        for (const auto& [name, fields]: user.records) {
            m.user_.records.emplace(name, fields);
        }
        for (const auto& [name, branches]: user.adts) {
            m.user_.adts.emplace(name, branches);
        }
        for (const auto& [name, is]: user.types) {
            m.user_.types.emplace(name, is);
        }
        for (const auto& [name, c]: user.components) {
            m.user_.components.emplace(name, c);
        }
        for (const auto& [name, text]: user.uses) {
            m.user_.uses.emplace(name, text);
        }
        for (size_t i = known; i < user.rels.size(); i++) {
            m.demands_ = m.demands_ || user.rels[i].demand;
            m.opens_ = m.opens_ || user.rels[i].open || !user.rels[i].key.empty() || user.rels[i].circular;
            if (user.rels[i].circular && user.rels[i].key.empty()) {
                m.circular_.push_back(m.user_.rels.size());
            }
            m.user_.add_rel(user.rels[i]);
        }
        m.phases_ = std::move(phases);
        return {};
    }

    static std::vector<uint8_t> memory(const Machine& m)
    {
        PackWriter w;
        w.byte(m.time_.has_value());
        put_int(w, m.time_.value_or(0));
        w.number(m.last_);
        w.number(m.touched_);
        w.byte(m.looks_);
        const auto known = m.known_.own_numbers();
        w.number(known.size());
        for (const size_t i: known) {
            const Known& k = m.known_[i];
            w.number(i);
            w.number(k.base);
            put_maybe(w, k.waits);
            w.number(k.wishes.size());
            for (const auto& [phase, x]: k.wishes) {
                w.number(phase);
                wish(w, x);
            }
            by_phase(w, k.versions);
            w.byte(uint8_t(k.given | k.rests << 1 | k.denies << 2 | k.outside << 3 | k.written << 4 | (has_budget(m, i) ? 32 : 0) | (k.circle ? 64 : 0)));
            put_maybe(w, k.phase);
            w.byte(uint8_t(k.sys));
            w.number(k.of);
            by_phase(w, k.sights);
            by_phase(w, k.answered);
            w.number(k.lasting);
            put_maybe(w, k.may);
            w.number(k.sides.size());
            for (const auto& [phase, both]: k.sides) {
                w.number(phase);
                w.number(both.first);
                w.number(both.second);
            }
            if (has_budget(m, i)) {
                w.number(*k.budget);
            }
            if (k.circle) {
                w.number(*k.circle);
                w.number(*k.nothing);
                w.number(k.rounds.size());
                for (const auto& [must, may]: k.rounds) {
                    w.number(must);
                    w.number(may);
                }
            }
        }
        auto busy = m.busy_;
        std::ranges::sort(busy);
        w.number(busy.size());
        for (const size_t i: busy) {
            const Machine::Holds& h = m.has_[i];
            w.number(i);
            w.number(h.pending.size());
            for (const auto& [row, on]: h.pending) {
                put_row(w, row);
                w.byte(on);
            }
            put_rows(w, h.taken_back);
            put_rows(w, h.alive);
            w.number(h.latest.size());
            for (const auto& rows: h.latest) {
                put_rows(w, rows);
            }
            w.number(h.shown.size());
            for (const auto& [at, rows]: h.shown) {
                w.number(at.first);
                w.number(at.second);
                put_rows(w, rows);
            }
        }
        put_numbers(w, gone_of(m.watches_));
        const auto& watches = m.watches_.own();
        w.number(watches.size());
        for (const auto& [inner, x]: watches) {
            w.number(inner);
            w.number(x.before);
            w.number(x.came);
            w.number(x.went);
            put_maybe(w, x.begins_as);
            w.number(x.through.size());
            for (const Wish& t: x.through) {
                wish(w, t);
            }
            w.byte(x.began.has_value());
            if (x.began) {
                put_rows(w, *x.began);
            }
        }
        // What the last step changed is not kept, and what each phase saw is behind it: with whose rows it is to be compared.
        std::set<size_t> compare;
        for (const auto& [inner, x]: watches) {
            if (x.compare) {
                compare.insert(inner);
            }
        }
        m.program_.circuit().changed([&](size_t inner) {
            if (m.watches_.contains(inner)) {
                compare.insert(inner);
            }
        });
        put_numbers(w, compare);
        w.number(m.fresh_.size());
        for (const auto& [v, from]: m.fresh_) {
            w.number(v);
            w.number(from.first);
            wish(w, from.second);
        }
        std::vector<size_t> used;
        m.unused_.each_gone([&](const std::string& name) { used.push_back(m.type_->machine().unused_.at(name)); });
        std::ranges::sort(used);
        put_numbers(w, used);
        w.number(m.unused_.own().size());
        for (const auto& [name, inner]: m.unused_.own()) {
            w.number(inner);
        }
        put_numbers(w, m.unfilled_);
        put_numbers(w, gone_of(m.named_));
        const auto named = keys_of(m.named_.own());
        w.number(named.size());
        for (const size_t inner: named) {
            const Machine::Named& n = m.named_.at(inner);
            w.number(inner);
            w.number(n.relation);
            w.byte(uint8_t(n.change));
        }
        put_numbers(w, gone_of(m.wish_of_));
        const auto wishes = keys_of(m.wish_of_.own());
        w.number(wishes.size());
        for (const size_t inner: wishes) {
            const auto& of = m.wish_of_.at(inner);
            w.number(inner);
            w.number(of.first);
            w.number(of.second);
        }
        const auto form = [&](const Form& f) {
            w.number(f.relation);
            w.number(f.known);
            w.number(f.stage);
        };
        for (const auto* const forms: {&m.forms_, &m.spare_}) {
            const auto gone = gone_of(*forms);
            w.number(gone.size());
            std::ranges::for_each(gone, form);
            w.number(forms->own().size());
            for (const auto& [f, at]: forms->own()) {
                form(f);
                w.number(at.rows);
                w.number(at.asked);
            }
        }
        w.number(m.timers_.size());
        for (const auto& [time, of]: m.timers_) {
            put_int(w, time);
            w.number(of.first);
            put_row(w, of.second);
        }
        // Of the type's rules: which are gone, and which are put into the circuit another way; how often one is there; and whether each rests on something
        // that does not last. Of a machine without a type the open finds that out, and an image has nothing for each rule.
        put_numbers(w, gone_of(m.kept_));
        put_numbers(w, m.stirred_);
        const auto kept = m.type_ ? keys_of(m.kept_.own()) : std::vector<uint64_t>{};
        w.number(kept.size());
        for (const uint64_t id: kept) {
            const Kept& k = m.kept_.at(id);
            w.number(id);
            w.number(k.times);
            w.byte(uint8_t(k.momentary | (k.places.size() ? 2 : 0)));
            if (k.places.size()) {
                put_places(w, m, k);
            }
        }
        return std::move(w.out);
    }
    // What is read of the rules before they are there.
    struct Rules {
        std::vector<uint64_t> gone{}, stirred{};
        struct One {
            uint64_t times;
            bool momentary;
            ee::Few<Machine::Where, 0> places;
        };
        std::map<uint64_t, One> own{};
    };
    // The program is there, and no rules yet but the type's.
    static bool memory(PackReader& r, Machine& m, const Of& kept_as, Rules& rules)
    {
        const bool oldest = kept_as.format == OLDEST;
        const size_t inner = m.program_.declared().rels.size(), user = m.user_.rels.size();
        bool fits = true;
        const auto in = [&](size_t relation) {
            fits = fits && relation < inner;
            return relation;
        };
        const auto of = [&](size_t relation) {
            fits = fits && relation < user;
            return relation;
        };
        const bool timed = r.byte();
        const int64_t time = get_int(r);
        m.time_ = timed ? std::optional(time) : std::nullopt;
        m.last_ = r.number();
        m.touched_ = r.number();
        m.looks_ = r.byte();
        if (!m.type_) {
            m.known_ = {};
            m.has_ = {};
            m.busy_.clear();
        }
        const auto holds = [&](Machine::Holds& h) {
            times(r, [&] {
                Row row = row_of(r);
                h.pending.emplace(std::move(row), r.byte());
            });
            h.taken_back = rows_of<std::set<Row>>(r);
            h.alive = rows_of<std::vector<Row>>(r);
        };
        const auto did = [&](Machine::Holds& h) {
            times(r, [&] { h.latest.push_back(rows_of<std::vector<Row>>(r)); });
            times(r, [&] {
                const size_t to = r.number(), phase = r.number();
                h.shown.emplace(std::pair{to, phase}, rows_of<std::vector<Row>>(r));
            });
        };
        times(r, [&] {
            const size_t at = oldest ? m.known_.size() : r.number();
            if (at > m.known_.size() || at >= user) {
                fits = r.ok = false;
                return;
            }
            if (at == m.known_.size()) {
                m.known_.emplace_back();
                m.has_.emplace_back();
            }
            Known& k = m.known_.change(at);
            Machine::Holds none, &h = oldest ? m.has_.change(at) : none;
            k.wishes.clear();
            k.base = in(r.number());
            k.waits = maybe_of(r);
            times(r, [&] {
                const size_t phase = r.number();
                k.wishes.emplace(phase, wish(r));
            });
            k.versions = by_phase(r);
            if (oldest) {
                holds(h);
            }
            const uint8_t flags = r.byte();
            k.given = flags & 1;
            k.rests = flags & 2;
            k.denies = flags & 4;
            k.outside = flags & 8;
            k.written = flags & 16;
            k.phase = maybe_of(r);
            k.sys = Machine::Sys(r.byte());
            k.of = of(r.number());
            k.sights = by_phase(r);
            if (oldest) {
                did(h);
            }
            k.answered = by_phase(r);
            if (!oldest) {
                k.lasting = r.number();
            }
            k.may.reset();
            k.sides.clear();
            if (kept_as.format >= 3) {
                k.may = maybe_of(r);
                times(r, [&] {
                    const size_t phase = r.number(), must = in(r.number());
                    k.sides.emplace(phase, std::pair{must, in(r.number())});
                });
                fits = fits && (!k.may || *k.may < inner);
            }
            if (flags & 32) {
                k.budget = r.number();
            }
            k.circle.reset();
            k.nothing.reset();
            k.rounds.clear();
            if (flags & 64) {
                k.circle = r.number();
                k.nothing = r.number();
                times(r, [&] {
                    const size_t must = r.number();
                    k.rounds.emplace_back(must, r.number());
                });
                fits = fits && *k.circle < user && *k.nothing < inner && std::ranges::all_of(k.rounds, [&](const auto& x) { return x.first < inner && x.second < inner; });
            }
            for (const auto* const numbers: {&k.versions, &k.sights, &k.answered}) {
                for (const auto& [phase, relation]: *numbers) {
                    in(relation);
                }
            }
        });
        if (!oldest) {
            times(r, [&] {
                if (const size_t at = of(r.number()); fits && at < m.has_.size()) {
                    Machine::Holds& h = m.held(at);
                    holds(h);
                    did(h);
                }
                else {
                    r.ok = false;
                }
            });
        }
        const auto drop = [&](auto& from) {
            if (!oldest) {
                times(r, [&] { fits = from.erase(r.number()) && fits; });
            }
        };
        drop(m.watches_);
        times(r, [&] {
            const size_t watched = in(r.number());
            Watch x{};
            x.before = in(r.number());
            x.came = in(r.number());
            x.went = in(r.number());
            x.begins_as = maybe_of(r);
            times(r, [&] { x.through.push_back(wish(r)); });
            if (r.byte()) {
                x.began = rows_of<std::set<Row>>(r);
            }
            x.compare = oldest && !x.begins_as && !x.began;
            m.watches_.insert_or_assign(watched, std::move(x));
        });
        if (!oldest) {
            times(r, [&] {
                const size_t watched = r.number();
                if (const Watch* const x = m.watches_.get(watched); !x) {
                    fits = false;
                }
                else if (!x->begins_as && !x->began) {
                    m.watches_.change(watched).compare = true;
                }
            });
        }
        times(r, [&] {
            const size_t v = in(r.number()), from = in(r.number());
            m.fresh_.emplace(v, std::pair{from, wish(r)});
        });
        if (!oldest) {
            times(r, [&] {
                if (const size_t n = in(r.number()); fits) {
                    fits = m.unused_.erase(m.inner_name(n));
                }
            });
        }
        times(r, [&] {
            if (const size_t n = in(r.number()); fits) {
                m.unused_.emplace(m.inner_name(n), n);
            }
        });
        times(r, [&] { m.unfilled_.insert(in(r.number())); });
        if (!m.type_) {
            m.named_.clear();
        }
        drop(m.named_);
        times(r, [&] {
            const size_t n = in(r.number()), relation = of(r.number());
            m.named_.insert_or_assign(n, Machine::Named{relation, char(r.byte())});
        });
        drop(m.wish_of_);
        times(r, [&] {
            const size_t n = in(r.number()), phase = r.number();
            m.wish_of_.insert_or_assign(n, std::pair{phase, of(r.number())});
        });
        const auto form = [&] {
            Form f{};
            f.relation = of(r.number());
            f.known = r.number();
            f.stage = r.number();
            return f;
        };
        std::vector<std::pair<Form, Machine::FormAt>> all;
        for (auto* const forms: {&m.forms_, &m.spare_}) {
            if (!oldest) {
                times(r, [&] {
                    if (const auto was = forms->extract(form())) {
                        m.form_of_.erase(was->rows);
                        m.form_of_.erase(was->asked);
                    }
                    else {
                        fits = false;
                    }
                });
            }
            times(r, [&] {
                const Form f = form();
                const size_t rows = in(r.number()), asked = in(r.number());
                all.emplace_back(f, Machine::FormAt{rows, asked});
                forms->insert_or_assign(f, all.back().second);
            });
        }
        for (const auto& [f, at]: all) {
            m.form_of_.insert_or_assign(at.rows, f);
            m.form_of_.insert_or_assign(at.asked, f);
        }
        times(r, [&] {
            const int64_t at = get_int(r);
            const size_t relation = of(r.number());
            m.timers_.emplace(at, std::pair{relation, row_of(r)});
        });
        if (!oldest) {
            times(r, [&] { rules.gone.push_back(r.number()); });
            times(r, [&] { rules.stirred.push_back(r.number()); });
            times(r, [&] {
                const uint64_t id = r.number(), times = r.number();
                const uint8_t flags = r.byte();
                rules.own.emplace(id, Rules::One{times, bool(flags & 1), flags & 2 ? places_of(r, m) : ee::Few<Machine::Where, 0>()});
            });
        }
        if (!r.ok || r.more() || !fits || m.known_.size() != user) {
            return false;
        }
        if (const int cuts = m.program_.declared().find_rel(Machine::CUT); cuts >= 0) {
            m.cuts_ = size_t(cuts);
            for (const auto& [n, of]: m.wish_of_) {
                m.program_.circuit().set_decided(n);
            }
        }
        if (const int trace = m.user_.find_rel(Machine::TRACE); trace >= 0) {
            m.trace_ = size_t(trace);
        }
        if (const int suppose = m.user_.find_rel(Machine::SUPPOSE); suppose >= 0) {
            m.suppose_ = size_t(suppose);
        }
        if (const int texts = m.user_.find_rel(Machine::TEXTS); texts >= 0) {
            m.program_texts_ = size_t(texts);
        }
        if (const int budgets = m.user_.find_rel(Machine::BUDGETS); budgets >= 0) {
            m.row_budgets_ = size_t(budgets);
        }
        // Without rows for them the budgets that hold are the program's own, which the image has with the relations.
        for (size_t i = 0; !m.row_budgets_ && i < m.known_.size(); i++) {
            if (const auto is = m.program_.circuit().budget(m.known_[i].base); !m.circular(i) && m.known_[i].budget != is) {
                m.known_.change(i).budget = is;
            }
        }
        if (!m.type_) {
            m.special_ = {};
            m.user_of_.clear();
        }
        for (size_t i = m.known_.below(); i < user; i++) {
            if (m.kind(i) == ee::RelKind::plain) {
                m.user_of_.emplace(m.known_[i].base, i);
            }
            if (m.kind(i) != ee::RelKind::plain && m.known_[i].sys != Machine::Sys::unanswered) {
                m.special_.push_back(i);
            }
            // Those that a step looks at: what was wished may still be so, with no change that says it.
            const Machine::Holds& h = m.has_[i];
            if (oldest && (!m.known_[i].wishes.empty() || !h.pending.empty() || !h.taken_back.empty() || !h.alive.empty() || !h.latest.empty() || !h.shown.empty())) {
                m.held(i);
            }
        }
        return true;
    }

    // That it is not told by the circuit's own.
    static bool has_budget(const Machine& m, size_t relation) { return (m.row_budgets_ || m.circular(relation)) && m.known_[relation].budget; }
    // Where a rule was read that is there more than once.
    static void put_places(PackWriter& w, const Machine& m, const Kept& k)
    {
        w.number(k.places.size());
        for (const Machine::Where& at: k.places) {
            w.text(m.files_[at.file]);
            w.number(at.loc.line);
            w.number(at.loc.column);
        }
    }
    static ee::Few<Machine::Where, 0> places_of(PackReader& r, Machine& m)
    {
        std::vector<Machine::Where> all;
        times(r, [&] {
            const uint32_t file = m.file_id(std::string(r.text()));
            const uint64_t line = r.number(), column = r.number();
            all.push_back({file, ee::Loc{uint32_t(line), uint32_t(column), 0}});
        });
        return ee::Few<Machine::Where, 0>(all);
    }
    static Expected<void> rule(PackWriter& w, const Machine& m, uint64_t id)
    {
        const Kept& k = m.kept_.at(id);
        LOGOS_TRY(const std::string text, m.bytes(id, k));
        const auto numbers = [&](auto of) {
            std::vector<uint64_t> n;
            for (const Kept::Read& r: k.reads) {
                if (of(r)) {
                    n.push_back(r.relation);
                }
            }
            return n;
        };
        w.text(text);
        w.text(m.files_[k.file]);
        w.number(k.phase);
        w.number(k.head);
        w.number(k.times);
        w.byte(k.on_event);
        put_numbers(w, numbers([](const Kept::Read& r) { return r.rests; }));
        put_numbers(w, numbers([](const Kept::Read&) { return true; }));
        put_numbers(w, numbers([](const Kept::Read& r) { return r.aside; }));
        const std::string* const product = m.products_.get(id);
        w.text(product ? *product : std::string());
        if (const auto apart = numbers([](const Kept::Read& r) { return r.apart; }); !apart.empty() || k.places.size()) {
            put_numbers(w, apart);
        }
        if (k.places.size()) {
            put_places(w, m, k);
        }
        return {};
    }
    // The texts of an image's rules, while it is opened: each is needed once more.
    struct Texts {
        std::vector<std::string> pieces;
        ee::FlatMap<std::string_view> all;

        void put(uint64_t id, std::string_view text)
        {
            if (pieces.empty() || pieces.back().capacity() - pieces.back().size() < text.size()) {
                pieces.emplace_back().reserve(std::max(PIECE, text.size()));
            }
            std::string& to = pieces.back();
            to += text;
            all.emplace(id, std::string_view(to).substr(to.size() - text.size()));
        }
        static constexpr size_t PIECE = 1 << 20;
    };
    static Expected<std::string> text_of(Shelf& shelf, uint64_t id)
    {
        SealedShelf sealed(shelf);
        std::optional<std::string> out;
        LOGOS_TRY_VOID(sealed.each(shelf_at(RULES, id), shelf_at(RULES, id) + 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            const auto text = r.text();
            if (r.ok && !text.empty()) {
                out.emplace(text);
            }
            return false;
        }));
        return out ? Expected<std::string>(std::move(*out)) : cannot_be_read(std::format("rule {}", id));
    }
    // `texts`: they stay there.
    static bool rule(PackReader& r, uint64_t id, Machine& m, Texts* texts)
    {
        Kept k;
        const auto text = r.text();
        if (texts) {
            texts->put(id, text);
        }
        else {
            k.bytes = ee::Few<char, 8>(text);
        }
        const std::string file(r.text());
        const uint64_t phase = r.number(), head = r.number();
        k.times = r.number();
        k.on_event = r.byte();
        std::map<uint64_t, Kept::Read> reads;
        times(r, [&] { reads[r.number()].rests = 1; });
        times(r, [&] { reads[r.number()]; });
        times(r, [&] { reads[r.number()].aside = 1; });
        std::string product(r.text());
        if (r.more()) {
            times(r, [&] { reads[r.number()].apart = 1; });
        }
        if (r.more()) {
            k.places = places_of(r, m);
        }
        const auto wrong = [&](uint64_t relation) { return relation >= m.known_.size(); };
        if (!r.ok || r.more() || text.empty() || k.times == 0 || phase >= m.phases_.size() || wrong(head) || (!reads.empty() && wrong(reads.rbegin()->first))) {
            return false;
        }
        k.phase = uint32_t(phase);
        k.head = uint32_t(head);
        for (auto& [relation, read]: reads) {
            read.relation = uint32_t(relation);
        }
        k.reads = ee::Few<Kept::Read, 2>(reads | std::views::values);
        k.file = m.file_id(file);
        m.enlist(id, k, std::move(product));
        m.kept_.emplace(id, std::move(k));
        return true;
    }

    // The circuit's rules that the machine makes of its own: of a relation's versions, and of what a phase sees.
    static Expected<void> made_for(Machine& m, size_t i, int weight)
    {
        const Known& k = m.known_[i];
        for (const auto& [phase, version]: k.versions) {
            const auto of = k.wishes.find(phase);
            if (of == k.wishes.end()) {
                return cannot_be_read("memory");
            }
            LOGOS_TRY(const size_t from, m.seen(i, phase));
            LOGOS_TRY_VOID(m.own_rule(version, {{of->second.in, true}}, weight));
            LOGOS_TRY_VOID(of->second.out ? m.own_rule(version, {{from, true}, {*of->second.out, false}}, weight) : m.own_rule(version, {{from, true}}, weight));
        }
        if (m.keyed(i)) {
            LOGOS_TRY_VOID(m.key_rules(i, weight));
        }
        if (m.name(i) == Machine::OVER) {
            LOGOS_TRY_VOID(m.over_rules(weight));
        }
        if (m.open(i)) {
            for (const auto& [phase, wish]: k.wishes) {
                LOGOS_TRY_VOID(m.wish_rules(i, phase, weight));
            }
            for (const auto& [phase, both]: k.sides) {
                LOGOS_TRY_VOID(m.side_rules(i, phase, weight));
            }
        }
        if (k.sys == Machine::Sys::unanswered) {
            for (const auto& [phase, inner]: k.sights) {
                LOGOS_TRY_VOID(m.unanswered(k.of, phase, weight));
            }
        }
        else if (weight > 0 && !k.sights.empty() && (k.sys == Machine::Sys::fired || k.sys == Machine::Sys::rounds)) {
            m.program_.circuit().watch(true);
        }
        return {};
    }
    static Expected<void> made_for(Machine& m, size_t inner, const Watch& w, int weight)
    {
        LOGOS_TRY_VOID(m.own_rule(w.came, {{inner, true}, {w.before, false}}, weight));
        return m.own_rule(w.went, {{w.before, true}, {inner, false}}, weight);
    }
    // The rules, as the machine puts them into the circuit. All that they name is there: nothing new is made. Of a machine of a type its own, and what
    // is another here: that goes in in the machine's terms, and out in the type's.
    static Expected<void> rules(Machine& m, const Rules& read)
    {
        const size_t relations = m.program_.declared().rels.size();
        std::set<size_t> of;
        for (const size_t i: m.known_.own_numbers()) {
            of.insert(i);
            if (m.unanswered_of(i)) {
                of.insert(i + 1);
            }
            if (const auto s = m.pair_of(i)) {
                of.insert(*s);
            }
            if (const auto s = m.beside(i)) {
                of.insert(*s);
            }
        }
        const Machine* const type = m.type_ ? &m.type_->machine() : nullptr;
        const auto as_was = [&](size_t inner, const Watch& w) {
            const Watch* const x = type ? type->watches_.get(inner) : nullptr;
            return x && x->before == w.before && x->came == w.came && x->went == w.went;
        };
        // Out first: what comes may have the numbers of what went.
        if (type) {
            Machine was(m.type_);
            was.into_ = &m;
            was.finding_ = true;
            for (const auto* const ids: {&read.gone, &read.stirred}) {
                for (const uint64_t id: *ids) {
                    if (ids == &read.gone || m.kept_.contains(id)) {
                        LOGOS_TRY_VOID(was.put(id, -1));
                    }
                }
            }
            for (const size_t i: of) {
                if (i < was.known_.size()) {
                    LOGOS_TRY_VOID(made_for(was, i, -1));
                }
            }
            std::vector<size_t> others = gone_of(m.watches_);
            for (const auto& [inner, w]: m.watches_.own()) {
                if (type->watches_.contains(inner) && !as_was(inner, w)) {
                    others.push_back(inner);
                }
            }
            for (const size_t inner: others) {
                LOGOS_TRY_VOID(made_for(was, inner, type->watches_.at(inner), -1));
            }
        }
        m.finding_ = true;                      // a form that is not there is an error
        m.coming_ = 0;
        for (const size_t i: of) {
            LOGOS_TRY_VOID(made_for(m, i, 1));
        }
        for (const auto& [inner, w]: m.watches_.own()) {
            if (!as_was(inner, w)) {
                LOGOS_TRY_VOID(made_for(m, inner, w, 1));
            }
        }
        std::vector<uint64_t> ids;
        for (const auto& [id, k]: m.kept_.own()) {
            if (!type || !type->kept_.contains(id)) {
                ids.push_back(id);
            }
        }
        for (const uint64_t id: read.stirred) {
            if (m.kept_.contains(id)) {
                ids.push_back(id);
            }
        }
        std::ranges::sort(ids);
        for (const uint64_t id: ids) {
            LOGOS_TRY_VOID(m.put(id, 1));
        }
        m.finding_ = false;
        if (!m.type_) {
            // The rules that last: all are taken for momentary until something says no, as when one goes.
            std::vector<size_t> last;
            for (size_t i = 0; i < m.known_.size(); i++) {
                m.known_.change(i).lasting = 0;
            }
            for (const uint64_t id: ids) {
                m.kept_.change(id).momentary = m.momentary(m.kept_.at(id));
            }
            for (const auto& [id, k]: m.kept_) {
                m.known_.change(k.head).lasting += !k.momentary && m.kind(k.head) == ee::RelKind::plain;
            }
            for (size_t i = 0; i < m.known_.size(); i++) {
                if (m.kind(i) == ee::RelKind::plain && !m.momentary(i)) {
                    last.push_back(i);
                }
            }
            m.lasts(std::move(last));
        }
        m.gone_.clear();
        m.moved_.clear();
        m.removed_.clear();
        if (m.program_.declared().rels.size() != relations) {
            return cannot_be_read("memory: the rules need more relations than there are");
        }
        return {};
    }
    static std::optional<size_t> rules_relation(const Machine& m)
    {
        size_t i = 0;
        while (m.known_[i].sys != Machine::Sys::rules) {
            i++;
        }
        return m.known_[i].sights.empty() ? std::nullopt : std::optional(i);
    }
    // The rules' rows in the machine's own relation, if some rule reads it: the type's are the type's.
    static Expected<void> told_rules(Machine& m)
    {
        const auto own = rules_relation(m);
        if (!own) {
            return {};
        }
        const Machine* const type = m.type_ ? &m.type_->machine() : nullptr;
        const bool there = type && !type->known_[*own].sights.empty();
        Circuit& c = m.program_.circuit();
        const size_t to = m.known_[*own].base;
        std::vector<uint64_t> ids;
        if (there) {
            std::ranges::copy_if(keys_of(m.kept_.own()), std::back_inserter(ids), [&](uint64_t id) { return !type->kept_.contains(id); });
        }
        else {
            ids = keys_of(m.kept_);
        }
        for (const uint64_t id: ids) {
            LOGOS_TRY(const auto row, m.described(id, m.kept_.at(id)));
            LOGOS_TRY_VOID(c.change(to, row, 1));
        }
        if (there) {
            for (const uint64_t id: gone_of(m.kept_)) {
                LOGOS_TRY(const auto row, m.described(id, type->kept_.at(id)));
                LOGOS_TRY_VOID(c.change(to, row, -1));
            }
        }
        return {};
    }
};

const Name& MachineType::name() const
{
    std::call_once(named_, [&] {
        const Machine& m = *machine_;
        PackWriter w;
        const auto part = [&](const std::vector<uint8_t>& bytes) {
            w.number(bytes.size());
            w.out.insert(w.out.end(), bytes.begin(), bytes.end());
        };
        w.number(FORMAT);
        part(MachineState::Saving::program(m));
        part(MachineState::Saving::memory(m));
        for (const uint64_t id: MachineState::Saving::keys_of(m.kept_.own())) {
            w.number(id);
            (void)MachineState::Saving::rule(w, m, id);         // a type's texts are in memory
        }
        const Circuit& c = m.program_.circuit();
        for (const flow::Symbols* const texts: {&c.symbols(), &c.records().table()}) {
            w.number(texts->numbers());
            for (Word n = 0; n < texts->numbers(); n++) {
                put_text(w, *texts, n);
            }
        }
        name_ = block_hash(w.out);
    });
    return name_;
}

// ---- Reading

Expected<bool> MachineState::open(Shelf& to, Machine& m, Between between)
{
    Machine::Texts later;
    if (between) {
        later = [between = std::move(between)](uint64_t id) -> Expected<std::string> {
            LOGOS_TRY(Shelf* const shelf, between());
            return Saving::text_of(*shelf, id);
        };
    }
    SealedShelf shelf(to);
    has_.reset();
    next_.reset();
    stats_ = {};
    for (auto* const of: {&texts_[0], &texts_[1], &edges_}) {
        of->clear();
    }
    LOGOS_TRY(const auto directory, bytes_of(shelf, DIRECTORY));
    if (m.log_ || !m.marks_.empty() || !m.past_.empty() || (Saving::touched(m) && !m.journal_)) {
        return make_error(ErrorCode::CONFLICT, "a machine is kept from between two steps on, once, and before anything is supposed");
    }
    if (directory.empty()) {
        // Nothing at all, or what is there has lost its beginning, and is not to be written over.
        bool some = false;
        LOGOS_TRY_VOID(shelf.each(shelf_at(DIRECTORY), shelf_at(END), [&](int64_t, std::span<const uint8_t>) -> Expected<bool> {
            some = true;
            return false;
        }));
        if (some) {
            return cannot_be_read("directory, which is not there");
        }
        Circuit& c = m.program_.circuit();
        c.watch_edges();
        texts_of(c, 0).watch();
        texts_of(c, 1).watch();
        m.log_ = std::make_unique<MachineLog>();
        m.keep_journal();
        m.texts_ = std::move(later);
        return false;
    }
    if (m.user_.rels.size() != (m.type_ ? m.user_.rels.below() : Machine().user_.rels.size()) || !m.kept_.own().empty() || m.time_ || Saving::touched(m)) {
        return make_error(ErrorCode::CONFLICT, "there is a machine on the shelf, and it goes into one that has nothing yet");
    }
    PackReader r(directory);
    Of of;
    of.read(r);
    if (of.format < OLDEST || of.format > FORMAT) {
        return make_error(ErrorCode::UNSUPPORTED, "the machine was kept in format {}, and this version of the program knows {}", of.format, FORMAT);
    }
    if (of.type && !m.type_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the machine is of the type {}, and was opened without one", Of::text(*of.type));
    }
    if (!of.type && m.type_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the machine is of no type, and was opened with the type {}", Of::text(m.type_->name()));
    }
    if (of.type && *of.type != m.type_->name()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the machine is of the type {}, and was opened with the type {}", Of::text(*of.type),
                          Of::text(m.type_->name()));
    }
    Image has;
    bool derive = r.number() != ROWS || r.byte() == 0 || settings_.derive;
    derive = derive || (m.type_ && of.numbers != m.type_->machine().circuit().numbering());
    has.bytes = r.number();
    has.rules = r.number();
    has.tables.read(r);
    std::vector<StateWaiting> waiting;
    times(r, [&] {
        StateWaiting& w = waiting.emplace_back();
        w.relation = r.name();
        w.is = StateWaiting::Kind(r.byte());
        w.level = get_int(r);
        w.rows = r.number();
        w.columns = r.number();
        w.cells.resize(r.count());
        r.words(w.cells.size(), [&](size_t i, Word c) { w.cells[i] = c; });
    });
    std::vector<uint64_t> came;
    times(r, [&] { came.push_back(r.number()); });
    // How many there have to be of what is in many values, of which one could be missing.
    const uint64_t rules = r.number(), used[2]{r.number(), r.number()}, young_bytes = r.number();
    if (!r.ok || r.more()) {
        return cannot_be_read("directory");
    }

    // Texts before all else: the cells and the rules have their numbers.
    Circuit& c = m.program_.circuit();
    for (size_t table = 0; table < 2; table++) {
        std::map<Word, std::string> texts;
        LOGOS_TRY(const bool ok, read_texts(shelf, TEXTS, table, texts));
        if (!ok || texts.size() != used[table]) {
            return cannot_be_read("texts");
        }
        const std::vector<std::pair<Word, std::string_view>> all(texts.begin(), texts.end());
        texts_of(c, table).restore(all);
        texts_of(c, table).watch();
    }
    LOGOS_TRY(const auto program, bytes_of(shelf, PROGRAM));
    PackReader p(program);
    Saving::Budgets budgets;
    LOGOS_TRY_VOID(Saving::program(p, m, of, budgets));
    if (!derive && of.stepped) {
        Numbers numbers;
        LOGOS_TRY(const auto patterns, bytes_of(shelf, PATTERNS));
        PackReader n(patterns);
        numbers.patterns_end = n.number();
        numbers.edges_end = n.number();
        numbers.widths = n.number();
        get_all(n, numbers.patterns, 0);
        bool ok = n.ok;
        LOGOS_TRY_VOID(shelf.each(shelf_at(EDGES), shelf_at(EDGES + 1), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader of(v);
            get_all(of, numbers.edges, uint64_t(at - shelf_at(EDGES)) * PIECE_EDGES);
            ok = ok && of.ok;
            return ok;
        }));
        if (!ok) {
            return cannot_be_read("numbers");
        }
        LOGOS_TRY_VOID(c.expect(std::move(numbers)));
    }
    if (budgets.asked) {
        LOGOS_TRY_VOID(c.have_budgets());
    }
    for (const auto& [relation, levels]: budgets.are) {
        LOGOS_TRY_VOID(c.set_budget(relation, levels));
    }
    LOGOS_TRY(const auto memory, bytes_of(shelf, MEMORY));
    PackReader b(memory);
    Saving::Rules read;
    bool ok = Saving::memory(b, m, of, read);
    for (const uint64_t id: read.gone) {
        ok = ok && m.kept_.contains(id);
        if (ok) {
            m.delist(id, *m.kept_.extract(id));
        }
    }
    if (!ok) {
        return cannot_be_read("memory");
    }
    const auto texts = later ? std::make_shared<Saving::Texts>() : nullptr;
    if (later) {
        m.texts_ = [texts](uint64_t id) -> Expected<std::string> {
            const auto it = texts->all.find(id);
            return it == texts->all.end() ? Expected<std::string>(cannot_be_read(std::format("rule {}", id))) : std::string(it->second);
        };
    }
    LOGOS_TRY_VOID(shelf.each(shelf_at(RULES), shelf_at(RULES + 1), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
        PackReader of(v);
        ok = Saving::rule(of, uint64_t(at - shelf_at(RULES)), m, texts.get());
        return ok;
    }));
    ok = ok && m.kept_.own().size() == rules;
    for (const auto& [id, one]: read.own) {
        ok = ok && m.kept_.contains(id) && one.times > 0;
        if (ok) {
            auto& k = m.kept_.change(id);
            k.times = one.times;
            k.momentary = one.momentary;
            k.places = one.places;
        }
    }
    ok = ok && std::ranges::all_of(read.stirred, [&](uint64_t id) { return m.type_ && m.type_->machine().kept_.contains(id); });
    if (!ok) {
        return cannot_be_read("rules");
    }
    m.stirred_.insert(read.stirred.begin(), read.stirred.end());
    LOGOS_TRY_VOID(shelf.poll());
    LOGOS_TRY_VOID(Saving::rules(m, read));

    // The rows. Another build may have made other patterns of the same rules, and the tables are then not theirs.
    const auto named = has.tables.by_name();
    if (!named) {
        return cannot_be_read("directory");
    }
    uint64_t broken = 0;
    std::map<uint32_t, std::vector<std::vector<uint8_t>>> young;       // by table: rows that were in no run
    LOGOS_TRY(const auto newest, bytes_of(shelf, YOUNG));
    PackReader y(newest);
    while (y.more()) {
        const auto table = uint32_t(y.number());
        const auto rows = y.text();
        ok = ok && table < has.tables.tables.size();
        young[table].emplace_back(rows.begin(), rows.end());
    }
    if (!ok || !y.ok || newest.size() != young_bytes) {
        return cannot_be_read("newest rows");
    }
    const auto rows = [&](uint32_t table) -> Expected<Arrangement> {
        LOGOS_TRY(auto a, has.tables.rows(shelf, TABLES, table, broken));
        if (!a) {
            return cannot_be_read(std::format("run {}", broken));
        }
        for (const auto& packed: young[table]) {
            PackReader of(packed);
            SortedRows s{.rows = of.number(), .columns = a->columns()};
            if (s.rows > packed.size() * 64 || s.rows > Arrangement::YOUNG) {
                return cannot_be_read("newest rows");
            }
            s.cells.resize(s.rows * (s.columns + 1));
            for (size_t k = 0; k < s.columns; k++) {
                of.words(s.rows, [to = s.cells.data() + k * s.rows](size_t i, Word w) { to[i] = w; });
            }
            of.words(s.rows, [to = s.cells.data() + s.columns * s.rows](size_t i, Word w) { to[i] = std::bit_cast<Word>(flow::int_of_word(w)); });
            if (!of.ok) {
                return cannot_be_read("newest rows");
            }
            LOGOS_TRY(const auto batch, s.batch());
            LOGOS_TRY_VOID(a->add(batch.view()));
        }
        return std::move(*a);
    };
    derive = of.stepped && (derive || !c.as_expected());
    if (!of.stepped) {
        LOGOS_TRY_VOID(Saving::told_rules(m));                  // all waits for the first step
    }
    else if (!derive) {
        LOGOS_TRY_VOID(c.hold_edges(came));
    }
    if (of.stepped) {
        // The edges are there, and no row but what is asked for by none: a recursion with such ones may be cut.
        do {
            LOGOS_TRY_VOID(c.step());
        } while (!c.finished());
    }
    std::vector<std::pair<uint64_t, Arrangement>> tables;
    if (of.stepped && !derive) {
        // One of rules that are gone has no place in the circuit, and its rows come to nothing.
        const auto places = c.places();
        for (const auto& [name, table]: *named) {
            LOGOS_TRY(auto a, rows(table));
            const auto at = places(has.tables.tables[table].name);
            // Nor has an empty one of another width, as of a relation of ours that got a column.
            const bool fits = at && a.columns() == at->second;
            derive = derive || (!fits && !cancels_out(a));
            if (!derive && fits) {
                tables.emplace_back(at->first, std::move(a));
            }
        }
    }
    if (!of.stepped) {
        // Nothing was derived, and nothing has a number that anybody knows.
    }
    else if (!derive) {
        LOGOS_TRY_VOID(c.restore(std::move(tables), [](const TakeRows&) -> Expected<void> { return {}; }, std::move(waiting)));
    }
    else {
        tables.clear();
        c.expect_no_more();
        const auto own = Saving::rules_relation(m);
        LOGOS_TRY_VOID(Saving::told_rules(m));
        std::vector<size_t> watches;
        for (const auto& [inner, w]: m.watches_) {
            if (!w.begins_as && !w.began) {
                watches.push_back(inner);
            }
        }
        for (const size_t inner: watches) {
            m.watches_.change(inner).compare = true;            // what waited is there now
        }
        for (size_t i = 0; i < m.program_.declared().rels.size(); i++) {
            const auto it = named->find(SavedTables::key(c.facts_name(i)));
            if (it == named->end() || (own && i == m.known_[*own].base)) {
                continue;
            }
            LOGOS_TRY(const auto a, rows(it->second));
            Row row(a.columns());
            for (const auto& run: a.runs()) {
                for (size_t n = 0; n < run.rows.rows(); n++) {
                    for (size_t k = 0; k < row.size(); k++) {
                        row[k] = run.rows.column(k)[n];
                    }
                    LOGOS_TRY_VOID(c.change(i, row, run.rows.weights()[n]));
                }
            }
        }
        do {
            LOGOS_TRY_VOID(c.step());
        } while (!c.finished());
    }
    c.watch_edges();
    has_ = std::move(has);
    anew_ = derive || !of.stepped;
    stats_.derived = derive;
    stats_.image = has_->bytes;

    // What was done since.
    std::vector<uint8_t> record;
    LOGOS_TRY_VOID(shelf.each(shelf_at(RECORD), shelf_at(END), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
        if (at != shelf_at(RECORD, has_->record_values++)) {
            return cannot_be_read("record");
        }
        record.insert(record.end(), v.begin(), v.end());
        return true;
    }));
    m.touched_since_ = m.given_in_part_ = !of.stepped && m.type_ && m.type_->machine().touched_since_;
    m.log_ = std::make_unique<MachineLog>();
    LOGOS_TRY_VOID(MachineLog::replay(m, record));
    m.set_history(0);
    m.log_->taken(m.log_->bytes().size());
    stats_.record = record.size();
    stats_.steps = m.log_->steps();
    if (derive) {
        m.log_->need_image();
    }
    m.texts_ = std::move(later);
    if (!m.cuts_ && of.format < 3) {
        bool budget = false;
        for (size_t i = 0; i < m.program_.declared().rels.size(); i++) {
            budget |= c.budget(i).has_value();
        }
        if (budget) {
            LOGOS_TRY_VOID(m.guard());
            m.log_->need_image();
        }
    }
    return true;
}

// ---- Writing

bool MachineState::unsaved(const Machine& m) const noexcept { return m.log_ && (!has_ || m.log_->firm() > 0); }

Expected<void> MachineState::write(Shelf& to, Machine& m)
{
    SealedShelf shelf(to);
    if (!m.log_) {
        return make_error(ErrorCode::CONFLICT, "the machine is not kept: it was not opened");
    }
    if (!m.ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step, and is not kept so");
    }
    next_.reset();
    next_image_ = false;
    taken_ = 0;
    wrote_.clear();
    MachineLog& log = *m.log_;
    const uint64_t replay = log.rows() * REPLAY_ROW + log.length() * REPLAY_BYTE;
    const bool much = has_ && replay > settings_.least && double(replay) > settings_.part * double(has_->bytes);
    const bool must = !has_ || log.past();
    if (m.marks_.empty() && (must || (much && put_off_ != log.steps()))) {
        LOGOS_TRY(const bool made, image(shelf, m, must));
        if (made) {
            return {};
        }
        put_off_ = log.steps();                 // the next step settles it
    }
    if (must) {
        return {};                              // waits for the supposition's end
    }
    taken_ = log.firm();
    next_ = has_;
    LOGOS_TRY_VOID(put_bytes(shelf, RECORD, next_->record_values, log.bytes().first(taken_)));
    next_->record_values += shelf_values(taken_);
    return {};
}

Expected<bool> MachineState::image(SealedShelf& shelf, Machine& m, bool must)
{
    // Without what was given since the last step, which is told anew after it.
    const auto said = m.said_;
    const auto given = m.given_rows_;
    auto ahead = std::move(m.ahead_);
    const bool some = !said.empty() || !given.empty();
    if (some) {
        const bool part = std::exchange(m.part_, true);
        auto st = m.take_all_back();
        m.part_ = part;
        LOGOS_TRY_VOID(std::move(st));
    }
    bool settled = true;
    const auto put = [&]() -> Expected<bool> {
        Circuit& c = m.program_.circuit();
        // Rules of the machine's own may have come with something that was refused or taken back, and stay.
        std::vector<uint64_t> came;
        const bool stepped = c.stepped();       // before the first step all waits, and an open leaves it so
        LOGOS_TRY(const bool waits, stepped ? c.something_waits(&came) : Expected<bool>(false));
        if (waits && !must) {
            return false;
        }
        settled = !waits;                       // the tables are what the rules make, but for those that came
        for (size_t t = 0; t < 2; t++) {
            for (const Word n: texts_of(c, t).touched()) {
                texts_[t].insert(n / PIECE_TEXTS);
            }
        }
        for (const uint64_t n: c.touched_edges()) {
            edges_.insert(n / PIECE_EDGES);
        }
        const bool anew = !has_ || anew_;
        next_image_ = true;
        Image now;
        uint64_t fixed = 0;
        LOGOS_TRY_VOID(shelf.drop(shelf_at(DIRECTORY), shelf_at(anew ? END : RULES)));
        LOGOS_TRY_VOID(shelf.drop(shelf_at(RECORD), shelf_at(END)));
        const auto whole = [&](uint64_t kind, const std::vector<uint8_t>& bytes) {
            fixed += bytes.size();
            return put_bytes(shelf, kind, 0, bytes);
        };
        // Tables.
        PackWriter young;
        TablesWriter tables(shelf, TABLES, anew ? nullptr : &has_->tables);
        for (const auto& t: c.state()) {
            LOGOS_TRY(const uint32_t id, tables.add(t.name, *t.rows, [&](uint32_t table, BatchView b) {
                PackWriter w;
                w.rows(b.rows(), b.columns(), [&](size_t k) { return b.column(k); }, b.weights());
                young.number(table);
                young.number(w.out.size());
                young.out.insert(young.out.end(), w.out.begin(), w.out.end());
            }));
            (void)id;
        }
        LOGOS_TRY(now.tables, tables.done());
        LOGOS_TRY_VOID(whole(YOUNG, young.out));
        // The program, the machine's memory, its rules.
        auto declared = Saving::program(m);
        Saving::definitions(declared, m);
        LOGOS_TRY_VOID(whole(PROGRAM, declared));
        LOGOS_TRY_VOID(whole(MEMORY, Saving::memory(m)));
        uint64_t rules = anew ? 0 : has_->rules;
        const auto of_type = [&](uint64_t id) { return m.type_ && m.type_->machine().kept_.contains(id); };
        const auto rule = [&](uint64_t id) -> Expected<void> {
            if (of_type(id)) {
                return {};                      // what is another with it here is in the memory
            }
            const int64_t at = shelf_at(RULES, id);
            if (!anew) {
                LOGOS_TRY_VOID(shelf.each(at, at + 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
                    rules -= v.size();
                    return true;
                }));
            }
            if (!m.kept_.contains(id)) {
                return anew ? Expected<void>{} : shelf.drop(at, at + 1);
            }
            PackWriter w;
            LOGOS_TRY_VOID(Saving::rule(w, m, id));
            wrote_.push_back(id);
            rules += w.out.size();
            return shelf.put(at, w.out);
        };
        if (anew) {
            for (const uint64_t id: Saving::keys_of(m.kept_.own())) {
                LOGOS_TRY_VOID(rule(id));
            }
        }
        else {
            for (const uint64_t id: m.log_->rules()) {
                LOGOS_TRY_VOID(rule(id));
            }
        }
        now.rules = rules;
        // Texts, numbers.
        for (size_t t = 0; t < 2; t++) {
            LOGOS_TRY_VOID(put_texts(shelf, TEXTS, c, t, anew ? nullptr : &texts_[t]));
        }
        const std::vector<uint64_t> pieces(edges_.begin(), edges_.end());
        const Numbers numbers = anew ? c.numbers() : c.numbers(PIECE_EDGES, pieces);
        PackWriter w;
        w.number(numbers.patterns_end);
        w.number(numbers.edges_end);
        w.number(numbers.widths);
        put_all(w, numbers.patterns, 0, numbers.patterns.size(), 0);
        LOGOS_TRY_VOID(whole(PATTERNS, w.out));
        if (!anew) {
            for (const uint64_t p: pieces) {
                LOGOS_TRY_VOID(shelf.drop(shelf_at(EDGES, p), shelf_at(EDGES, p + 1)));
            }
        }
        for (size_t i = 0; i < numbers.edges.size();) {
            const uint64_t piece = numbers.edges[i].second / PIECE_EDGES;
            const size_t from = i;
            while (i < numbers.edges.size() && numbers.edges[i].second / PIECE_EDGES == piece) {
                i++;
            }
            w.out.clear();
            put_all(w, numbers.edges, from, i, piece * PIECE_EDGES);
            LOGOS_TRY_VOID(shelf.put(shelf_at(EDGES, piece), w.out));
        }
        // The directory.
        now.bytes = now.tables.bytes + now.rules + fixed + c.symbols().bytes() + c.records().bytes() + numbers.edges_end * EDGE_BYTES;
        w.out.clear();
        w.number(FORMAT);
        w.byte(m.type_ != nullptr);
        if (m.type_) {
            w.name(m.type_->name());
            w.name(m.type_->machine().circuit().numbering());
        }
        w.byte(stepped);
        w.number(ROWS);
        w.byte(settled);
        w.number(now.bytes);
        w.number(now.rules);
        now.tables.write(w);
        const auto waiting = c.waiting();
        w.number(waiting.size());
        for (const auto& x: waiting) {
            w.name(x.relation);
            w.byte(uint8_t(x.is));
            put_int(w, x.level);
            w.number(x.rows);
            w.number(x.columns);
            w.number(x.cells.size());
            w.words(x.cells.size(), [&](size_t i) { return x.cells[i]; });
        }
        put_numbers(w, came);
        w.number(uint64_t(std::ranges::count_if(m.kept_.own(), [&](const auto& k) { return !of_type(k.first); })));
        for (size_t t = 0; t < 2; t++) {
            w.number(texts_of(c, t).size());
        }
        w.number(young.out.size());
        LOGOS_TRY_VOID(put_bytes(shelf, DIRECTORY, 0, w.out));
        next_ = std::move(now);
        return true;
    };
    auto st = put();
    first_.clear();
    first_rules_.clear();
    if (some) {
        // The new record begins with it; the old one stays till the commit.
        auto log = std::exchange(m.log_, std::make_unique<MachineLog>());
        auto again = m.give_again(said, given);
        first_.assign(m.log_->bytes().begin(), m.log_->bytes().end());
        first_rules_ = std::move(m.log_->rules());
        m.log_ = std::move(log);
        if (!again) {
            m.ok_ = false;
            return std::unexpected(std::move(again.error()));
        }
        if (st && *st) {
            if (auto more = put_bytes(shelf, RECORD, 0, first_); !more) {
                st = std::unexpected(std::move(more.error()));
            }
            next_->record_values = shelf_values(first_.size());
        }
    }
    m.ahead_ = std::move(ahead);
    next_settled_ = settled;
    return st;
}

void MachineState::done(Machine& m, bool committed) noexcept
{
    if (committed && next_) {
        has_ = std::move(next_);
        if (next_image_) {
            m.log_->image_made(first_.size(), std::move(first_rules_));
            for (const uint64_t id: wrote_) {
                if (m.texts_ && m.kept_.contains(id)) {
                    m.kept_.change(id).bytes = {};      // the shelf has it
                }
            }
            for (auto* const of: {&texts_[0], &texts_[1], &edges_}) {
                of->clear();
            }
            anew_ = false;
            put_off_.reset();
            stats_.settled = next_settled_;
            stats_.images++;
            stats_.image = has_->bytes;
            stats_.record = first_.size();
        }
        else {
            m.log_->taken(taken_);
            stats_.record += taken_;
        }
    }
    next_.reset();
    next_image_ = false;
    taken_ = 0;
    wrote_.clear();
    first_.clear();
    first_rules_.clear();
}

}
