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
constexpr uint64_t FORMAT = 1;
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

    // What was declared, by the user and by the machine itself.
    static std::vector<uint8_t> program(const Machine& m)
    {
        PackWriter w;
        pack(w, m.user_);
        const auto& inner = m.program_.declared();
        const Circuit& c = m.program_.circuit();
        w.number(inner.rels.size());
        for (size_t i = 0; i < inner.rels.size(); i++) {
            pack(w, inner.rels[i]);
            w.number(c.stage(i));
            put_maybe(w, c.budget(i));
        }
        w.number(m.phases_.size());
        for (const auto& p: m.phases_) {
            w.text(p);
        }
        return std::move(w.out);
    }
    static Expected<void> program(PackReader& r, Machine& m)
    {
        ee::Program user = unpack_program(r), inner;
        inner.records = user.records;
        inner.adts = user.adts;
        const auto& own = m.program_.declared().rels;
        const size_t known = own.size();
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
        std::vector<std::string> phases;
        times(r, [&] { phases.emplace_back(r.text()); });
        if (!r.ok || phases.empty()) {
            return cannot_be_read("program");
        }
        if (!alike || user.rels.size() < known || stages.size() < known) {
            return make_error(ErrorCode::UNSUPPORTED, "the machine was kept by another version of the program, with other relations of its own");
        }
        LOGOS_TRY_VOID(m.program_.declare(inner));
        Circuit& c = m.program_.circuit();
        for (size_t i = 0; i < stages.size(); i++) {
            c.set_key(i, m.program_.declared().rels[i].name);
            c.set_stage(i, stages[i].first);
            if (stages[i].second) {
                LOGOS_TRY_VOID(c.set_budget(i, stages[i].second));
            }
        }
        m.user_.records = user.records;
        m.user_.adts = user.adts;
        m.user_.types = user.types;
        for (size_t i = known; i < user.rels.size(); i++) {
            m.demands_ = m.demands_ || user.rels[i].demand;
            m.user_.add_rel(std::move(user.rels[i]));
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
        w.number(m.known_.size());
        for (size_t i = 0; i < m.known_.size(); i++) {
            const Known& k = m.known_[i];
            const Machine::Holds& h = m.has_[i];
            w.number(k.base);
            put_maybe(w, k.waits);
            w.number(k.wishes.size());
            for (const auto& [phase, x]: k.wishes) {
                w.number(phase);
                wish(w, x);
            }
            by_phase(w, k.versions);
            w.number(h.pending.size());
            for (const auto& [row, on]: h.pending) {
                put_row(w, row);
                w.byte(on);
            }
            put_rows(w, h.taken_back);
            put_rows(w, h.alive);
            w.byte(uint8_t(k.given | k.rests << 1 | k.denies << 2));
            put_maybe(w, k.phase);
            w.byte(uint8_t(k.sys));
            w.number(k.of);
            by_phase(w, k.sights);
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
            by_phase(w, k.answered);
        }
        w.number(m.watches_.size());
        for (const auto& [inner, x]: m.watches_) {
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
        w.number(m.fresh_.size());
        for (const auto& [v, from]: m.fresh_) {
            w.number(v);
            w.number(from.first);
            wish(w, from.second);
        }
        w.number(m.unused_.size());
        for (const auto& [name, inner]: m.unused_) {
            w.number(inner);
        }
        put_numbers(w, m.unfilled_);
        w.number(m.named_.size());
        for (const auto& [inner, n]: m.named_) {
            w.number(inner);
            w.number(n.relation);
            w.byte(uint8_t(n.change));
        }
        w.number(m.wish_of_.size());
        for (const auto& [inner, of]: m.wish_of_) {
            w.number(inner);
            w.number(of.first);
            w.number(of.second);
        }
        for (const auto* const forms: {&m.forms_, &m.spare_}) {
            w.number(forms->size());
            for (const auto& [f, at]: *forms) {
                w.number(f.relation);
                w.number(f.known);
                w.number(f.stage);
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
        return std::move(w.out);
    }
    // The program is there, and no rules yet.
    static bool memory(PackReader& r, Machine& m)
    {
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
        m.known_ = {};
        m.has_ = {};
        m.busy_.clear();
        times(r, [&] {
            Known& k = m.known_.emplace_back();
            Machine::Holds& h = m.has_.emplace_back();
            k.base = in(r.number());
            k.waits = maybe_of(r);
            times(r, [&] {
                const size_t phase = r.number();
                k.wishes.emplace(phase, wish(r));
            });
            k.versions = by_phase(r);
            times(r, [&] {
                Row row = row_of(r);
                h.pending.emplace(std::move(row), r.byte());
            });
            h.taken_back = rows_of<std::set<Row>>(r);
            h.alive = rows_of<std::vector<Row>>(r);
            const uint8_t flags = r.byte();
            k.given = flags & 1;
            k.rests = flags & 2;
            k.denies = flags & 4;
            k.phase = maybe_of(r);
            k.sys = Machine::Sys(r.byte());
            k.of = of(r.number());
            k.sights = by_phase(r);
            times(r, [&] { h.latest.push_back(rows_of<std::vector<Row>>(r)); });
            times(r, [&] {
                const size_t to = r.number(), phase = r.number();
                h.shown.emplace(std::pair{to, phase}, rows_of<std::vector<Row>>(r));
            });
            k.answered = by_phase(r);
            for (const auto* const numbers: {&k.versions, &k.sights, &k.answered}) {
                for (const auto& [phase, relation]: *numbers) {
                    in(relation);
                }
            }
        });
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
            x.compare = !x.begins_as && !x.began;
            m.watches_.emplace(watched, std::move(x));
        });
        times(r, [&] {
            const size_t v = in(r.number()), from = in(r.number());
            m.fresh_.emplace(v, std::pair{from, wish(r)});
        });
        times(r, [&] {
            if (const size_t n = in(r.number()); fits) {
                m.unused_.emplace(m.inner_name(n), n);
            }
        });
        times(r, [&] { m.unfilled_.insert(in(r.number())); });
        m.named_.clear();
        times(r, [&] {
            const size_t n = in(r.number()), relation = of(r.number());
            m.named_.emplace(n, Machine::Named{relation, char(r.byte())});
        });
        times(r, [&] {
            const size_t n = in(r.number()), phase = r.number();
            m.wish_of_.emplace(n, std::pair{phase, of(r.number())});
        });
        for (auto* const forms: {&m.forms_, &m.spare_}) {
            times(r, [&] {
                Form f{};
                f.relation = of(r.number());
                f.known = r.number();
                f.stage = r.number();
                const size_t rows = in(r.number()), asked = in(r.number());
                forms->emplace(f, Machine::FormAt{rows, asked});
                m.form_of_.emplace(rows, f);
                m.form_of_.emplace(asked, f);
            });
        }
        times(r, [&] {
            const int64_t at = get_int(r);
            const size_t relation = of(r.number());
            m.timers_.emplace(at, std::pair{relation, row_of(r)});
        });
        if (!r.ok || r.more() || !fits || m.known_.size() != user) {
            return false;
        }
        m.special_ = {};
        m.user_of_.clear();
        for (size_t i = 0; i < user; i++) {
            if (m.kind(i) == ee::RelKind::plain) {
                m.user_of_.emplace(m.known_[i].base, i);
            }
            if (m.kind(i) != ee::RelKind::plain && m.known_[i].sys != Machine::Sys::unanswered) {
                m.special_.push_back(i);
            }
            // Those that a step looks at: what was wished may still be so, with no change that says it.
            const Machine::Holds& h = m.has_[i];
            if (!m.known_[i].wishes.empty() || !h.pending.empty() || !h.taken_back.empty() || !h.alive.empty() || !h.latest.empty() || !h.shown.empty()) {
                m.held(i);
            }
        }
        return true;
    }

    static void rule(PackWriter& w, const Kept& k)
    {
        w.text(k.bytes);
        w.text(k.file);
        w.number(k.phase);
        w.number(k.head);
        w.number(k.times);
        w.byte(k.on_event);
        put_numbers(w, k.rests_on);
        put_numbers(w, k.reads);
        put_numbers(w, k.aside);
        w.text(k.product);
    }
    static bool rule(PackReader& r, uint64_t id, Machine& m)
    {
        Kept k;
        k.bytes = r.text();
        k.file = r.text();
        k.phase = r.number();
        k.head = r.number();
        k.times = r.number();
        k.on_event = r.byte();
        times(r, [&] { k.rests_on.insert(r.number()); });
        times(r, [&] { k.reads.insert(r.number()); });
        times(r, [&] { k.aside.push_back(r.number()); });
        k.product = r.text();
        const auto wrong = [&](size_t relation) { return relation >= m.known_.size(); };
        if (!r.ok || r.more() || k.times == 0 || k.phase >= m.phases_.size() || wrong(k.head) || std::ranges::any_of(k.reads, wrong)
            || std::ranges::any_of(k.rests_on, wrong) || std::ranges::any_of(k.aside, wrong)) {
            return false;
        }
        m.enlist(id, k);
        m.kept_.emplace(id, std::move(k));
        return true;
    }

    // The circuit's rules, as the machine makes them of its own. All that they name is there: nothing new is made.
    static Expected<void> rules(Machine& m)
    {
        const size_t relations = m.program_.declared().rels.size();
        m.finding_ = true;                      // a form that is not there is an error
        m.coming_ = 0;
        for (size_t i = 0; i < m.known_.size(); i++) {
            const Known& k = m.known_[i];
            for (const auto& [phase, version]: k.versions) {
                const auto of = k.wishes.find(phase);
                if (of == k.wishes.end()) {
                    return cannot_be_read("memory");
                }
                LOGOS_TRY(const size_t from, m.seen(i, phase));
                LOGOS_TRY_VOID(m.own_rule(version, {{of->second.in, true}}, 1));
                LOGOS_TRY_VOID(of->second.out ? m.own_rule(version, {{from, true}, {*of->second.out, false}}, 1) : m.own_rule(version, {{from, true}}, 1));
            }
            if (k.sys == Machine::Sys::unanswered) {
                for (const auto& [phase, inner]: k.sights) {
                    LOGOS_TRY_VOID(m.unanswered(k.of, phase, 1));
                }
            }
            else if (!k.sights.empty() && (k.sys == Machine::Sys::fired || k.sys == Machine::Sys::rounds)) {
                m.program_.circuit().watch(true);
            }
        }
        for (const auto& [inner, w]: m.watches_) {
            LOGOS_TRY_VOID(m.own_rule(w.came, {{inner, true}, {w.before, false}}, 1));
            LOGOS_TRY_VOID(m.own_rule(w.went, {{w.before, true}, {inner, false}}, 1));
        }
        std::vector<uint64_t> ids;
        for (const auto& [id, k]: m.kept_) {
            ids.push_back(id);
        }
        std::ranges::sort(ids);
        for (const uint64_t id: ids) {
            LOGOS_TRY_VOID(m.put(id, 1));
        }
        m.finding_ = false;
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
        m.gone_.clear();
        m.moved_.clear();
        if (m.program_.declared().rels.size() != relations) {
            return cannot_be_read("memory: the rules need more relations than there are");
        }
        return {};
    }
};

// ---- Reading

Expected<bool> MachineState::open(Shelf& to, Machine& m)
{
    SealedShelf shelf(to);
    has_.reset();
    next_.reset();
    stats_ = {};
    for (auto* const of: {&texts_[0], &texts_[1], &edges_}) {
        of->clear();
    }
    LOGOS_TRY(const auto directory, bytes_of(shelf, DIRECTORY));
    if (m.type_) {
        return make_error(ErrorCode::UNSUPPORTED, "a machine of a type cannot be kept yet");
    }
    if (m.log_ || !m.marks_.empty() || !m.past_.empty() || (m.touched_since_ && !m.journal_)) {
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
        return false;
    }
    if (m.user_.rels.size() != Machine().user_.rels.size() || !m.kept_.empty() || m.time_ || m.touched_since_) {
        return make_error(ErrorCode::CONFLICT, "there is a machine on the shelf, and it goes into one that has nothing yet");
    }
    PackReader r(directory);
    if (const uint64_t format = r.number(); format != FORMAT) {
        return make_error(ErrorCode::UNSUPPORTED, "the machine was kept in format {}, and this version of the program knows {}", format, FORMAT);
    }
    Image has;
    bool derive = r.number() != ROWS || r.byte() == 0 || settings_.derive;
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
    LOGOS_TRY_VOID(Saving::program(p, m));
    if (!derive) {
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
    LOGOS_TRY(const auto memory, bytes_of(shelf, MEMORY));
    PackReader b(memory);
    bool ok = Saving::memory(b, m);
    if (!ok) {
        return cannot_be_read("memory");
    }
    LOGOS_TRY_VOID(shelf.each(shelf_at(RULES), shelf_at(RULES + 1), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
        PackReader of(v);
        ok = Saving::rule(of, uint64_t(at - shelf_at(RULES)), m);
        return ok;
    }));
    if (!ok || m.kept_.size() != rules) {
        return cannot_be_read("rules");
    }
    LOGOS_TRY_VOID(shelf.poll());
    LOGOS_TRY_VOID(Saving::rules(m));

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
    derive = derive || !c.as_expected();
    if (!derive) {
        LOGOS_TRY_VOID(c.hold_edges(came));
    }
    LOGOS_TRY_VOID(c.step());                   // the edges are there, and no row
    std::vector<std::pair<uint64_t, Arrangement>> tables;
    if (!derive) {
        // One of rules that are gone has no place in the circuit, and its rows come to nothing.
        std::unordered_map<std::string, uint64_t> places;
        std::unordered_map<std::string, size_t> columns;
        for (const auto& t: c.state()) {
            places.emplace(SavedTables::key(t.name), t.at);
            columns.emplace(SavedTables::key(t.name), t.rows->columns());
        }
        for (const auto& [name, table]: *named) {
            LOGOS_TRY(auto a, rows(table));
            const auto at = places.find(name);
            derive = derive || (at == places.end() ? !cancels_out(a) : a.columns() != columns.at(name));
            if (!derive && at != places.end()) {
                tables.emplace_back(at->second, std::move(a));
            }
        }
    }
    if (!derive) {
        LOGOS_TRY_VOID(c.restore(std::move(tables), [](const TakeRows&) -> Expected<void> { return {}; }, std::move(waiting)));
    }
    else {
        tables.clear();
        c.expect_no_more();
        for (size_t i = 0; i < m.program_.declared().rels.size(); i++) {
            const auto it = named->find(SavedTables::key(c.facts_name(i)));
            if (it == named->end()) {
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
    anew_ = derive;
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
    m.touched_since_ = m.given_in_part_ = false;
    m.log_ = std::make_unique<MachineLog>();
    LOGOS_TRY_VOID(MachineLog::replay(m, record));
    m.set_history(0);
    m.log_->taken(m.log_->bytes().size());
    stats_.record = record.size();
    stats_.steps = m.log_->steps();
    if (derive) {
        m.log_->need_image();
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
        LOGOS_TRY(const bool waits, c.something_waits(&came));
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
        LOGOS_TRY_VOID(whole(PROGRAM, Saving::program(m)));
        LOGOS_TRY_VOID(whole(MEMORY, Saving::memory(m)));
        uint64_t rules = anew ? 0 : has_->rules;
        const auto rule = [&](uint64_t id) -> Expected<void> {
            const int64_t at = shelf_at(RULES, id);
            if (!anew) {
                LOGOS_TRY_VOID(shelf.each(at, at + 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
                    rules -= v.size();
                    return true;
                }));
            }
            const Machine::Kept* const k = m.kept_.get(id);
            if (!k) {
                return anew ? Expected<void>{} : shelf.drop(at, at + 1);
            }
            PackWriter w;
            Saving::rule(w, *k);
            rules += w.out.size();
            return shelf.put(at, w.out);
        };
        if (anew) {
            std::vector<uint64_t> ids;
            for (const auto& [id, k]: m.kept_) {
                ids.push_back(id);
            }
            std::ranges::sort(ids);
            for (const uint64_t id: ids) {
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
        w.number(m.kept_.size());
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
    first_.clear();
    first_rules_.clear();
}

}
