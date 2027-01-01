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

#include "actor_body.hpp"

#include "reeve.hpp"
#include "vm.hpp"

#include <memoria/flow/batch.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/numeric.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::reeve {

using circuit::PackReader;
using circuit::PackWriter;

namespace {

constexpr size_t None = ~size_t{0};
constexpr int64_t MemoNumbers = 1, MemoActions = 2;

constexpr size_t NoAction = ~size_t{0};

// What the planner takes a table of the bench to have. What is really there is of other actors too, and of what has happened: a plan by that
// would give a replay its rows in another order.
constexpr int64_t PlannedRows = 10'000;
constexpr int StepsAgain = 10;        // ActorBench::step_limit

// For one that nothing was kept of.
class EmptyShelf final: public circuit::Shelf {
public:
    Expected<void> each(int64_t, int64_t, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>&) override { return {}; }
    Expected<void> put(int64_t, std::span<const uint8_t>) override { return {}; }
    Expected<void> drop(int64_t, int64_t) override { return {}; }
};

// After `tries` that failed.
int64_t pause(uint64_t tries) noexcept
{
    constexpr int64_t most = 600;
    return (tries >= 11 ? most : std::min(most, int64_t(1) << (tries - 1))) * USECS_PER_SEC;
}

Param why_param()
{
    Param p;
    p.name = "why";
    p.type.name = "text";
    return p;
}

}

Expected<std::shared_ptr<ActorBench>> make_bench(Session& s, std::shared_ptr<const ActorKind> kind)
{
    auto r = std::make_shared<ActorBench>();
    LOGOS_TRY(r->bench, s.bench(kind->setup));
    LOGOS_TRY_VOID(r->bench->run(0, 0, {}, [&](Ctx& ctx, Storage&) -> Expected<void> {
        state_of(*ctx.session).given = std::shared_ptr<const SessionState::Given>(kind, &kind->modules);
        return {};
    }));
    r->kind = std::move(kind);
    return r;
}

int64_t ActorBench::enter()
{
    if (free_.empty()) return ++last_;
    const int64_t r = free_.back();
    free_.pop_back();
    return r;
}

ActorBody::ActorBody(std::shared_ptr<ActorBench> on, std::string self)
    : on_(std::move(on)), kind_(on_->kind), self_(std::move(self)), number_(on_->enter()), machine_(kind_->type), sets_(kind_->relations.size())
{
    machine_.set_poll([this](size_t rows) { return poll(rows); });
    if (kind_->texts) machine_.set_reader([kind = kind_.get()](std::string_view text, const std::string& file, const ee::Program& declared) { return kind->read(text, file, declared); });
}

ActorBody::~ActorBody()
{
    if (std::ranges::all_of(sets_, [](const Set& s) { return s.empty(); })) {
        on_->leave(number_);
        return;
    }
    const auto gone = on_bench(0, [&](Ctx& ctx) -> Expected<void> {
        ours_ = true;
        for (size_t r = 0; r < sets_.size(); r++) {
            if (sets_[r].empty()) continue;
            std::vector<int64_t> ids;
            for (const auto& [k, rid]: sets_[r]) ids.push_back(rid);
            LOGOS_TRY(const auto rows, st_->read(*tables_[r], ids));
            for (size_t i = 0; i < rows.second.size(); i++) {
                Row old(rows.first.arity());
                rows.first.decode(i, old);
                LOGOS_TRY_VOID(st_->remove(*tables_[r], rows.second[i], old));
            }
        }
        return ctx.poll_interrupt();
    });
    if (gone) on_->leave(number_);    // else rows are there under this number, and nobody is to find them
}

// ---- Rows

ActorBody::Key ActorBody::key_of(size_t relation, std::span<const Word> row) const
{
    std::vector<uint8_t> bytes;
    auto put = [&](const void* p, size_t n) { bytes.insert(bytes.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    const auto& cols = kind_->relations[relation].columns;
    for (size_t i = 0; i < row.size(); i++) {
        if (cols[i].kind == ee::Kind::symbol) {
            const auto s = machine_.circuit().symbols().text(row[i]);
            const uint64_t n = s.size();
            put(&n, sizeof n);
            put(s.data(), s.size());
        }
        else put(&row[i], sizeof(Word));
    }
    return {block_hash(bytes)};
}

Expected<std::vector<Val>> ActorBody::values_of(const std::vector<ActorKind::Column>& cols, std::span<const Param> as, std::span<const Word> row) const
{
    TextPool pool;
    std::vector<Val> r;
    for (size_t i = 0; i < cols.size(); i++) {
        if (cols[i].fact) {
            r.push_back(Val::of_text(fact_text(*kind_, machine_, row[i])));
            continue;
        }
        LOGOS_TRY(const auto v, value_of(cols[i], row[i], machine_.circuit().symbols(), pool));
        LOGOS_TRY(auto x, program_value(cols[i], as[i].type, v));
        r.push_back(std::move(x));
    }
    return r;
}

Expected<ActorBody::Words> ActorBody::words_of(const std::vector<ActorKind::Column>& cols, std::span<const Val> vs)
{
    TextPool pool;
    Words r;
    for (size_t i = 0; i < cols.size(); i++) {
        LOGOS_TRY(const auto v, column_value(cols[i], vs[i], pool));
        LOGOS_TRY(const auto w, word_of(cols[i], v, machine_.symbols()));
        r.push_back(w);
    }
    return r;
}

Expected<Row> ActorBody::row_of(size_t relation, std::span<const Word> row, TextPool& pool) const
{
    const auto& cols = kind_->relations[relation].columns;
    Row r;
    for (size_t i = 0; i < cols.size(); i++) {
        LOGOS_TRY(const auto v, value_of(cols[i], row[i], machine_.circuit().symbols(), pool));
        r.push_back(v);
    }
    r.push_back(Value::of_int(TypeId::int8, number_));
    r.push_back(Value::of_int(TypeId::int8, 0));      // the storage asks for its key
    return r;
}

void ActorBody::add(size_t relation, const Key& key, int64_t rid, Words words, size_t told)
{
    sets_[relation][key] = rid;
    if (kind_->relations[relation].is == Rel::timer) due_.emplace(flow::int_of_word(words[0]), relation, key);
    did_.push_back({relation, key, true, rid, told, std::move(words)});
}
void ActorBody::erase(size_t relation, const Key& key, Words words, size_t told)
{
    const auto it = sets_[relation].find(key);
    did_.push_back({relation, key, false, it->second, told, std::move(words)});
    sets_[relation].erase(it);
    if (kind_->relations[relation].is == Rel::timer) due_.erase({flow::int_of_word(did_.back().words[0]), relation, key});
}
void ActorBody::undo(const Did& d)
{
    const bool timer = kind_->relations[d.relation].is == Rel::timer;
    if (d.put) {
        sets_[d.relation].erase(d.key);
        if (timer) due_.erase({flow::int_of_word(d.words[0]), d.relation, d.key});
        return;
    }
    sets_[d.relation][d.key] = d.rid;
    if (timer) due_.emplace(flow::int_of_word(d.words[0]), d.relation, d.key);
}

// A row of the machine's to the bench, or off it.
Expected<void> ActorBody::put(size_t relation, std::span<const Word> row, bool there)
{
    const Key key = key_of(relation, row);
    const auto at = sets_[relation].find(key);
    if ((at != sets_[relation].end()) == there) return {};
    TextPool pool;
    LOGOS_TRY(const auto values, row_of(relation, row, pool));
    const bool was = std::exchange(ours_, true);
    auto done = [&]() -> Expected<void> {
        if (there) {
            LOGOS_TRY(const int64_t rid, st_->insert(*tables_[relation], values));
            add(relation, key, rid, Words(row.begin(), row.end()), told_.size());
            return {};
        }
        LOGOS_TRY_VOID(st_->remove(*tables_[relation], at->second, values));
        erase(relation, key, Words(row.begin(), row.end()), told_.size());
        return {};
    }();
    ours_ = was;
    return done;
}

// ---- What the storage tells

void ActorBody::changed(const Storage&, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now)
{
    if (ours_ || bad_) return;
    const auto at = std::ranges::find_if(tables_, [&](const auto& x) { return x && x->oid == t.oid; });
    if (at == tables_.end()) return;
    Told e;
    e.relation = size_t(at - tables_.begin());
    e.from = rid;
    e.to = now;
    const auto& cols = kind_->relations[e.relation].columns;
    auto read = [&](const Row& from, Words& to, std::optional<Key>& key) -> Expected<void> {
        for (size_t i = 0; i < cols.size(); i++) {
            const Value& v = from[i];
            LOGOS_TRY(const auto w, word_of(cols[i], v, machine_.symbols()));
            to.push_back(w);
            if (v.type == TypeId::numeric && !v.null) {
                TextPool pool;
                LOGOS_TRY(const auto n, trim_scale(v.n, pool));
                e.plain = e.plain && n.scale == v.n.scale;
            }
        }
        key = key_of(e.relation, to);
        return {};
    };
    if (old) {
        if (auto r = read(*old, e.was_words, e.was); !r) bad_ = std::move(r.error());
    }
    e.plain = true;
    if (row && !bad_) {
        if (auto r = read(*row, e.is_words, e.is); !r) bad_ = std::move(r.error());
    }
    told_.push_back(std::move(e));
}

// A row's place on the bench is by what is in it, and so is the order that a query without ORDER BY reads them in: an actor that is opened
// again goes the way that it went (docs/reeve-actors-design.md, 3). Two rows of one hash, one of some 2^43, stand in the order in which they came.
Expected<int64_t> ActorBody::key(Storage& st, const Table& t, const Row& row, std::optional<int64_t> rid)
{
    const auto of = std::ranges::find_if(tables_, [&](const auto& x) { return x && x->oid == t.oid; });
    if (of == tables_.end()) return sql_error("XX000", std::format("the bench has no table of `{}`", t.name));
    const auto relation = size_t(of - tables_.begin());
    const auto& cols = kind_->relations[relation].columns;
    Words words;
    for (size_t i = 0; i < cols.size(); i++) {
        LOGOS_TRY(const auto w, word_of(cols[i], row[i], machine_.symbols()));
        words.push_back(w);
    }
    constexpr int Bits = 63 - ActorBench::SlotBits;
    const std::vector<uint8_t> none(t.cols.size(), 0);
    for (uint64_t place = key_of(relation, words).h.hi >> (64 - Bits);; place = (place + 1) & ((uint64_t{1} << Bits) - 1)) {
        const auto at = int64_t(place << ActorBench::SlotBits) | number_;
        if (rid == at) return at;
        bool there = false;
        LOGOS_TRY_VOID(st.fetch(t, std::span(&at, 1), [&](int64_t, RowRef) -> Expected<bool> { return !(there = true); }, &none));
        if (!there) return at;
    }
}

void ActorBody::back(size_t mark) noexcept
{
    while (!did_.empty() && did_.size() > given_ && did_.back().told >= mark) {
        undo(did_.back());
        did_.pop_back();
    }
    if (mark < told_.size()) told_.resize(mark);
    settled_ = std::min(settled_, told_.size());
    bad_.reset();
}

// A handler's statement has run: its rows are a set's.
Expected<void> ActorBody::wrote()
{
    if (bad_) return Unexpected(std::move(*std::exchange(bad_, std::nullopt)));
    const size_t from = settled_, to = told_.size();
    settled_ = to;
    for (size_t i = from; i < to; i++) {
        auto& e = told_[i];
        if (!e.was) continue;
        const auto it = sets_[e.relation].find(*e.was);
        if (it != sets_[e.relation].end() && it->second == e.from) erase(e.relation, *e.was, std::move(e.was_words), i);
    }
    for (size_t i = from; i < to; i++) {
        auto& e = told_[i];
        if (!e.is) continue;
        TextPool pool;
        LOGOS_TRY(const auto values, row_of(e.relation, e.is_words, pool));
        if (const int other = kind_->relations[e.relation].other; other >= 0) {
            // What was said of the row before is not so any more.
            const auto o = size_t(other);
            if (const auto it = sets_[o].find(*e.is); it != sets_[o].end()) {
                ours_ = true;
                auto gone = st_->remove(*tables_[o], it->second, values);
                ours_ = false;
                LOGOS_TRY_VOID(std::move(gone));
                erase(o, *e.is, e.is_words, i);
            }
        }
        const bool there = sets_[e.relation].contains(*e.is);
        if (!there) add(e.relation, *e.is, e.to, std::move(e.is_words), i);
        if (!there && e.plain) continue;
        ours_ = true;
        auto done = [&]() -> Expected<void> {
            if (there) return st_->remove(*tables_[e.relation], e.to, values);
            LOGOS_TRY(const int64_t rid, st_->update(*tables_[e.relation], e.to, values, values));
            sets_[e.relation][*e.is] = rid;
            return {};
        }();
        ours_ = false;
        LOGOS_TRY_VOID(std::move(done));
    }
    return {};
}

// What the handlers did, to the machine.
Expected<void> ActorBody::give()
{
    struct Net {
        size_t first;
        int by{};
    };
    std::map<std::pair<size_t, Key>, Net> net;
    for (size_t i = given_; i < did_.size(); i++) net.try_emplace({did_[i].relation, did_[i].key}, Net{i}).first->second.by += did_[i].put ? 1 : -1;
    std::vector<Net> all;
    std::map<std::pair<size_t, Key>, size_t> open;    // the rows of open states of which something else is known now
    for (const auto& [k, n]: net) {
        if (!n.by) continue;
        const int other = kind_->relations[k.first].other;
        if (other < 0) {
            all.push_back(n);
            continue;
        }
        const auto [at, fresh] = open.try_emplace({std::min(k.first, size_t(other)), k.second}, n.first);
        at->second = std::min(at->second, n.first);
    }
    for (const auto& [k, first]: open) all.push_back({first, 0});
    std::ranges::sort(all, {}, &Net::first);
    given_ = did_.size();
    for (const auto& n: all) {
        const Did& d = did_[n.first];
        const auto& r = kind_->relations[d.relation];
        if (r.other >= 0) {
            // A word for the machine takes back what it knew of the row, so there is one, by what the bench has now. It has the row on one side at most: wrote().
            const size_t is = std::min(d.relation, size_t(r.other)), is_not = is + 1;
            const bool so = sets_[is].contains(d.key), not_so = sets_[is_not].contains(d.key);
            LOGOS_TRY_VOID(machine_.change(kind_->relations[so || !not_so ? is : is_not].at, d.words, so || not_so ? 1 : -1));
            continue;
        }
        const bool due = r.is == Rel::timer && flow::int_of_word(d.words[0]) <= now_;
        if (due && n.by < 0 && std::erase_if(late_, [&](const Late& l) { return l.relation == d.relation && l.key == d.key; })) continue;
        if (due && n.by > 0) {
            LOGOS_TRY(auto row, values_of(r.columns, r.rel->cols, d.words));
            late_.push_back({d.relation, d.key, std::move(row)});
            continue;
        }
        LOGOS_TRY_VOID(machine_.change(r.at, d.words, n.by));
    }
    return {};
}

// ---- An entry

Expected<void> ActorBody::on_bench(int64_t now, const std::function<Expected<void>(Ctx&)>& fn)
{
    if (number_ >> ActorBench::SlotBits) return fail("54000", std::format("more than {} actors of `{}.{}` are awake in one thread", (1 << ActorBench::SlotBits) - 1, kind_->module(), kind_->actor().name));
    limited_ = {};
    stops_ = false;
    auto done = on_->bench->run(now, number_, on_->within, [&](Ctx& ctx, Storage& st) -> Expected<void> {
        ctx_ = &ctx;
        st_ = &st;
        tables_.clear();
        const auto& cat = st.catalog();
        const uint64_t own = cat.schema_oid("reeve_own").value_or(0);
        for (const auto& r: kind_->relations) {
            tables_.push_back(r.is == Rel::event ? nullptr : cat.table(rel_key(own, r.name())));
            if (tables_.back()) tables_.back()->size_hint.fix(PlannedRows);
        }
        ChangeListener* const before = st.listen(this);
        auto r = fn(ctx);
        st.listen(before);
        ctx_ = nullptr;
        st_ = nullptr;
        ours_ = false;
        return r;
    });
    if (done || !has_sqlstate(done.error())) return done;
    if (sqlstate(done.error()) == "57014") {
        if (on_->within.interrupt && on_->within.interrupt->ended()) return make_error(ErrorCode::CLOSED, "the actor was stopped in a step");
        if (limited_.count()) {
            const auto ms = limited_.count();
            return fail("57014", std::format("the step took longer than {}, and was ended", ms % 1000 ? std::format("{} ms", ms) : std::format("{} s", ms / 1000)),
                        "while a step runs, the actors that share its thread wait; what takes long belongs in an action, `do name(..);`");
        }
    }
    if (sqlstate(done.error()) == "54000" && sql_message(done.error()).starts_with("index row size")) {
        return fail("54000", "a row of a state or a timer has a first column that is too long to be looked for", "rows are found by the first column, and it holds some 1,700 bytes; let a short one be the first");
    }
    return done;
}

void ActorBody::limit(bool again)
{
    rows_ = 0;
    took_ = machine_.circuit().bytes();
    if (!on_->step_limit.count()) return;
    limited_ = on_->step_limit * (again ? StepsAgain : 1);
    ctx_->deadline = std::min(ctx_->deadline, std::chrono::steady_clock::now() + limited_);
}

// As a step of the rules goes on. Once it says no it does till the step has ended.
Expected<void> ActorBody::poll(size_t rows)
{
    if (!ctx_) return {};             // what is made again at an open has ended before
    if (stops_) return sql_error("57014", "canceling statement due to user request");
    rows_ += rows;
    const bool large = rows > 0 && machine_.circuit().bytes() > took_ + MostBytes;
    if (large || rows_ > MostRows) {
        return fail("54000", std::format("the rules of `{}.{}` have made more than {} in one entry", kind_->module(), kind_->actor().name, large ? std::format("{} MB", MostBytes >> 20) : std::format("{} rows", MostRows)),
                    "does a rule derive from its own rows without an end, as `n(x + 1) :- n(x)`? Or do two relations meet in a body without a common variable?");
    }
    auto r = ctx_->poll_interrupt();
    stops_ = !r;
    return r;
}

void ActorBody::clean()
{
    told_.clear();
    settled_ = 0;
    did_.clear();
    given_ = 0;
    late_.clear();
    ledger_was_.clear();
    ledger_did_.clear();
    marks_.clear();
    bad_.reset();
    out_ = nullptr;
}

Expected<bool> ActorBody::open(circuit::Shelf& shelf)
{
    LOGOS_TRY(const bool there, state_.open(shelf, machine_));
    LOGOS_TRY_VOID(load());
    return there;
}

// What the machine has, to where it is used.
Expected<void> ActorBody::load()
{
    Expected<void> st{};
    machine_.rows(kind_->memo, [&](std::span<const Word> row) { (flow::int_of_word(row[0]) == MemoNumbers ? numbers_ : actions_) = flow::int_of_word(row[1]); });
    machine_.rows(kind_->ledger, [&](std::span<const Word> row) {
        if (!st) return;
        st = [&]() -> Expected<void> {
            const auto text = machine_.circuit().symbols().text(row[1]);
            PackReader from({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
            Ordered o;
            std::string name(from.text());
            const int a = kind_->action(name);
            o.tries = from.number();
            const auto is = from.byte();
            o.runs = is & 1;
            if (is & 2) o.former = std::move(name);
            o.at = int64_t(from.fixed());
            o.until = int64_t(from.fixed());
            o.why = from.text();
            for (size_t n = from.count(); n > 0 && from.ok; n--) {
                LOGOS_TRY(auto v, unpack(from));
                o.args.push_back(std::move(v));
            }
            if (!from.ok || (a < 0 && o.former.empty())) return sql_error("XX001", "an action of an actor cannot be read");
            o.action = o.former.empty() ? size_t(a) : NoAction;
            ledger_.emplace(uint64_t(flow::int_of_word(row[0])), std::move(o));
            return {};
        }();
    });
    LOGOS_TRY_VOID(std::move(st));
    auto r = on_bench(0, [&](Ctx& ctx) -> Expected<void> {
        for (size_t i = 0; i < kind_->relations.size(); i++) {
            if (kind_->relations[i].is == Rel::event) continue;
            Expected<void> put{};
            machine_.rows(kind_->relations[i].at, [&](std::span<const Word> row) {
                if (put) put = this->put(i, row, true);
            });
            LOGOS_TRY_VOID(std::move(put));
        }
        return ctx.poll_interrupt();
    });
    if (!r) {
        for (auto& s: sets_) s.clear();
        usable_ = false;
    }
    clean();
    return r;
}

// ---- From another version (docs/reeve-actors-design.md, 9)

Expected<bool> ActorBody::follow(actors::Body& before, const actors::Entry& entry, std::vector<actors::Message>& out)
{
    EmptyShelf nothing;
    LOGOS_TRY(const bool there, state_.open(nothing, machine_));
    (void)there;
    LOGOS_TRY_VOID(go_on(&static_cast<const ActorBody&>(before), {}, entry.time, entry.again, out));
    return true;
}

Expected<void> ActorBody::go_on(const ActorBody* before, Former had, int64_t now, bool again, std::vector<actors::Message>& out)
{
    const size_t sent = out.size();
    now_ = now;
    call_ = 0;
    replied_ = false;
    out_ = &out;
    numbers_was_ = actions_was_ = 0;
    auto r = on_bench(now_, [&](Ctx& ctx) -> Expected<void> {
        if (before) {
            LOGOS_TRY_VOID(take_over(*before, had));
            LOGOS_TRY(auto own, machine_.of_former(before->machine_, [&](const std::string& name) { return before->kind_->relation(name) >= 0 || kind_->relation(name) >= 0; }));
            for (const auto& [at, row]: own.rows) { LOGOS_TRY_VOID(machine_.change(at, row, 1)); }     // a timer that is due fires as the machine begins
            for (const auto& [name, n]: own.left) {
                LOGOS_TRY_VOID(emit(LostMessage{self_, "upgrade", std::format("`{}`, which the rules declare for themselves, is another one in the new version or is not in it: {} of its rows {} gone", name, n, n == 1 ? "is" : "are"), {}}));
            }
        }
        LOGOS_TRY_VOID(give());                       // so that an error in the handler does not take them back
        limit(again);
        Run run(ctx);
        run.step_host = this;
        if (!had.empty()) {
            std::vector<Val> args;
            for (const auto& p: kind_->upgrade->params) {
                const auto it = had.find(p.name);
                args.push_back(it == had.end() ? Val() : it->second);
            }
            LOGOS_TRY(const auto v, run.call(kind_->program, kind_->on_upgrade, std::move(args)));
            (void)v;
            LOGOS_TRY_VOID(give());
        }
        LOGOS_TRY_VOID(begin_rules());
        if (machine_.waiting() || (!due_.empty() && std::get<0>(*due_.begin()) <= now_)) { LOGOS_TRY_VOID(rest(run, {})); }
        return keep();
    });
    if (!r) {
        out.resize(sent);
        for (auto& s: sets_) s.clear();
        due_.clear();
        ledger_.clear();
        usable_ = false;
    }
    clean();
    return r;
}

// Its rows where they fit; the others to `had`, for the handler.
Expected<void> ActorBody::take_over(const ActorBody& before, Former& had)
{
    const ActorKind& was = *before.kind_;
    const auto& symbols = before.machine_.circuit().symbols();
    for (size_t i = 0; i < was.relations.size(); i++) {
        const auto& of = was.relations[i];
        if (of.is == Rel::event) continue;
        const auto to = fit(was, i, *kind_);
        const bool named = !to && kind_->upgrades(of.name());
        auto* const list = new ArrayO;
        Val kept = Val::of(VT::array, list);
        std::shared_ptr<Shape> shape;
        if (named) {
            shape = std::make_shared<Shape>();
            for (const auto& c: of.columns) {
                shape->names.push_back(c.name);
                shape->types.push_back(c.type);
            }
            list->rows = shape;
        }
        std::vector<std::pair<Key, Val>> given;       // in an order that is the same whenever this is done
        Expected<void> st{};
        before.machine_.rows(of.at, [&](std::span<const Word> row) {
            if (!st) return;
            st = [&]() -> Expected<void> {
                if (named) {
                    LOGOS_TRY(auto vs, before.values_of(of.columns, of.rel->cols, row));
                    auto* const d = new DocO;
                    given.emplace_back(before.key_of(i, row), Val::of(VT::doc, d));
                    d->shape = shape;
                    d->v = std::move(vs);
                    return {};
                }
                if (!to) {
                    const char* what = of.is == Rel::state ? "state" : "timer";
                    return fail("55000", std::format("the {} `{}` of the actor's version has no place in the new one, and its rows would be lost", what, of.name()),
                                std::format("`on upgrade({}) {{ .. }}` gets them", of.name()));
                }
                TextPool pool;
                Words words;
                const auto& cols = kind_->relations[to->relation].columns;
                for (size_t c = 0; c < cols.size(); c++) {
                    Value v = Value::null_of(cols[c].type.id);
                    if (const int n = to->columns[c]; n >= 0) { LOGOS_TRY(v, value_of(of.columns[size_t(n)], row[size_t(n)], symbols, pool)); }
                    LOGOS_TRY(const auto w, word_of(cols[c], v, machine_.symbols()));
                    words.push_back(w);
                }
                return put(to->relation, words, true);
            }();
        });
        LOGOS_TRY_VOID(std::move(st));
        std::ranges::sort(given, {}, &std::pair<Key, Val>::first);
        for (auto& [k, v]: given) list->v.push_back(std::move(v));
        if (named) had.emplace(of.name(), std::move(kept));
    }
    numbers_ = before.numbers_;
    actions_ = before.actions_;
    for (const auto& [id, had_one]: before.ledger_) {
        touch(id);
        Ordered& o = ledger_[id] = had_one;
        if (!o.former.empty()) continue;
        const auto& a = was.actions[had_one.action];
        const auto to = fit_action(was, had_one.action, *kind_);
        o.action = to.value_or(NoAction);
        if (to) {
            const int64_t within = kind_->actions[*to].within;
            o.until = !within ? 0 : o.until ? o.until - a.within + within : now_ + within;
            continue;
        }
        o.former = a.def->name;
        if (!o.runs) { LOGOS_TRY_VOID(lose(id, std::format("{}{}the new version of the module has no such action, and there is no other try", o.why, o.why.empty() ? "" : "; "))); }
    }
    return {};
}

// What the rules make of the rows is there from now on, and what they wish of the states is done.
Expected<void> ActorBody::begin_rules()
{
    std::map<std::pair<size_t, Key>, const Did*> gave;
    for (const auto& d: did_) if (d.put) gave[{d.relation, d.key}] = &d;
    LOGOS_TRY_VOID(machine_.begin(now_));
    LOGOS_TRY_VOID(refusals());
    struct Change {
        size_t relation;
        Words row;
        bool there;
    };
    std::vector<Change> changes;
    for (size_t i = 0; i < kind_->relations.size(); i++) {
        const auto& r = kind_->relations[i];
        if (!r.by_rules || r.is == Rel::event) continue;
        std::set<Key> is;
        machine_.rows(r.at, [&](std::span<const Word> row) {
            const Key k = key_of(i, row);
            is.insert(k);
            if (!sets_[i].contains(k)) changes.push_back({i, Words(row.begin(), row.end()), true});
        });
        for (const auto& l: late_) if (l.relation == i) is.insert(l.key);
        for (const auto& [k, rid]: sets_[i]) if (!is.contains(k)) changes.push_back({i, gave.at({i, k})->words, false});
    }
    for (const auto& c: changes) { LOGOS_TRY_VOID(put(c.relation, c.row, c.there)); }
    given_ = did_.size();
    LOGOS_TRY_VOID(ordered());
    return give_late();
}

Expected<void> ActorBody::take(const actors::Entry& e, std::vector<actors::Message>& out)
{
    std::optional<ToBody> m;
    if (!e.tick && !e.opened) { LOGOS_TRY(m, read_to_body(e.bytes)); }
    opened_ = e.opened;
    return attempt(e.time, out, [&](Ctx& ctx) {
        limit(e.again);
        return entry(ctx, m);
    });
}

// After an error all is as it was.
Expected<void> ActorBody::attempt(int64_t now, std::vector<actors::Message>& out, const std::function<Expected<void>(Ctx&)>& fn)
{
    LOGOS_TRY_VOID(machine_.suppose());
    const size_t sent = out.size();
    now_ = now;
    call_ = 0;
    replied_ = false;
    out_ = &out;
    numbers_was_ = numbers_;
    actions_was_ = actions_;
    auto r = on_bench(now_, fn);
    if (r) {
        r = machine_.keep();
        usable_ = usable_ && r;
    }
    else {
        out.resize(sent);
        while (!did_.empty()) {
            undo(did_.back());
            did_.pop_back();
        }
        for (auto& [id, was]: ledger_was_) {
            if (was) ledger_[id] = std::move(*was);
            else ledger_.erase(id);
        }
        numbers_ = numbers_was_;
        actions_ = actions_was_;
        if (auto back = machine_.drop(); !back) usable_ = false;
    }
    clean();
    return r;
}

Expected<void> ActorBody::skip(const actors::Entry& e, std::vector<actors::Message>& out)
{
    skips_ = true;
    auto r = take({e.number, e.time, true, {}, e.opened, e.again}, out);
    skips_ = false;
    return r;
}

Expected<void> ActorBody::entry(Ctx& ctx, const std::optional<ToBody>& m)
{
    if (opened_) {
        // The questions go the way that the tries went, after them.
        for (const auto& [id, o]: ledger_) {
            if (o.runs) { LOGOS_TRY_VOID(emit(QuestionMessage{id, o.tries})); }
        }
    }
    if (skips_) {
        std::vector<Event> none;
        LOGOS_TRY_VOID(tend(none));
        const size_t from = did_.size();
        LOGOS_TRY_VOID(take_due(none));
        for (size_t i = from; i < did_.size(); i++) { LOGOS_TRY_VOID(machine_.change(kind_->relations[did_[i].relation].at, did_[i].words, -1)); }
        std::vector<std::pair<size_t, Words>> due;      // the rules' own too
        for (size_t r = 0; r < machine_.declared().rels.size(); r++) {
            if (machine_.declared().rels[r].is != ee::RelKind::timer) continue;
            machine_.rows(r, [&](std::span<const Word> row) {
                if (flow::int_of_word(row[0]) <= now_) due.emplace_back(r, Words(row.begin(), row.end()));
            });
        }
        for (const auto& [r, row]: due) { LOGOS_TRY_VOID(machine_.change(r, row, -1)); }
        LOGOS_TRY_VOID(step());
        return keep();
    }
    Run run(ctx);
    run.step_host = this;
    std::vector<Event> given;
    if (m) {
        if (const auto* e = std::get_if<EventMessage>(&*m)) { LOGOS_TRY_VOID(event_of(run, *e, given)); }
        else { LOGOS_TRY_VOID(ended(std::get<EndedMessage>(*m), given)); }
    }
    LOGOS_TRY_VOID(tend(given));
    LOGOS_TRY_VOID(rest(run, std::move(given)));
    return keep();
}

Expected<void> ActorBody::rest(Run& run, std::vector<Event> given)
{
    for (size_t n = 0;; n++) {
        if (n == MostSteps) return fail("54000", std::format("after {} steps at one time the actor `{}.{}` has not come to rest", MostSteps, kind_->module(), kind_->actor().name), "a timer that is set for `now` fires at once: does it set itself again?");
        std::vector<Event> es;
        LOGOS_TRY_VOID(take_due(es));
        std::ranges::move(given, std::back_inserter(es));
        given.clear();
        for (auto& e: es) {
            if (e.handler < 0) continue;
            LOGOS_TRY(const auto v, run.call(kind_->program, e.handler, e.args));
            (void)v;
        }
        LOGOS_TRY_VOID(give());
        for (const auto& e: es) {
            if (e.at != None) { LOGOS_TRY_VOID(machine_.change(e.at, e.words, 1)); }
        }
        LOGOS_TRY_VOID(step());
        LOGOS_TRY_VOID(give_late());
        if (!machine_.waiting() && (due_.empty() || std::get<0>(*due_.begin()) > now_)) return {};
    }
}

// They fire at the next step.
Expected<void> ActorBody::give_late()
{
    for (const auto& l: late_) {
        LOGOS_TRY(const auto words, words_of(kind_->relations[l.relation].columns, l.row));
        LOGOS_TRY_VOID(machine_.change(kind_->relations[l.relation].at, words, 1));
    }
    late_.clear();
    return {};
}

Expected<void> ActorBody::of_kind(const std::string& kind) const
{
    const std::string mine = kind_->module() + "." + kind_->actor().name;
    if (kind.empty() || kind == mine) return {};
    return fail("42809", std::format("this actor is a `{}`, and `{}` is wanted", mine, kind), "each kind of actors has functions of its own");
}

Expected<void> ActorBody::event_of(Run& run, const EventMessage& m, std::vector<Event>& to)
{
    if (m.to != self_) return fail("02000", "there is no such actor", "an actor's identifier is what `new` gave");
    call_ = m.call;
    LOGOS_TRY_VOID(of_kind(m.kind));
    const Program& p = *kind_->program;
    const bool within = m.from == kind_->module();
    Event e;
    e.name = m.event;
    e.at = None;
    if (m.event == "new") {
        if (kind_->on_new < 0) {
            if (!m.args.empty()) return fail("42883", std::format("`{}.new` takes no argument, {} given", kind_->actor().name, m.args.size()), "`on new(..) { .. }` takes them");
            return {};
        }
        e.handler = kind_->on_new;
        e.args = m.args;
        to.push_back(std::move(e));
        return {};
    }
    const int r = kind_->relation(m.event);
    if (r < 0 || kind_->relations[size_t(r)].is != Rel::event) {
        std::vector<std::string> all;
        for (const auto& x: kind_->relations) if (x.is == Rel::event && (within || x.rel->pub)) all.push_back(x.name());
        const auto near = nearest(m.event, all);
        return fail("42883", std::format("the actor `{}.{}` has no event `{}`", kind_->module(), kind_->actor().name, m.event), near.empty() ? std::string() : std::format("is `{}` meant?", near));
    }
    const auto& rel = kind_->relations[size_t(r)];
    if (!within && !rel.rel->pub) return fail("42501", std::format("the event `{}` of `{}.{}` is closed", m.event, kind_->module(), kind_->actor().name), "`pub event` opens it");
    if (m.args.size() != rel.columns.size()) {
        return fail("42883", std::format("the event `{}` takes {} argument{}, {} given", m.event, rel.columns.size(), rel.columns.size() == 1 ? "" : "s", m.args.size()));
    }
    for (size_t i = 0; i < m.args.size(); i++) {
        LOGOS_TRY(auto v, run.typed(p, m.args[i], rel.rel->cols[i].type, rel.columns[i].name));
        e.args.push_back(std::move(v));
    }
    LOGOS_TRY(e.words, words_of(rel.columns, e.args));
    e.at = rel.at;
    e.handler = rel.handler;
    to.push_back(std::move(e));
    return {};
}

Expected<void> ActorBody::take_due(std::vector<Event>& to)
{
    while (!due_.empty() && std::get<0>(*due_.begin()) <= now_) {
        const auto [at, relation, key] = *due_.begin();
        const auto& r = kind_->relations[relation];
        const int64_t rid = sets_[relation].at(key);
        const int64_t ids[] = {rid};
        LOGOS_TRY(const auto rows, st_->read(*tables_[relation], ids));
        if (rows.first.size() != 1) return sql_error("XX000", std::format("the bench has lost a row of `{}`", r.name()));
        Row row(rows.first.arity());
        rows.first.decode(0, row);
        Event e;
        e.name = r.name();
        e.at = None;                  // the machine has it, and takes it itself
        e.handler = r.handler;
        Words words;
        for (size_t i = 0; i < r.columns.size(); i++) {
            LOGOS_TRY(const auto w, word_of(r.columns[i], row[i], machine_.symbols()));
            words.push_back(w);
            LOGOS_TRY(auto v, program_value(r.columns[i], r.rel->cols[i].type, row[i]));
            e.args.push_back(std::move(v));
        }
        ours_ = true;
        auto gone = st_->remove(*tables_[relation], rid, row);
        ours_ = false;
        LOGOS_TRY_VOID(std::move(gone));
        erase(relation, key, std::move(words), told_.size());
        to.push_back(std::move(e));
    }
    given_ = did_.size();
    return {};
}

Expected<void> ActorBody::step()
{
    LOGOS_TRY_VOID(machine_.suppose());
    LOGOS_TRY_VOID(machine_.step(now_));
    LOGOS_TRY_VOID(refusals());
    struct Change {
        size_t relation;
        Words row;
        bool there;
    };
    std::vector<Change> changes;
    for (size_t i = 0; i < kind_->relations.size(); i++) {
        const auto& r = kind_->relations[i];
        if (!r.by_rules || r.is == Rel::event) continue;
        LOGOS_TRY_VOID(machine_.differs(r.at, [&](size_t, std::span<const Word> row, bool there) { changes.push_back({i, Words(row.begin(), row.end()), there}); }));
    }
    LOGOS_TRY_VOID(machine_.keep());
    for (const auto& c: changes) { LOGOS_TRY_VOID(put(c.relation, c.row, c.there)); }
    given_ = did_.size();
    return ordered();
}

// What the rules wished of the program and the machine did not take: whoever looks after the actors hears of it, and not the rules alone.
Expected<void> ActorBody::refusals()
{
    const int refused = machine_.declared().find_rel("sys_refused");
    if (refused < 0) return {};
    const auto& symbols = machine_.circuit().symbols();
    const auto& records = machine_.circuit().records();
    std::vector<std::tuple<std::string, std::string, std::string, Word>> all;         // in an order that is the same whenever this is done
    machine_.rows(size_t(refused), [&](std::span<const Word> row) {
        std::string of(symbols.text(records.field(row[0], 0)->word));
        if (of == "sys_program" || of == "sys_budget") all.emplace_back(std::move(of), fact_text(*kind_, machine_, row[0]), symbols.text(row[1]), row[0]);
    });
    std::ranges::sort(all);
    for (auto& [of, text, why, fact]: all) {
        const auto name = records.field(fact, 1), what = records.field(fact, 2);
        std::vector<Val> args{Val::of_text(std::string(symbols.text(name->word)))};
        args.push_back(what->kind == ee::Kind::symbol ? Val::of_text(std::string(symbols.text(what->word))) : Val::of_literal(flow::int_of_word(what->word)));
        LOGOS_TRY_VOID(emit(LostMessage{self_, std::move(of), std::move(why), std::move(args)}));
    }
    return {};
}

// ---- Actions

void ActorBody::touch(uint64_t id)
{
    const auto it = ledger_.find(id);
    auto was = it == ledger_.end() ? std::nullopt : std::optional(it->second);
    ledger_was_.try_emplace(id, was);
    ledger_did_.emplace_back(id, std::move(was));
}

uint64_t ActorBody::sent()
{
    marks_.push_back({ledger_did_.size(), out_ ? out_->size() : 0, numbers_, actions_, replied_});
    return marks_.size() - 1;
}
void ActorBody::take_back(uint64_t mark)
{
    const Mark& m = marks_[mark];
    while (ledger_did_.size() > m.ledger) {
        auto& [id, was] = ledger_did_.back();
        if (was) ledger_[id] = std::move(*was);
        else ledger_.erase(id);
        ledger_did_.pop_back();
    }
    if (out_) out_->resize(m.out);
    numbers_ = m.numbers;
    actions_ = m.actions;
    replied_ = m.replied;
}

// What the last step's rules order and cancel.
Expected<void> ActorBody::ordered()
{
    struct Wish {
        size_t action;
        bool cancels;
        std::vector<Val> args;
        std::string bytes;            // for an order that the machine's memory has no part in
        std::vector<std::optional<Word>> like;
    };
    std::vector<Wish> all;
    Expected<void> st{};
    machine_.actions([&](size_t relation, std::span<const Word> row) {
        if (!st) return;
        st = [&]() -> Expected<void> {
            for (size_t i = 0; i < kind_->actions.size(); i++) {
                const auto& a = kind_->actions[i];
                if (a.at == relation) {
                    Wish w{i, false, {}, {}, {}};
                    LOGOS_TRY(w.args, values_of(a.columns, a.def->params, row));
                    PackWriter to;
                    for (const auto& v: w.args) { LOGOS_TRY_VOID(pack(v, to)); }
                    w.bytes.assign(to.out.begin(), to.out.end());
                    all.push_back(std::move(w));
                }
            }
            if (const auto c = kind_->cancel(machine_.declared().rels[relation].name)) {
                Wish w{c->action, true, {}, {}, {}};
                size_t n = 0;
                for (size_t k = 0; k < c->given.size(); k++) {
                    if (!c->given[k]) {
                        w.like.emplace_back();
                        continue;
                    }
                    const Word x = row[n++];
                    w.like.push_back(kind_->actions[c->action].columns[k].fact ? machine_.symbols().intern(fact_text(*kind_, machine_, x)) : x);
                }
                all.push_back(std::move(w));
            }
            return {};
        }();
    });
    LOGOS_TRY_VOID(std::move(st));
    for (const auto& w: all) if (w.cancels) { LOGOS_TRY_VOID(forget(w.action, w.like)); }
    std::erase_if(all, [](const Wish& w) { return w.cancels; });
    std::ranges::sort(all, [](const Wish& a, const Wish& b) { return std::tie(a.action, a.bytes) < std::tie(b.action, b.bytes); });
    for (auto& w: all) { LOGOS_TRY_VOID(order(w.action, std::move(w.args))); }
    return {};
}

Expected<void> ActorBody::order(size_t action, std::vector<Val> args)
{
    const auto id = uint64_t(++actions_);
    touch(id);
    Ordered& o = ledger_[id];
    o.action = action;
    o.args = std::move(args);
    o.at = now_;
    if (const int64_t w = kind_->actions[action].within) o.until = now_ + w;
    return begin_try(id, o);
}

Expected<void> ActorBody::begin_try(uint64_t id, Ordered& o)
{
    o.tries++;
    o.runs = true;
    TryMessage t;
    t.id = id;
    t.tries = o.tries;
    t.action = kind_->actions[o.action].def->name;
    t.key = std::format("{}-{}", self_, id);
    t.until = o.until;
    t.once = kind_->actions[o.action].def->once;
    t.args = o.args;
    return emit(std::move(t));
}

// Those with these arguments, wherever they are.
Expected<void> ActorBody::forget(size_t action, const std::vector<std::optional<Word>>& like)
{
    std::vector<uint64_t> gone;
    for (const auto& [id, o]: ledger_) {
        if (o.action != action) continue;
        LOGOS_TRY(const auto words, words_of(kind_->actions[action].columns, o.args));
        bool same = true;
        for (size_t i = 0; i < like.size(); i++) same = same && (!like[i] || *like[i] == words[i]);
        if (same) gone.push_back(id);
    }
    for (const uint64_t id: gone) {
        touch(id);
        if (ledger_.at(id).runs) { LOGOS_TRY_VOID(emit(CancelMessage{id})); }
        ledger_.erase(id);
    }
    return {};
}

// A try has ended.
Expected<void> ActorBody::ended(const EndedMessage& m, std::vector<Event>& to)
{
    const auto it = ledger_.find(m.id);
    if (it == ledger_.end() || !it->second.runs || it->second.tries != m.tries) return {};     // cancelled, or over already
    touch(m.id);
    if (m.ok) {
        ledger_.erase(it);
        return {};
    }
    Ordered& o = it->second;
    if (!o.former.empty()) return lose(m.id, m.why);
    const Fn& f = *kind_->actions[o.action].def;
    o.runs = false;
    o.why = m.why;
    if (f.once) return outcome(m.id, m.sure, to);
    o.at = now_ + pause(o.tries);
    if (o.tries > uint64_t(f.retry) || (o.until && o.at >= o.until)) return outcome(m.id, true, to);
    return {};
}

Expected<void> ActorBody::lose(uint64_t id, std::string why)
{
    touch(id);
    const Ordered o = std::move(ledger_.at(id));
    ledger_.erase(id);
    return emit(LostMessage{self_, o.former, std::move(why), o.args});
}

// It failed for good: an event of the actor.
Expected<void> ActorBody::outcome(uint64_t id, bool sure, std::vector<Event>& to)
{
    touch(id);
    const Ordered o = std::move(ledger_.at(id));
    ledger_.erase(id);
    const auto& a = kind_->actions[o.action];
    Event e;
    e.name = a.def->name + (sure ? ".failed" : ".unknown");
    e.at = sure ? a.failed : a.unknown;
    e.handler = sure ? a.on_failed : a.on_unknown;
    e.args = o.args;
    auto cols = a.columns;
    if (sure) {
        e.args.push_back(Val::of_text(o.why));
        cols.push_back({"why", SqlType{TypeId::text}, false, ee::Kind::symbol, {}});
    }
    LOGOS_TRY(e.words, words_of(cols, e.args));
    to.push_back(std::move(e));
    return {};
}

// Those whose time has come: another try, or the end.
Expected<void> ActorBody::tend(std::vector<Event>& to)
{
    std::vector<uint64_t> ids;
    for (const auto& [id, o]: ledger_) {
        if ((o.until && o.until <= now_) || (!o.runs && o.at <= now_)) ids.push_back(id);
    }
    for (const uint64_t id: ids) {
        touch(id);
        Ordered& o = ledger_.at(id);
        if (!o.until || o.until > now_) {
            LOGOS_TRY_VOID(begin_try(id, o));
            continue;
        }
        if (o.runs) { LOGOS_TRY_VOID(emit(CancelMessage{id})); }
        if (!o.former.empty()) {
            LOGOS_TRY_VOID(lose(id, "it did not end in its time"));
            continue;
        }
        const auto& a = kind_->actions[o.action];
        o.why = std::format("it did not end within {}{}{}", a.def->within, o.why.empty() ? "" : ": ", o.why);
        LOGOS_TRY_VOID(outcome(id, !a.def->once, to));
    }
    return {};
}

std::optional<int64_t> ActorBody::wake() const
{
    std::optional<int64_t> r;
    auto at = [&](int64_t t) { r = r ? std::min(*r, t) : t; };
    if (const auto t = machine_.wake()) at(*t);        // timers that the rules have for themselves too
    if (!due_.empty()) at(std::get<0>(*due_.begin()));
    for (const auto& [id, o]: ledger_) {
        if (o.until) at(o.until);
        if (!o.runs) at(o.at);
    }
    return r;
}

// The machine's tables and texts, and what its rows take on the bench: the row with its texts, its places in two trees and in `sets_`.
size_t ActorBody::bytes() const
{
    constexpr size_t Least = 24 << 10, OnBench = 600;      // measured: benchmarks/reeve_actor_bench, `memory`
    size_t rows = 0;
    for (const auto& s: sets_) rows += s.size();
    const auto& circuit = machine_.circuit();
    return Least + circuit.bytes() + circuit.symbols().text_bytes() + rows * OnBench;
}

bool ActorBody::asks() const { return std::ranges::any_of(ledger_, [](const auto& x) { return x.second.runs; }); }

// The ledger and the numbers, as the machine is to have them.
Expected<void> ActorBody::keep()
{
    auto row = [&](uint64_t id, const Ordered& o) -> Expected<Words> {
        PackWriter to;
        to.text(o.former.empty() ? kind_->actions[o.action].def->name : o.former);
        to.number(o.tries);
        to.byte(uint8_t(o.runs | (o.former.empty() ? 0 : 2)));
        to.fixed(uint64_t(o.at));
        to.fixed(uint64_t(o.until));
        to.text(o.why);
        to.number(o.args.size());
        for (const auto& v: o.args) { LOGOS_TRY_VOID(pack(v, to)); }
        return Words{flow::word_of_int(int64_t(id)), machine_.symbols().intern({reinterpret_cast<const char*>(to.out.data()), to.out.size()})};
    };
    for (const auto& [id, was]: ledger_was_) {
        const auto is = ledger_.find(id);
        Words before, after;
        if (was) { LOGOS_TRY(before, row(id, *was)); }
        if (is != ledger_.end()) { LOGOS_TRY(after, row(id, is->second)); }
        if (before == after) continue;
        if (was) { LOGOS_TRY_VOID(machine_.change(kind_->ledger, before, -1)); }
        if (is != ledger_.end()) { LOGOS_TRY_VOID(machine_.change(kind_->ledger, after, 1)); }
    }
    for (const auto& [key, was, is]: {std::tuple(MemoNumbers, numbers_was_, numbers_), std::tuple(MemoActions, actions_was_, actions_)}) {
        if (was == is) continue;
        const Word before[] = {flow::word_of_int(key), flow::word_of_int(was)}, after[] = {flow::word_of_int(key), flow::word_of_int(is)};
        if (was) { LOGOS_TRY_VOID(machine_.change(kind_->memo, before, -1)); }
        LOGOS_TRY_VOID(machine_.change(kind_->memo, after, 1));
    }
    return {};
}

Expected<void> ActorBody::emit(const FromBody& m)
{
    LOGOS_TRY(auto bytes, message(m));
    out_->push_back({actors::OUTSIDE, std::move(bytes)});
    return {};
}

// ---- What a handler asks

Expected<Val> ActorBody::next_id()
{
    if (reading) return fail("25006", "`ask` only reads, and `next_id()` gives a number away");
    return Val::of_int(++numbers_, TypeId::int8);
}

Expected<void> ActorBody::reply(Val v)
{
    if (reading) return fail("25006", "`ask` only reads: what the function returns is the answer");
    if (std::exchange(replied_, true)) return fail("55000", "the step has given its reply already");
    if (!call_) return {};            // nobody waits for it
    return emit(ReplyMessage{call_, std::move(v)});
}

Expected<void> ActorBody::order(Run& by, int fn, std::vector<Val> args)
{
    if (reading) return fail("25006", "`ask` only reads, and an action is ordered by a step");
    const int a = kind_->action_of(fn);
    if (a < 0) return fail("42883", "the actor has no such action");
    const Fn& f = *kind_->actions[size_t(a)].def;
    for (size_t i = 0; i < args.size(); i++) { LOGOS_TRY(args[i], by.typed(*kind_->program, std::move(args[i]), f.params[i].type, f.params[i].name)); }
    LOGOS_TRY(const auto words, words_of(kind_->actions[size_t(a)].columns, args));   // a value that cannot be kept is told here
    (void)words;
    return order(size_t(a), std::move(args));
}

Expected<void> ActorBody::cancel(Run& by, int fn, const std::vector<std::optional<Val>>& args)
{
    if (reading) return fail("25006", "`ask` only reads, and an action is cancelled by a step");
    const int a = kind_->action_of(fn);
    if (a < 0) return fail("42883", "the actor has no such action");
    const auto& x = kind_->actions[size_t(a)];
    TextPool pool;
    std::vector<std::optional<Word>> like;
    for (size_t i = 0; i < args.size(); i++) {
        if (!args[i]) {
            like.emplace_back();
            continue;
        }
        LOGOS_TRY(const auto v, by.typed(*kind_->program, *args[i], x.def->params[i].type, x.def->params[i].name));
        LOGOS_TRY(const auto c, column_value(x.columns[i], v, pool));
        LOGOS_TRY(const auto w, word_of(x.columns[i], c, machine_.symbols()));
        like.emplace_back(w);
    }
    return forget(size_t(a), like);
}

Expected<void> ActorBody::send(EventMessage m)
{
    if (reading) return fail("25006", "`ask` only reads, and a message is sent by a step");
    return emit(SendMessage{std::move(m)});
}

// ---- Between entries

Expected<Val> ActorBody::ask(const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args, int64_t now)
{
    LOGOS_TRY_VOID(of_kind(kind));
    const Module& m = *kind_->program->module;
    int code = -1;
    std::vector<std::string> all;
    for (const int i: kind_->actor().fns) {
        const Fn& f = *m.fns[size_t(i)];
        if (f.kind != FnKind::fn) continue;
        if (f.pub || from == m.name) all.push_back(f.name);
        if (f.name == fn) code = i;
    }
    if (code < 0) {
        const auto near = nearest(fn, all);
        return fail("42883", std::format("the actor `{}.{}` has no function `{}`", m.name, kind_->actor().name, fn), near.empty() ? std::string() : std::format("is `{}` meant?", near));
    }
    if (from != m.name && !m.fns[size_t(code)]->pub) return fail("42501", std::format("the function `{}` of `{}.{}` is closed", fn, m.name, kind_->actor().name), "`pub fn` opens it");
    Val r;
    reading = true;
    auto done = on_bench(now, [&](Ctx& ctx) -> Expected<void> {
        limit(false);
        Run run(ctx);
        run.step_host = this;
        LOGOS_TRY(r, run.call(kind_->program, code, std::move(args)));
        if (r.is(VT::relation)) { LOGOS_TRY(r, run.rows(r)); }
        return {};
    });
    reading = false;
    clean();
    LOGOS_TRY_VOID(std::move(done));
    return r;
}

Expected<void> ActorBody::rows(size_t relation, const std::function<Expected<void>(std::span<const Value>)>& fn) const
{
    const auto& r = kind_->relations[relation];
    Expected<void> st{};
    machine_.rows(r.at, [&](std::span<const Word> row) {
        if (!st) return;
        TextPool pool;
        std::vector<Value> values;
        st = [&]() -> Expected<void> {
            for (size_t i = 0; i < r.columns.size(); i++) {
                LOGOS_TRY(const auto v, value_of(r.columns[i], row[i], machine_.circuit().symbols(), pool));
                values.push_back(v);
            }
            return fn(values);
        }();
    });
    return st;
}

Expected<std::string> ActorBody::differs()
{
    std::string r;
    LOGOS_TRY_VOID(on_bench(0, [&](Ctx& ctx) -> Expected<void> {
        for (size_t i = 0; i < kind_->relations.size(); i++) {
            const auto& rel = kind_->relations[i];
            if (rel.is == Rel::event) continue;
            std::set<Key> is, has;
            machine_.rows(rel.at, [&](std::span<const Word> row) { is.insert(key_of(i, row)); });
            LOGOS_TRY(const auto rows, st_->read(*tables_[i]));
            size_t mine = 0;
            for (size_t n = 0; n < rows.second.size(); n++) {
                Row row(rows.first.arity());
                rows.first.decode(n, row);
                if (row[rel.columns.size()].i != number_) continue;
                mine++;
                Words words;
                for (size_t c = 0; c < rel.columns.size(); c++) {
                    LOGOS_TRY(const auto w, word_of(rel.columns[c], row[c], machine_.symbols()));
                    words.push_back(w);
                }
                has.insert(key_of(i, words));
            }
            if (is != has || mine != has.size() || sets_[i].size() != is.size()) r += std::format("{}{}: {} rows in the machine, {} on the bench, {} of them different", r.empty() ? "" : "; ", rel.name(), is.size(), mine, has.size());
        }
        return ctx.poll_interrupt();
    }));
    return r;
}

}
