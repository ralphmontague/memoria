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

#include <memoria/circuit/machine.hpp>

#include <memoria/ee/analysis.hpp>
#include <memoria/ee/pack.hpp>
#include <memoria/ee/values.hpp>

#include <algorithm>
#include <format>
#include <ranges>

namespace memoria::circuit {

namespace {

using ee::Expr;
using ee::ExprOp;
using ee::ExprPtr;
using ee::LitKind;
using ee::Literal;
using ee::RelKind;

constexpr size_t NOW = 0, RULES = 6;
constexpr size_t OWN = 7;           // relations that every machine has

// The checks write into a rule's expressions, so each has a tree of its own.
ExprPtr copy_of(const ExprPtr& e);

std::vector<Literal> copy_of(std::vector<Literal> body)
{
    for (auto& l: body) {
        for (auto& a: l.atom.args) {
            a = copy_of(a);
        }
        l.cond = copy_of(l.cond);
    }
    return body;
}

ExprPtr copy_of(const ExprPtr& e)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<Expr>(*e);
    for (auto& a: c->args) {
        a = copy_of(a);
    }
    c->body = copy_of(std::move(c->body));
    return c;
}

ee::Rule copy_of(ee::Rule rule)
{
    for (auto& a: rule.head.args) {
        a = copy_of(a);
    }
    rule.body = copy_of(std::move(rule.body));
    return rule;
}

// `fn(atom, whether it is a condition of the rule itself: no negation, not in an aggregate)`.
void atoms(const std::vector<Literal>& body, bool own, const std::function<void(const ee::Atom&, bool)>& fn);

void atoms(const Expr& e, const std::function<void(const ee::Atom&, bool)>& fn)
{
    for (const auto& a: e.args) {
        atoms(*a, fn);
    }
    atoms(e.body, false, fn);
}

void atoms(const std::vector<Literal>& body, bool own, const std::function<void(const ee::Atom&, bool)>& fn)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            atoms(*l.cond, fn);
            continue;
        }
        fn(l.atom, own && l.kind == LitKind::atom);
        for (const auto& a: l.atom.args) {
            atoms(*a, fn);
        }
    }
}

const char* word_for(RelKind k) noexcept
{
    switch (k) {
        case RelKind::event: return "an event";
        case RelKind::state: return "a state";
        case RelKind::timer: return "a timer";
        case RelKind::action: return "an action";
        case RelKind::plain: break;
    }
    return "derived by rules";
}

}

Machine::Machine(const Options& options): program_(options)
{
    ee::Program p;
    ee::RelDecl now;
    now.name = "now";
    now.attrs.push_back({"time", ee::Kind::number, "number", ""});
    now.is = RelKind::event;
    now.single = true;
    p.rels.push_back(std::move(now));
    const auto own = [&](const char* name, std::vector<std::pair<const char*, ee::Kind>> attrs, RelKind is) {
        ee::RelDecl d;
        d.name = name;
        for (const auto& [attr, kind]: attrs) {
            d.attrs.push_back({attr, kind, kind == ee::Kind::symbol ? "symbol" : "number", ""});
        }
        d.is = is;
        d.input = true;
        p.rels.push_back(std::move(d));
    };
    constexpr auto number = ee::Kind::number, symbol = ee::Kind::symbol;
    own("sys_fired", {{"phase", symbol}, {"rule", number}, {"came", number}, {"went", number}}, RelKind::event);
    own("sys_changed", {{"phase", symbol}, {"relation", symbol}, {"came", number}, {"went", number}}, RelKind::event);
    own("sys_rounds", {{"phase", symbol}, {"relation", symbol}, {"rounds", number}}, RelKind::event);
    own("sys_tail", {{"phase", symbol}, {"relation", symbol}, {"level", number}, {"rows", number}}, RelKind::event);
    own("sys_unfinished", {{"phase", symbol}, {"relation", symbol}, {"how", symbol}}, RelKind::event);
    own("sys_rule", {{"rule", number}, {"phase", symbol}, {"place", symbol}, {"text", symbol}}, RelKind::plain);
    if (const auto r = declare(p); !r) {
        panic("a machine's own relation: {}", r.error().message());
    }
    constexpr Sys SYS[] = {Sys::now, Sys::fired, Sys::changed, Sys::rounds, Sys::tail, Sys::unfinished, Sys::rules};
    for (size_t i = 0; i < std::size(SYS); i++) {
        known_[i].sys = SYS[i];
    }
}

std::string Machine::in_phase(const char* word, size_t phase) const
{
    return phases_[phase].empty() ? std::string() : std::format(" {} {}", word, phases_[phase]);
}

// ---- What is declared

Expected<void> Machine::declare(const ee::Program& more)
{
    ee::Program inner = more;
    inner.rules.clear();
    std::vector<ee::RelDecl> rels;          // with those that come with an event
    const bool own = known_.empty();
    for (const auto& r: more.rels) {
        if (!own && (r.name == "now" || r.name.starts_with("sys_"))) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", more.file, r.loc.line, r.loc.column,
                              r.name == "now" ? "'now' is the step's time, which every program has"
                                              : std::format("'{}': names that begin with 'sys_' are the machine's own", r.name));
        }
        rels.push_back(r);
        if (!own && (r.is == RelKind::event || r.is == RelKind::timer)) {
            rels.push_back(r);
            rels.back().name = "sys_unanswered_" + r.name;
            rels.back().is = RelKind::event;
        }
    }
    inner.rels = rels;
    inner.by_name.clear();
    for (auto& r: inner.rels) {
        if (r.is == RelKind::timer && (r.attrs.empty() || r.attrs[0].kind != ee::Kind::number || !r.attrs[0].record.empty())) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: the first attribute of the timer '{}' is its time, a number", more.file,
                              r.loc.line, r.loc.column, r.name);
        }
        r.input = r.input || (r.is != RelKind::plain && r.is != RelKind::action);
        r.output = r.output || r.is == RelKind::action;
        r.is = RelKind::plain;
    }
    LOGOS_TRY_VOID(program_.declare(inner));
    user_.records.insert(more.records.begin(), more.records.end());
    user_.adts.insert(more.adts.begin(), more.adts.end());
    for (const auto& r: rels) {
        Known k;
        k.base = size_t(program_.declared().find_rel(r.name));
        k.given = r.is == RelKind::plain && r.input;
        named_.emplace(k.base, Named{known_.size(), 0});
        if (r.is == RelKind::plain) {
            user_of_.emplace(k.base, known_.size());
        }
        if (!own && r.name.starts_with("sys_")) {
            k.sys = Sys::unanswered;
            k.of = known_.size() - 1;
        }
        else if (r.is != RelKind::plain) {
            special_.push_back(known_.size());
        }
        user_.add_rel(r);
        known_.push_back(std::move(k));
        if (r.is == RelKind::timer) {
            LOGOS_TRY(known_.back().waits, hidden(r.name + " waiting", r.attrs));
        }
    }
    for (const auto& b: more.budgets) {
        const int r = user_.find_rel(b.rel);
        if (r < 0 || kind(size_t(r)) != RelKind::plain || known_[size_t(r)].sys != Sys::none) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: a budget is for a relation that rules derive, and '{}' is {}", more.file,
                              b.loc.line, b.loc.column, b.rel, r < 0 ? "not declared" : kind(size_t(r)) == RelKind::plain ? "the machine's own"
                                                                                                                       : word_for(kind(size_t(r))));
        }
        LOGOS_TRY_VOID(program_.circuit().set_budget(known_[size_t(r)].base, b.levels));
    }
    for (const auto& p: more.phases) {
        if (std::ranges::find(phases_, p) != phases_.end()) {
            continue;
        }
        if (phases_[0].empty()) {
            phases_[0] = p;
        }
        else {
            phases_.push_back(p);
        }
    }
    return {};
}

Expected<size_t> Machine::hidden(const std::string& name, const std::vector<ee::Attr>& attrs, size_t stage)
{
    ee::Program p;
    ee::RelDecl d;
    d.name = name;
    d.attrs = attrs;
    d.input = d.output = true;          // no notes about it
    p.rels.push_back(std::move(d));
    LOGOS_TRY_VOID(program_.declare(p));
    const auto id = size_t(program_.declared().find_rel(name));
    program_.circuit().set_stage(id, stage);
    return id;
}

// `head(..) :- a(..), !b(..).`, all of the same columns.
Expected<void> Machine::own_rule(size_t head, std::vector<std::pair<size_t, bool>> body, int weight)
{
    const auto atom = [&](size_t inner) {
        ee::Atom a;
        a.rel = inner_name(inner);
        for (size_t i = 0; i < program_.declared().rels[inner].attrs.size(); i++) {
            auto v = std::make_shared<Expr>();
            v->op = ExprOp::var;
            v->name = std::format("x{}", i);
            a.args.push_back(std::move(v));
        }
        return a;
    };
    ee::Rule r;
    r.head = atom(head);
    for (const auto& [inner, there]: body) {
        r.body.push_back({there ? LitKind::atom : LitKind::negation, atom(inner), {}});
    }
    if (weight < 0) {
        return program_.remove(std::move(r), "");
    }
    LOGOS_TRY(const auto notes, program_.add(std::move(r), ""));
    (void)notes;
    return {};
}

// The relation a phase reads a state or an event in: with the wishes of the phases before it.
Expected<size_t> Machine::seen(size_t relation, size_t phase)
{
    Known& k = known_[relation];
    size_t is = k.base;
    if (kind(relation) == RelKind::timer) {
        return is;                          // one that a phase sets comes when it is due
    }
    for (const auto& [q, wish]: k.wishes) {
        if (q >= phase) {
            break;
        }
        auto it = k.versions.find(q);
        if (it == k.versions.end()) {
            LOGOS_TRY(const size_t v, hidden(name(relation) + in_phase("after", q), user_.rels[relation].attrs, q));
            LOGOS_TRY_VOID(own_rule(v, {{wish.in, true}}, 1));
            LOGOS_TRY_VOID(wish.out ? own_rule(v, {{is, true}, {*wish.out, false}}, 1) : own_rule(v, {{is, true}}, 1));
            fresh_.emplace(v, std::pair{is, wish});
            named_.emplace(v, Named{relation, 0});
            it = k.versions.emplace(q, v).first;
        }
        is = it->second;
    }
    return is;
}

Expected<Machine::Watch> Machine::watched(size_t inner)
{
    if (const auto it = watches_.find(inner); it != watches_.end()) {
        return it->second;
    }
    const auto attrs = program_.declared().rels[inner].attrs;
    const std::string is = inner_name(inner);
    Watch w{};
    LOGOS_TRY(w.before, hidden(is + " before", attrs));
    LOGOS_TRY(w.came, hidden("+" + is + " since", attrs));
    LOGOS_TRY(w.went, hidden("-" + is + " since", attrs));
    LOGOS_TRY_VOID(own_rule(w.came, {{inner, true}, {w.before, false}}, 1));
    LOGOS_TRY_VOID(own_rule(w.went, {{w.before, true}, {inner, false}}, 1));
    w.begins_as = inner;
    if (const auto it = named_.find(inner); it != named_.end()) {
        const size_t of = it->second.relation;
        named_.emplace(w.came, Named{of, '+'});
        named_.emplace(w.went, Named{of, '-'});
    }
    for (auto it = fresh_.find(inner); it != fresh_.end(); it = fresh_.find(it->second.first)) {
        w.begins_as = it->second.first;
        w.through.insert(w.through.begin(), it->second.second);
    }
    watches_.emplace(inner, w);
    return w;
}

// The first wish of a phase for a state or an event makes a version of it, if later phases read
// it: their rules are taken out and come again to read that.
Expected<Machine::Wish> Machine::wished(size_t relation, size_t phase)
{
    Known& k = known_[relation];
    if (const auto it = k.wishes.find(phase); it != k.wishes.end()) {
        return it->second;
    }
    const auto& attrs = user_.rels[relation].attrs;
    const std::string is = name(relation) + in_phase("in", phase);
    Wish w{};
    LOGOS_TRY(w.in, hidden(kind(relation) == RelKind::action ? is + " handed out" : "+" + is, attrs, phase));
    wish_of_.emplace(w.in, std::pair{phase, relation});
    named_.emplace(w.in, Named{relation, kind(relation) == RelKind::action ? char{} : '+'});
    if (kind(relation) != RelKind::event && kind(relation) != RelKind::action) {
        LOGOS_TRY(w.out, hidden("-" + is, attrs, phase));
        wish_of_.emplace(*w.out, std::pair{phase, relation});
        named_.emplace(*w.out, Named{relation, '-'});
    }
    std::vector<uint64_t> later;
    for (const uint64_t id: k.read_later) {
        if (kept_.at(id).phase > phase) {
            LOGOS_TRY_VOID(put(id, -1));
            later.push_back(id);
        }
    }
    // What sys_unanswered says of an event in a phase speaks of the version that the phase before it saw.
    std::vector<size_t> asked;
    const auto asks = std::ranges::find_if(known_, [&](const Known& u) { return u.sys == Sys::unanswered && u.of == relation; });
    if (asks != known_.end()) {
        for (const auto& [q, inner]: asks->sights) {
            if (q - 1 > phase) {
                LOGOS_TRY_VOID(unanswered(relation, q, -1));
                asked.push_back(q);
            }
        }
    }
    const auto next = k.versions.upper_bound(phase);
    const auto next_reads = [&](int weight) -> Expected<void> {
        LOGOS_TRY(const size_t from, seen(relation, next->first));
        const auto& out = k.wishes.at(next->first).out;
        return out ? own_rule(next->second, {{from, true}, {*out, false}}, weight) : own_rule(next->second, {{from, true}}, weight);
    };
    if (next != k.versions.end()) {
        LOGOS_TRY_VOID(next_reads(-1));
    }
    k.wishes.emplace(phase, w);
    if (next != k.versions.end()) {
        LOGOS_TRY_VOID(next_reads(1));
    }
    for (const uint64_t id: later) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    for (const size_t q: asked) {
        LOGOS_TRY_VOID(unanswered(relation, q, 1));
    }
    return w;
}

Expected<void> Machine::put(uint64_t id, int weight)
{
    Kept& k = kept_.at(id);
    const ee::Rule rule = ee::unpack(k.bytes);
    LOGOS_TRY(const auto inner, translated(rule, k.phase));
    for (uint64_t i = 0; i < k.times; i++) {
        if (weight < 0) {
            LOGOS_TRY_VOID(program_.remove(copy_of(inner), k.file));
            continue;
        }
        LOGOS_TRY(const auto notes, program_.add(copy_of(inner), k.file));
        (void)notes;
    }
    if (weight < 0) {
        ours_.erase(k.number);
        gone_.emplace(k.number, id);
        moved_.insert(id);
    }
    else {
        k.number = program_.last().rule;
        ours_.emplace(k.number, id);
    }
    return answers(rule, k.phase, k.file, {}, weight);
}

// ---- What the phases did

Expected<void> Machine::answers(const ee::Rule& rule, size_t phase, const std::string& file, std::optional<size_t> only, int weight)
{
    std::vector<ee::Rule> done;
    for (size_t i = 0; i < rule.body.size(); i++) {
        if (rule.body[i].kind != LitKind::atom) {
            continue;
        }
        const auto r = size_t(user_.find_rel(rule.body[i].atom.rel));
        const auto to = known_[r].answered.find(phase);
        if (to == known_[r].answered.end() || (only && *only != r)) {
            continue;
        }
        ee::Rule a = copy_of(rule);
        a.head.change = 0;
        a.head.args.clear();
        for (size_t c = 0; c < a.body[i].atom.args.size(); c++) {
            ExprPtr& e = a.body[i].atom.args[c];
            if (e->op == ExprOp::unnamed) {
                e->op = ExprOp::var;
                e->name = std::format("answered {}", c);
            }
            a.head.args.push_back(copy_of(e));
        }
        // Any relation of the user's will do till the body is translated.
        a.head.rel = a.body[i].atom.rel;
        LOGOS_TRY(a, translated(a, phase));
        a.head.rel = inner_name(to->second);
        if (weight < 0) {
            LOGOS_TRY_VOID(program_.remove(std::move(a), file));
            continue;
        }
        if (auto st = program_.add(copy_of(a), file); !st) {
            for (const auto& d: done) {
                LOGOS_TRY_VOID(program_.remove(copy_of(d), file));
            }
            return std::unexpected(std::move(st).error());
        }
        done.push_back(std::move(a));
    }
    return {};
}

// The rule of sys_unanswered in a phase: what the phase before it saw, without what the phases before matched.
Expected<void> Machine::unanswered(size_t event, size_t phase, int weight)
{
    LOGOS_TRY(const size_t is, seen(event, phase - 1));
    std::vector<std::pair<size_t, bool>> body{{is, true}};
    for (size_t p = 0; p < phase; p++) {
        body.push_back({known_[event].answered.at(p), false});
    }
    return own_rule(known_[event + 1].sights.at(phase), std::move(body), weight);
}

// The relation in which a phase reads one of the machine's own.
Expected<size_t> Machine::sight(size_t relation, size_t phase)
{
    if (const auto it = known_[relation].sights.find(phase); it != known_[relation].sights.end()) {
        return it->second;
    }
    const auto attrs = user_.rels[relation].attrs;
    LOGOS_TRY(const size_t inner, hidden(name(relation) + " seen" + in_phase("in", phase), attrs));
    known_[relation].sights.emplace(phase, inner);
    named_.emplace(inner, Named{relation, 0});
    if (known_[relation].sys != Sys::unanswered) {
        looks_ = true;
        if (known_[relation].sys == Sys::fired || known_[relation].sys == Sys::rounds) {
            program_.circuit().watch(true);
        }
        return inner;
    }
    const size_t event = known_[relation].of;
    for (size_t p = 0; p < phase; p++) {
        if (known_[event].answered.contains(p)) {
            continue;
        }
        LOGOS_TRY(const size_t a, hidden(name(event) + " answered" + in_phase("in", p), attrs));
        known_[event].answered.emplace(p, a);
        for (const uint64_t id: known_[event].matched_by) {
            const Kept& k = kept_.at(id);
            if (k.phase == p) {
                LOGOS_TRY_VOID(answers(ee::unpack(k.bytes), p, k.file, event, 1));
            }
        }
    }
    LOGOS_TRY_VOID(unanswered(event, phase, 1));
    return inner;
}

Machine::Row Machine::described(uint64_t id, const Kept& rule)
{
    return {flow::word_of_int(int64_t(id)), symbols().intern(phases_[rule.phase]), symbols().intern(rule.place),
            symbols().intern(ee::unpack(rule.bytes).text)};
}

Expected<void> Machine::show(Known& k, size_t to, size_t of)
{
    Circuit& c = program_.circuit();
    auto& there = k.shown[{to, of}];
    static const std::vector<Row> NONE;
    const auto& now = of < k.latest.size() ? k.latest[of] : NONE;
    if (there == now) {
        return {};
    }
    const size_t inner = k.sights.at(to);
    for (const Row& row: there) {
        LOGOS_TRY_VOID(c.change(inner, row, -1));
    }
    for (const Row& row: now) {
        LOGOS_TRY_VOID(c.change(inner, row, 1));
    }
    if (before_) {
        before_->shown.emplace_back(&k - known_.data(), std::pair{to, of}, std::move(there));
    }
    there = now;
    return {};
}

Expected<void> Machine::reflect(size_t phase)
{
    Circuit& c = program_.circuit();
    const Word of = symbols().intern(phases_[phase]);
    const auto number = [](int64_t v) { return flow::word_of_int(v); };
    using Sums = std::pair<int64_t, int64_t>;           // came, went
    const auto count = [](Sums& s, int64_t by) { (by > 0 ? s.first : s.second) += by > 0 ? by : -by; };
    std::vector<Row> fired, changed, rounds, tails, unfinished;

    std::map<uint64_t, Sums> rules;
    std::map<std::pair<uint64_t, Row>, int64_t> moved;
    StageWatch w;
    w.gave = [&](uint64_t rule, size_t, std::span<const Word> row, int64_t by) {
        const auto is = ours_.find(rule), was = gone_.find(rule);
        if (is == ours_.end() && (was == gone_.end() || !kept_.contains(was->second))) {
            return;                                     // one of the machine's own, or taken away
        }
        const uint64_t id = is != ours_.end() ? is->second : was->second;
        if (moved_.contains(id)) {
            moved[{id, Row(row.begin(), row.end())}] += by;
        }
        else {
            count(rules[id], by);
        }
    };
    w.went_round = [&](size_t relation, uint64_t n) {
        if (const auto u = user_of_.find(relation); u != user_of_.end()) {
            rounds.push_back({of, symbols().intern(name(u->second)), number(int64_t(n))});
        }
    };
    LOGOS_TRY_VOID(c.watched(phase, w));
    for (const auto& [at, by]: moved) {
        if (by) {
            count(rules[at.first], by);
        }
    }
    for (const auto& [id, n]: rules) {
        fired.push_back({of, number(int64_t(id)), number(n.first), number(n.second)});
    }

    // What a relation of the circuit is to the user, if this phase makes it.
    const auto called = [&](size_t inner) -> std::string {
        if (const auto u = user_of_.find(inner); u != user_of_.end()) {
            return known_[u->second].phase == phase ? name(u->second) : "";
        }
        if (const auto wish = wish_of_.find(inner); wish != wish_of_.end() && wish->second.first == phase) {
            const Wish& in = known_[wish->second.second].wishes.at(phase);
            return (kind(wish->second.second) == RelKind::action ? "" : in.in == inner ? "+" : "-") + name(wish->second.second);
        }
        return "";
    };
    c.tails([&](size_t inner, uint64_t level, uint64_t rows) {
        if (const auto is = called(inner); !is.empty()) {
            tails.push_back({of, symbols().intern(is), number(int64_t(level)), number(int64_t(rows))});
        }
    });
    c.unfinished([&](size_t inner, bool old) {
        if (const auto is = called(inner); !is.empty()) {
            unfinished.push_back({of, symbols().intern(is), symbols().intern(old ? "old" : "part")});
        }
    });
    c.changed([&](size_t inner) {
        const auto is = called(inner);
        if (is.empty()) {
            return;
        }
        Sums n;
        c.changes(inner, [&](auto, int64_t by) { count(n, by); });
        if (n != Sums{}) {
            changed.push_back({of, symbols().intern(is), number(n.first), number(n.second)});
        }
    });

    for (auto& k: known_ | std::views::take(OWN)) {
        std::vector<Row>* rows = k.sys == Sys::fired ? &fired : k.sys == Sys::changed ? &changed : k.sys == Sys::rounds ? &rounds
                                 : k.sys == Sys::tail ? &tails : k.sys == Sys::unfinished ? &unfinished : nullptr;
        if (!rows || k.sights.empty()) {
            continue;
        }
        std::ranges::sort(*rows);
        const auto twice = std::ranges::unique(*rows);
        rows->erase(twice.begin(), twice.end());
        if (k.latest.size() <= phase) {
            k.latest.resize(phases_.size());
        }
        std::swap(k.latest[phase], *rows);
        if (before_) {
            before_->latest.emplace_back(&k - known_.data(), phase, std::move(*rows));
        }
        for (auto it = k.sights.upper_bound(phase); it != k.sights.end(); ++it) {
            LOGOS_TRY_VOID(show(k, it->first, phase));
        }
    }
    return {};
}

Expected<void> Machine::translate(Expr& e, size_t phase)
{
    for (auto& a: e.args) {
        LOGOS_TRY_VOID(translate(*a, phase));
    }
    return translate(e.body, phase);
}

Expected<void> Machine::translate(std::vector<Literal>& body, size_t phase)
{
    for (auto& l: body) {
        if (l.kind == LitKind::constraint) {
            LOGOS_TRY_VOID(translate(*l.cond, phase));
            continue;
        }
        for (auto& a: l.atom.args) {
            LOGOS_TRY_VOID(translate(*a, phase));
        }
        const size_t r = size_t(user_.find_rel(l.atom.rel));
        size_t is = known_[r].base;
        if (known_[r].sys > Sys::now && known_[r].sys != Sys::rules) {
            LOGOS_TRY(is, sight(r, phase));
        }
        else if (kind(r) == RelKind::state || kind(r) == RelKind::event) {
            LOGOS_TRY(is, seen(r, phase));
        }
        else if (known_[r].sys == Sys::rules && known_[r].sights.empty()) {
            known_[r].sights.emplace(0, is);
            for (const auto& [id, k]: kept_) {
                LOGOS_TRY_VOID(program_.circuit().change(is, described(id, k), 1));
            }
        }
        if (const char sign = std::exchange(l.atom.change, 0)) {
            LOGOS_TRY(const Watch w, watched(is));
            is = sign == '+' ? w.came : w.went;
        }
        l.atom.rel = inner_name(is);
    }
    return {};
}

// The rule for the circuit, on the relations that its phase reads and writes.
Expected<ee::Rule> Machine::translated(const ee::Rule& rule, size_t phase)
{
    ee::Rule r = copy_of(rule);
    r.phase.clear();
    LOGOS_TRY_VOID(translate(r.body, phase));
    for (auto& a: r.head.args) {
        LOGOS_TRY_VOID(translate(*a, phase));
    }
    if (const char sign = std::exchange(r.head.change, 0)) {
        LOGOS_TRY(const Wish w, wished(size_t(user_.find_rel(r.head.rel)), phase));
        r.head.rel = inner_name(sign == '+' ? w.in : *w.out);
    }
    else if (const auto h = size_t(user_.find_rel(r.head.rel)); kind(h) == RelKind::action) {
        LOGOS_TRY(const Wish w, wished(h, phase));
        r.head.rel = inner_name(w.in);
    }
    return r;
}

// ---- What may be

bool Machine::momentary(size_t relation) const noexcept
{
    const Known& k = known_[relation];
    return kind(relation) == RelKind::event || kind(relation) == RelKind::timer
           || (kind(relation) == RelKind::plain && !k.given && k.lasting == 0);
}

bool Machine::momentary(const Kept& rule, const std::set<size_t>& but) const
{
    return rule.on_event || std::ranges::any_of(rule.rests_on, [&](size_t r) { return !but.contains(r) && momentary(r); });
}

Expected<Machine::Kept> Machine::look_at(const ee::Rule& given, const std::string& file) const
{
    ee::Rule rule = copy_of(given);
    LOGOS_TRY_VOID(ee::check_rule(user_, rule, file));
    const auto refused = [&](ee::Loc at, const std::string& why) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", file, at.line, at.column, why);
    };
    Kept k;
    k.file = file;
    k.head = size_t(rule.head.rel_id);
    if (!rule.phase.empty()) {
        const auto p = std::ranges::find(phases_, rule.phase);
        if (p == phases_.end()) {
            return refused(rule.loc, std::format("phase '{}' is not declared", rule.phase));
        }
        k.phase = size_t(p - phases_.begin());
    }

    // The head: what the rule may say of its relation.
    const std::string& head = name(k.head);
    const RelKind is = kind(k.head);
    if (k.head == NOW) {
        return refused(rule.head.loc, "'now' is the step's time: no rule makes it");
    }
    if (known_[k.head].sys != Sys::none) {
        return refused(rule.head.loc, std::format("'{}' is what the machine says of itself: no rule makes it", head));
    }
    if (rule.head.change && (is == RelKind::plain || is == RelKind::action)) {
        return refused(rule.head.loc, std::format("'{}' is {}: `{}` is a wish for a state, an event or a timer", head, word_for(is), rule.head.change));
    }
    if (!rule.head.change && is != RelKind::plain && is != RelKind::action) {
        return refused(rule.head.loc, is == RelKind::event
                                          ? std::format("'{}' is an event: a rule raises one for the next phase or step by `+{}(...)`", head, head)
                                          : std::format("'{}' is {}: a rule changes it for the next phase or step by `+{}(...)` or `-{}(...)`", head,
                                                        word_for(is), head, head));
    }
    if (rule.head.change == '-' && is == RelKind::event) {
        return refused(rule.head.loc, std::format("'{}' is an event: it goes by itself at the step's end", head));
    }

    // The body.
    std::optional<std::pair<ee::Loc, std::string>> wrong;
    atoms(rule.body, true, [&](const ee::Atom& a, bool own) {
        const size_t r = size_t(a.rel_id);
        if (wrong) {
            return;
        }
        if (known_[r].sys == Sys::unanswered && k.phase == 0) {
            wrong.emplace(a.loc, std::format("'{}' speaks of the phases before this one, and this is the first", name(r)));
        }
        else if (kind(r) == RelKind::action) {
            wrong.emplace(a.loc, std::format("'{}' is an action: it is handed out, and no rule reads it", name(r)));
        }
        else if (a.change && (kind(r) == RelKind::event || kind(r) == RelKind::timer)) {
            wrong.emplace(a.loc, std::format("'{}' is {}, there for one step: match it without `{}`", name(r), word_for(kind(r)), a.change));
        }
        else if (kind(r) == RelKind::plain && !known_[r].filled_by.empty()) {
            const Kept& by = kept_.at(*known_[r].filled_by.begin());
            if (by.phase > k.phase) {
                wrong.emplace(a.loc, std::format("'{}' is derived in the later phase '{}' ({}): carry it over by a state", name(r),
                                                 phases_[by.phase], by.place));
            }
        }
        k.reads.insert(r);
        if (own) {
            if (a.change || kind(r) == RelKind::event || kind(r) == RelKind::timer) {
                k.on_event = true;
            }
            else if (kind(r) == RelKind::plain) {
                k.rests_on.insert(r);
            }
        }
    });
    if (wrong) {
        return refused(wrong->first, wrong->second);
    }
    k.place = std::format("{}:{}:{}", file, rule.loc.line, rule.loc.column);
    const Known& h = known_[k.head];
    if (is == RelKind::plain) {
        if (!h.filled_by.empty()) {
            const Kept& by = kept_.at(*h.filled_by.begin());
            if (by.phase != k.phase) {
                return refused(rule.loc, std::format("'{}' is derived in phase '{}' ({}), and this rule is in phase '{}'", head,
                                                     phases_[by.phase], by.place, phases_[k.phase]));
            }
        }
        if (!h.readers.empty() && h.readers.begin()->first < k.phase) {
            return refused(rule.loc, std::format("'{}' is read in the earlier phase '{}': carry it over by a state", head,
                                                 phases_[h.readers.begin()->first]));
        }
    }
    k.momentary = momentary(k);
    if (!k.momentary && is != RelKind::plain && is != RelKind::state) {
        return refused(rule.loc, std::format("'{}' is {}, and nothing in the rule says when: it would come at every step. Match an event, "
                                             "now(t), or what came or went, `+r(...)` or `-r(...)`", head, word_for(is)));
    }
    if (!k.momentary && is == RelKind::plain) {
        LOGOS_TRY_VOID(may_last(k.head, std::format("{}: with this rule", k.place)));
    }
    return k;
}

// Whether a derived relation may have rows that stay from step to step: not if something rests on
// it that must not.
Expected<void> Machine::may_last(size_t relation, const std::string& why) const
{
    if (!momentary(relation)) {
        return {};
    }
    std::set<size_t> last{relation};
    std::vector<size_t> open{relation};
    while (!open.empty()) {
        const size_t r = open.back();
        open.pop_back();
        for (const uint64_t id: known_[r].rested_on_by) {
            const Kept& k = kept_.at(id);
            if (momentary(k, last)) {
                continue;
            }
            if (kind(k.head) == RelKind::plain) {
                if (momentary(k.head) && last.insert(k.head).second) {
                    open.push_back(k.head);
                }
            }
            else if (kind(k.head) != RelKind::state) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{} '{}' has rows that stay from step to step, and '{}', {}, rests on them ({})", why,
                                  name(relation), name(k.head), word_for(kind(k.head)), k.place);
            }
        }
    }
    return {};
}

// `relations` are no longer momentary, and so the rules that have nothing else to rest on.
void Machine::lasts(std::vector<size_t> relations)
{
    while (!relations.empty()) {
        const size_t r = relations.back();
        relations.pop_back();
        for (const uint64_t id: known_[r].rested_on_by) {
            Kept& k = kept_.at(id);
            if (!k.momentary || momentary(k)) {
                continue;
            }
            k.momentary = false;
            if (kind(k.head) == RelKind::plain && momentary(k.head)) {
                relations.push_back(k.head);
            }
            known_[k.head].lasting++;
        }
    }
}

// A rule that made `relation` last is gone. It, and those that lasted because of it, are taken for
// momentary until something else says no: so it does not matter that they rest on each other.
void Machine::settle(size_t relation)
{
    std::set<size_t> region{relation};
    std::vector<size_t> open{relation};
    while (!open.empty()) {
        const size_t r = open.back();
        open.pop_back();
        for (const uint64_t id: known_[r].rested_on_by) {
            const Kept& k = kept_.at(id);
            if (!k.momentary && kind(k.head) == RelKind::plain && region.insert(k.head).second) {
                open.push_back(k.head);
            }
        }
    }
    for (const size_t r: region) {
        known_[r].lasting = 0;
    }
    std::vector<size_t> last;
    for (const size_t r: region) {
        for (const uint64_t id: known_[r].filled_by) {
            Kept& k = kept_.at(id);
            k.momentary = k.on_event || std::ranges::any_of(k.rests_on, [&](size_t x) { return region.contains(x) ? !known_[x].given : momentary(x); });
            known_[r].lasting += !k.momentary;
        }
    }
    for (const size_t r: region) {
        if (!momentary(r)) {
            last.push_back(r);
        }
    }
    lasts(std::move(last));
}

// ---- Rules

bool Machine::is_fact(const ee::Rule& rule) const
{
    const int r = user_.find_rel(rule.head.rel);
    return r >= 0 && rule.body.empty() && !rule.head.change && kind(size_t(r)) != RelKind::plain && kind(size_t(r)) != RelKind::action
           && known_[size_t(r)].sys == Sys::none;
}

Expected<std::vector<Note>> Machine::add(ee::Rule rule, const std::string& file)
{
    if (is_fact(rule)) {
        LOGOS_TRY_VOID(fact(rule, file, 1));
        return std::vector<Note>{};
    }
    LOGOS_TRY(Kept k, look_at(rule, file));
    const bool begins = kind(k.head) == RelKind::plain && known_[k.head].filled_by.empty();
    const auto phase = known_[k.head].phase;
    if (begins) {
        known_[k.head].phase = k.phase;
        program_.circuit().set_stage(known_[k.head].base, k.phase);
    }
    const auto refused = [&](auto e) {
        if (begins) {
            known_[k.head].phase = phase;
            program_.circuit().set_stage(known_[k.head].base, 0);
        }
        return std::unexpected(std::move(e));
    };
    auto inner = translated(rule, k.phase);
    if (!inner) {
        return refused(std::move(inner.error()));
    }
    auto notes = program_.add(copy_of(*inner), file);
    if (!notes) {
        return refused(std::move(notes.error()));
    }
    const RuleChange change = program_.last();
    if (limited_) {
        given_.push_back([bytes = ee::pack(rule), file, last = last_, first = change.times == 1](Machine& m) -> Expected<void> {
            LOGOS_TRY_VOID(m.remove(ee::unpack(bytes), file));
            if (first) {
                m.last_ = last;
            }
            return {};
        });
    }
    if (change.times > 1) {
        touched_ = ours_.at(change.rule);
        kept_.at(touched_).times = change.times;
        return notes;
    }
    if (auto st = answers(rule, k.phase, file, {}, 1); !st) {
        LOGOS_TRY_VOID(program_.remove(std::move(*inner), file));
        if (limited_) {
            given_.pop_back();
        }
        return refused(std::move(st.error()));
    }
    const uint64_t id = touched_ = again_ ? *std::exchange(again_, {}) : ++last_;
    k.number = change.rule;
    k.bytes = ee::pack(rule);
    ours_.emplace(change.rule, id);
    Known& h = known_[k.head];
    h.filled_by.insert(id);
    for (const size_t r: k.reads) {
        known_[r].readers[k.phase]++;
        if (k.phase > 0 && (kind(r) == RelKind::state || kind(r) == RelKind::event)) {
            known_[r].read_later.insert(id);
        }
        if (r >= OWN && (kind(r) == RelKind::event || kind(r) == RelKind::timer)) {
            known_[r].matched_by.insert(id);
        }
    }
    for (const size_t r: k.rests_on) {
        known_[r].rested_on_by.insert(id);
    }
    if (!known_[RULES].sights.empty()) {
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, described(id, k), 1));
    }
    const bool last = !k.momentary && kind(k.head) == RelKind::plain;
    const bool first = last && momentary(k.head);
    const size_t head = k.head;
    kept_.emplace(id, std::move(k));
    if (last) {
        h.lasting++;
    }
    if (first) {
        lasts({head});
    }
    return notes;
}

Expected<void> Machine::remove(ee::Rule rule, const std::string& file)
{
    if (is_fact(rule)) {
        return fact(rule, file, -1);
    }
    ee::Rule checked = copy_of(rule);
    LOGOS_TRY_VOID(ee::check_rule(user_, checked, file));
    size_t phase = 0;
    if (!rule.phase.empty()) {
        phase = size_t(std::ranges::find(phases_, rule.phase) - phases_.begin());
    }
    const size_t head = size_t(checked.head.rel_id);
    const bool wish = rule.head.change != 0 || kind(head) == RelKind::action;
    if (phase == phases_.size() || head == NOW || (wish && !known_[head].wishes.contains(phase))) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    if (rule.head.change == '-' && !known_[head].wishes.at(phase).out) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    LOGOS_TRY(auto inner, translated(rule, phase));
    LOGOS_TRY_VOID(program_.remove(std::move(inner), file));
    const RuleChange change = program_.last();
    const uint64_t id = touched_ = ours_.at(change.rule);
    if (change.times > 0) {
        kept_.at(id).times = change.times;
        if (limited_) {
            given_.push_back([bytes = ee::pack(rule), file](Machine& m) -> Expected<void> {
                LOGOS_TRY(const auto notes, m.add(ee::unpack(bytes), file));
                (void)notes;
                return {};
            });
        }
        return {};
    }
    ours_.erase(change.rule);
    const Kept k = std::move(kept_.at(id));
    kept_.erase(id);
    if (limited_) {
        given_.push_back([bytes = k.bytes, file = k.file, id, number = change.rule](Machine& m) -> Expected<void> {
            m.again_ = id;
            LOGOS_TRY(const auto notes, m.add(ee::unpack(bytes), file));
            (void)notes;
            if (m.kept_.at(id).number != number) {
                m.gone_.emplace(number, id);
                m.moved_.insert(id);
            }
            return {};
        });
    }
    LOGOS_TRY_VOID(answers(ee::unpack(k.bytes), k.phase, k.file, {}, -1));
    if (!known_[RULES].sights.empty()) {
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, described(id, k), -1));
    }
    known_[k.head].filled_by.erase(id);
    if (kind(k.head) == RelKind::plain && known_[k.head].filled_by.empty()) {
        // Whoever asks for its absence need not wait for its phase.
        program_.circuit().set_stage(known_[k.head].base, 0);
    }
    for (const size_t r: k.reads) {
        if (--known_[r].readers[k.phase] == 0) {
            known_[r].readers.erase(k.phase);
        }
        known_[r].read_later.erase(id);
        known_[r].matched_by.erase(id);
    }
    for (const size_t r: k.rests_on) {
        known_[r].rested_on_by.erase(id);
    }
    if (!k.momentary && kind(k.head) == RelKind::plain) {
        settle(k.head);
    }
    return {};
}

Expected<std::vector<Note>> Machine::check(ee::Rule rule, const std::string& file)
{
    if (is_fact(rule)) {
        ee::Rule c = copy_of(rule);
        LOGOS_TRY_VOID(ee::check_rule(user_, c, file));
        return std::vector<Note>{};
    }
    LOGOS_TRY(auto notes, add(rule, file));
    LOGOS_TRY_VOID(remove(std::move(rule), file));
    return notes;
}

Expected<Word> Machine::constant(const Expr& e, const std::string& file)
{
    if (e.op == ExprOp::constant) {
        if (e.kind == ee::Kind::symbol) {
            return symbols().intern(e.text);
        }
        ee::SymbolTable none;
        const auto v = ee::parse(e.kind, e.text, none);
        if (!v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' is not a {}", file, e.loc.line, e.loc.column, e.text,
                              ee::to_string(e.kind));
        }
        return word_of(e.kind, *v);
    }
    if (e.op == ExprOp::functor && e.name == "@pack") {
        std::vector<Records::Field> fields;
        for (const auto& a: e.args) {
            LOGOS_TRY(const Word w, constant(*a, file));
            fields.push_back({a->kind, w});
        }
        return records().intern(fields);
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: a row has constants only", file, e.loc.line,
                      e.loc.column);
}

Expected<void> Machine::fact(const ee::Rule& rule, const std::string& file, int weight)
{
    LOGOS_TRY(const auto of, row_of(rule, file));
    return change(of.first, of.second, weight);
}

Expected<std::pair<size_t, Machine::Row>> Machine::row_of(const ee::Rule& fact, const std::string& file)
{
    ee::Rule r = copy_of(fact);
    LOGOS_TRY_VOID(ee::check_rule(user_, r, file));
    Row row;
    for (const auto& a: r.head.args) {
        LOGOS_TRY(const Word w, constant(*a, file));
        row.push_back(w);
    }
    return std::pair{size_t(r.head.rel_id), std::move(row)};
}

// ---- Steps

Expected<void> Machine::change(size_t relation, std::span<const Word> given, int weight)
{
    if (relation >= user_.rels.size() || given.size() != user_.rels[relation].attrs.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a row of {} values for relation {}", given.size(),
                          relation < user_.rels.size() ? "'" + name(relation) + "'" : std::to_string(relation));
    }
    if (weight != 1 && weight != -1) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a row comes or goes, +1 or -1, not {}", weight);
    }
    if (known_[relation].sys != Sys::none || kind(relation) == RelKind::action) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "'{}' has no rows from outside", name(relation));
    }
    Known& k = known_[relation];
    const Row row(given.begin(), given.end());
    const bool on = weight > 0;
    if (limited_ && kind(relation) != RelKind::plain) {
        // A row more in `taken_back` is only looked at once more.
        const auto it = k.pending.find(row);
        const bool timer = kind(relation) == RelKind::timer;
        given_.push_back([relation, row, was = it == k.pending.end() ? std::optional<bool>() : it->second,
                          set = timer && timers_.contains({flow::int_of_word(row[0]), {relation, row}}), timer](Machine& m) -> Expected<void> {
            Known& k = m.known_[relation];
            k.pending.erase(row);
            if (was) {
                k.pending.emplace(row, *was);
            }
            if (timer) {
                const std::pair at{flow::int_of_word(row[0]), std::pair{relation, row}};
                set ? void(m.timers_.insert(at)) : void(m.timers_.erase(at));
            }
            return {};
        });
    }
    switch (kind(relation)) {
        case RelKind::plain:
            if (!k.given) {
                LOGOS_TRY_VOID(may_last(relation, "given from outside,"));
                const bool was = momentary(relation);
                k.given = true;
                if (was) {
                    lasts({relation});
                }
                if (limited_) {
                    given_.push_back([relation](Machine& m) -> Expected<void> {
                        m.known_[relation].given = false;
                        m.settle(relation);
                        return {};
                    });
                }
            }
            if (limited_) {
                given_rows_.insert(given_rows_.end(), {relation, Word(int64_t(weight))});
                given_rows_.insert(given_rows_.end(), given.begin(), given.end());
            }
            return program_.circuit().change(k.base, given, weight);
        case RelKind::state:
            if (program_.circuit().contains(k.base, given) == on) {
                if (k.pending.erase(row)) {
                    k.taken_back.insert(row);
                }
            }
            else {
                k.pending[row] = on;
            }
            return {};
        case RelKind::timer:
            if (on) {
                timers_.insert({flow::int_of_word(row[0]), {relation, row}});
            }
            else {
                timers_.erase({flow::int_of_word(row[0]), {relation, row}});
            }
            k.pending[row] = on;
            return {};
        default:
            if (on) {
                k.pending[row] = true;
            }
            else {
                k.pending.erase(row);
            }
            return {};
    }
}

Expected<void> Machine::feed(int64_t time)
{
    Circuit& c = program_.circuit();
    Expected<void> st{};
    const auto give = [&](size_t inner, std::span<const Word> row, int64_t w) {
        if (st) {
            st = c.change(inner, row, w);
        }
    };
    // What each phase saw last.
    for (auto& [inner, w]: watches_) {
        if (const auto from = std::exchange(w.begins_as, std::nullopt)) {
            if (*from == inner) {
                c.rows(inner, [&](auto row) { give(w.before, row, 1); });
                continue;
            }
            auto& seen = w.began.emplace();
            c.rows(*from, [&](auto row) { seen.emplace(row.begin(), row.end()); });
            for (const Wish& wish: std::exchange(w.through, {})) {
                if (wish.out) {
                    c.rows(*wish.out, [&](auto row) { seen.erase(Row(row.begin(), row.end())); });
                }
                c.rows(wish.in, [&](auto row) { seen.emplace(row.begin(), row.end()); });
            }
            for (const Row& row: seen) {
                give(w.before, row, 1);
            }
        }
        else if (const auto began = std::exchange(w.began, std::nullopt)) {
            // The changes of a relation that is new are not those of what was seen before it.
            for (const Row& row: *began) {
                give(w.before, row, -1);
            }
            c.rows(inner, [&](auto row) { give(w.before, row, 1); });
        }
        else {
            c.changes(inner, [&](auto row, int64_t by) { give(w.before, row, by > 0 ? 1 : -1); });
        }
    }
    fresh_.clear();
    known_[NOW].pending = {{Row{flow::word_of_int(time)}, true}};
    while (!timers_.empty() && timers_.begin()->first <= time) {
        if (before_) {
            before_->timers.push_back(*timers_.begin());
        }
        const auto [relation, row] = timers_.begin()->second;
        timers_.erase(timers_.begin());
        Known& k = known_[relation];
        k.pending[row] = false;
        give(k.base, row, 1);
        k.due.push_back(row);
    }
    for (Known& k: known_) {
        for (const auto& [to, inner]: k.sights) {
            for (size_t of = to; st && of < k.latest.size(); of++) {
                st = show(k, to, of);
            }
        }
    }
    for (const size_t r: special_) {
        Known& k = known_[r];
        if (kind(r) == RelKind::event || kind(r) == RelKind::timer) {
            for (const Row& row: std::exchange(k.alive, std::exchange(k.due, {}))) {
                give(k.base, row, -1);
            }
        }
        for (const auto& [row, on]: std::exchange(k.pending, {})) {
            if (kind(r) == RelKind::timer) {
                if (c.contains(*k.waits, row) != on) {
                    give(*k.waits, row, on ? 1 : -1);
                }
                continue;
            }
            give(k.base, row, on ? 1 : -1);
            if (kind(r) == RelKind::event) {
                k.alive.push_back(row);
            }
        }
    }
    return st;
}

bool Machine::there_after(const Known& k, const Row& row) const
{
    const Circuit& c = program_.circuit();
    bool there = c.contains(k.versions.empty() ? k.base : k.versions.rbegin()->second, row);
    for (const auto& [phase, wish]: k.wishes) {
        if (k.versions.empty() || phase > k.versions.rbegin()->first) {
            there = c.contains(wish.in, row) || (there && !(wish.out && c.contains(*wish.out, row)));
        }
    }
    return there;
}

// What the step leaves for the next one.
void Machine::collect()
{
    const Circuit& c = program_.circuit();
    for (const size_t r: special_) {
        Known& k = known_[r];
        if (k.wishes.empty() || kind(r) == RelKind::action) {
            continue;
        }
        if (kind(r) == RelKind::state) {
            std::set<Row> changed = std::exchange(k.taken_back, {});
            const auto look = [&](size_t inner) { c.changes(inner, [&](auto row, int64_t) { changed.emplace(row.begin(), row.end()); }); };
            // Not at the versions' changes: one that is new says nothing of a row that it never had.
            look(k.base);
            for (const auto& [phase, wish]: k.wishes) {
                look(wish.in);
                look(*wish.out);
            }
            for (const Row& row: changed) {
                if (const bool on = there_after(k, row); on != c.contains(k.base, row)) {
                    k.pending[row] = on;
                }
            }
            continue;
        }
        for (const auto& [phase, wish]: k.wishes) {
            if (kind(r) == RelKind::event) {
                if (phase + 1 == phases_.size()) {
                    c.rows(wish.in, [&](auto row) { k.pending[Row(row.begin(), row.end())] = true; });
                }
                continue;
            }
            const auto set = [&](size_t inner, bool on) {
                c.rows(inner, [&](auto words) {
                    const Row row(words.begin(), words.end());
                    if (on) {
                        timers_.insert({flow::int_of_word(row[0]), {r, row}});
                    }
                    else {
                        timers_.erase({flow::int_of_word(row[0]), {r, row}});
                    }
                    k.pending[row] = on;
                });
            };
            set(*wish.out, false);
            set(wish.in, true);
        }
    }
}

Expected<void> Machine::step(int64_t time)
{
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    if (time_ && time < *time_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a step at {} after one at {}: time does not go back", time, *time_);
    }
    ok_ = false;
    diagnosis_.reset();
    if (limited_) {
        remember();
    }
    if (auto st = make(time); !st) {
        Circuit& c = program_.circuit();
        if (before_ && c.drop()) {
            if (c.diagnosis() && error_code(st.error()) == ErrorCode::REFUSED) {
                diagnosis_ = in_terms(*c.diagnosis());
            }
            recall();
            ok_ = true;
        }
        return st;
    }
    before_.reset();
    given_.clear();
    given_rows_.clear();
    gone_.clear();
    moved_.clear();
    time_ = time;
    collect();
    ok_ = true;
    return {};
}

Expected<void> Machine::make(int64_t time)
{
    LOGOS_TRY_VOID(program_.circuit().hold());
    LOGOS_TRY_VOID(feed(time));
    if (looks_) {
        Circuit& c = program_.circuit();
        LOGOS_TRY_VOID(c.begin());
        for (size_t p = 0; p < phases_.size(); p++) {
            LOGOS_TRY_VOID(c.run(p));
            LOGOS_TRY_VOID(reflect(p));
        }
        return c.end();
    }
    return program_.step();
}

// ---- Limits

void Machine::set_limits(const Limits& limits)
{
    limited_ = bool(limits);
    program_.circuit().set_limits(limits);
    if (!limited_) {
        given_.clear();
        given_rows_.clear();
    }
}

void Machine::remember()
{
    Before& b = before_.emplace();
    for (const size_t r: special_) {
        const Known& k = known_[r];
        if (!k.pending.empty() || !k.alive.empty() || !k.due.empty()) {
            b.rows.emplace_back(r, k.pending, k.alive, k.due);
        }
    }
    for (const auto& [inner, w]: watches_) {
        if (w.begins_as || w.began) {
            b.watches.emplace_back(inner, w);
        }
    }
    b.fresh = fresh_;
}

void Machine::recall()
{
    Before b = std::move(*before_);
    before_.reset();
    for (const size_t r: special_) {
        Known& k = known_[r];
        k.pending.clear();
        k.alive.clear();
        k.due.clear();
    }
    for (auto& [r, pending, alive, due]: b.rows) {
        known_[r].pending = std::move(pending);
        known_[r].alive = std::move(alive);
        known_[r].due = std::move(due);
    }
    for (auto& [inner, w]: b.watches) {
        watches_.at(inner) = std::move(w);
    }
    fresh_ = std::move(b.fresh);
    timers_.insert(b.timers.begin(), b.timers.end());
    for (auto& [r, phase, rows]: b.latest | std::views::reverse) {
        known_[r].latest[phase] = std::move(rows);
    }
    for (auto& [r, at, rows]: b.shown | std::views::reverse) {
        known_[r].shown[at] = std::move(rows);
    }
}

Expected<void> Machine::take_back()
{
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    ok_ = false;
    Circuit& c = program_.circuit();
    for (size_t i = 0; i < given_rows_.size();) {
        const size_t relation = given_rows_[i], n = user_.rels[relation].attrs.size();
        LOGOS_TRY_VOID(c.change(known_[relation].base, std::span(given_rows_).subspan(i + 2, n), -int64_t(given_rows_[i + 1])));
        i += 2 + n;
    }
    given_rows_.clear();
    limited_ = false;                               // what takes back is not to be taken back
    c.revive(true);
    Expected<void> st{};
    for (auto it = given_.rbegin(); st && it != given_.rend(); ++it) {
        st = (*it)(*this);
    }
    c.revive(false);
    limited_ = true;
    given_.clear();
    ok_ = bool(st);
    return st;
}

Diagnosis Machine::in_terms(const Diagnosis& of) const
{
    Diagnosis d = of;
    d.relations.clear();
    d.rules.clear();
    d.grows.clear();
    for (auto g: of.relations) {
        if (const auto n = named_.find(g.relation); n != named_.end()) {
            g.change = n->second.change;
            g.relation = n->second.relation;
            d.relations.push_back(g);
        }
    }
    for (const uint64_t rule: of.rules) {
        if (const auto is = ours_.find(rule); is != ours_.end()) {
            d.rules.push_back(is->second);
        }
    }
    for (auto g: of.grows) {
        if (const auto n = named_.find(g.relation); n != named_.end()) {
            g.relation = n->second.relation;
            d.grows.push_back(g);
        }
    }
    if (!of.way.nodes.empty()) {
        d.way = in_terms(of.way);
    }
    return d;
}

// The last version that a step has filled: rules that came since may have made more.
size_t Machine::last_seen(const Known& k) const
{
    size_t v = k.versions.empty() ? k.base : k.versions.rbegin()->second;
    for (auto it = fresh_.find(v); it != fresh_.end(); it = fresh_.find(v)) {
        v = it->second.first;
    }
    return v;
}

void Machine::rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const
{
    const Circuit& c = program_.circuit();
    const Known& k = known_[relation];
    if (k.sys == Sys::unanswered || (k.sys > Sys::now && k.sys != Sys::rules)) {
        for (const auto& of: k.latest) {
            std::ranges::for_each(of, fn);
        }
        if (k.sys == Sys::unanswered && !k.sights.empty()) {
            c.rows(k.sights.rbegin()->second, fn);
        }
        return;
    }
    switch (kind(relation)) {
        case RelKind::state:
            c.rows(k.base, [&](auto row) {
                if (!k.pending.contains(Row(row.begin(), row.end()))) {
                    fn(row);
                }
            });
            for (const auto& [row, on]: k.pending) {
                if (on) {
                    fn(row);
                }
            }
            break;
        case RelKind::timer:
            for (const auto& t: timers_) {
                if (t.second.first == relation) {
                    fn(t.second.second);
                }
            }
            break;
        case RelKind::action: {
            std::set<Row> all;              // of more than one phase maybe
            for (const auto& [phase, wish]: k.wishes) {
                c.rows(wish.in, [&](auto row) { all.emplace(row.begin(), row.end()); });
            }
            std::ranges::for_each(all, fn);
            break;
        }
        default: c.rows(last_seen(k), fn);
    }
}

void Machine::actions(const std::function<void(size_t, std::span<const Word>)>& fn) const
{
    for (const size_t r: special_) {
        if (kind(r) == RelKind::action) {
            rows(r, [&](auto row) { fn(r, row); });
        }
    }
}

// ---- Why

std::optional<Machine::Told> Machine::rule(uint64_t number) const
{
    const auto it = kept_.find(number);
    return it == kept_.end() ? std::nullopt : std::optional(Told{it->second.place, ee::unpack(it->second.bytes).text, it->second.phase});
}

Expected<Explanation> Machine::why(size_t relation, std::span<const Word> row, const WhyLimits& limits)
{
    const Known& k = known_[relation];
    const Circuit& c = program_.circuit();
    const Row key(row.begin(), row.end());
    bool there = false;
    std::optional<size_t> inner;                    // where the circuit has it
    if (kind(relation) == RelKind::plain && k.sys == Sys::none) {
        inner = k.base;
    }
    else if (kind(relation) == RelKind::event && k.sys == Sys::none) {
        inner = last_seen(k);
    }
    else if (k.sys != Sys::none) {
        rows(relation, [&](auto r) { there |= std::ranges::equal(r, row); });
    }
    else if (const auto next = k.pending.find(key); kind(relation) == RelKind::timer) {
        there = timers_.contains({flow::int_of_word(row[0]), {relation, key}});
    }
    else {
        there = kind(relation) == RelKind::action || (next != k.pending.end() ? next->second : c.contains(k.base, row));
    }
    // A wish of this step says more than that the row was there.
    for (auto it = k.wishes.rbegin(); there && !inner && it != k.wishes.rend(); ++it) {
        if (c.contains(it->second.in, row)) {
            inner = it->second.in;
        }
    }
    if (!inner) {
        if (!there || kind(relation) == RelKind::action) {
            return make_error(ErrorCode::NOT_FOUND, "no such row in '{}'", name(relation));
        }
        Explanation one;
        one.nodes.push_back({.kind = Reason::given, .relation = relation, .cells = {row.begin(), row.end()}, .equal = {}, .what = {}, .kinds = {}});
        return one;
    }
    auto found = program_.circuit().why(*inner, row, limits);
    if (!found) {
        return error_code(found.error()) == ErrorCode::NOT_FOUND ? make_error(ErrorCode::NOT_FOUND, "no such row in '{}'", name(relation))
                                                                 : std::move(found);
    }
    return in_terms(*found);
}

Expected<std::pair<size_t, std::vector<std::optional<Word>>>> Machine::cells_of(const ee::Rule& fact, const std::string& file)
{
    ee::Rule r = copy_of(fact);
    const int relation = user_.find_rel(r.head.rel);
    std::vector<bool> open;
    for (size_t i = 0; i < r.head.args.size(); i++) {
        auto& a = r.head.args[i];
        open.push_back(a->op == ExprOp::unnamed);
        if (open.back() && relation >= 0 && i < user_.rels[size_t(relation)].attrs.size()) {
            // Any constant of the kind, for the check.
            const auto kind = user_.rels[size_t(relation)].attrs[i].kind;
            a->op = ExprOp::constant;
            a->text = kind == ee::Kind::symbol ? "" : kind == ee::Kind::float_ ? "0.0" : "0";
            a->literal_string = kind == ee::Kind::symbol;
            a->literal_float = kind == ee::Kind::float_;
            a->literal_unsigned = kind == ee::Kind::unsigned_;
        }
    }
    LOGOS_TRY(const auto row, row_of(r, file));
    std::pair<size_t, std::vector<std::optional<Word>>> out{row.first, {row.second.begin(), row.second.end()}};
    for (size_t i = 0; i < open.size(); i++) {
        if (open[i]) {
            out.second[i].reset();
        }
    }
    return out;
}

Expected<Explanation> Machine::why_not(size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits)
{
    std::optional<Row> is;
    rows(relation, [&](std::span<const Word> row) {
        if (!is && std::ranges::equal(cells, row, [](const auto& c, Word w) { return !c || *c == w; })) {
            is.emplace(row.begin(), row.end());
        }
    });
    if (is) {
        return why(relation, *is, limits);
    }
    const Known& k = known_[relation];
    Explanation out;
    out.nodes.push_back({.kind = Reason::missing, .relation = relation, .cells = {cells.begin(), cells.end()}, .equal = {}, .what = {}, .kinds = {}});
    // What a tree says below its root, with the relations and the rules as the user knows them.
    const auto add = [&](const Explanation& e) {
        const size_t at = out.nodes.size() - 1;
        for (size_t i = 1; i < e.nodes.size(); i++) {
            Reason r = e.nodes[i];
            r.parent = r.parent ? r.parent + at : 0;
            if (r.relation) {
                const Named& n = named_.at(*r.relation);
                r.relation = n.relation;
                r.change = n.change;
            }
            if (r.kind == Reason::nearly) {
                r.rule = ours_.at(r.rule);
            }
            out.nodes.push_back(std::move(r));
        }
        out.nodes[0].more |= e.nodes[0].more;
        if (e.nodes[0].what == "unfinished") {
            out.nodes[0].what = e.nodes[0].what;
        }
        out.unfit += e.unfit;
        out.looked += e.looked;
        out.whole &= e.whole;
    };
    // Why a wish was made, below the root.
    const auto tree = [&](const Explanation& e) {
        const size_t at = out.nodes.size();
        Explanation of = in_terms(e);
        for (size_t i = 0; i < of.nodes.size(); i++) {
            of.nodes[i].parent = i ? of.nodes[i].parent + at : 0;
            of.nodes[i].same += of.nodes[i].kind == Reason::again ? at : 0;
            out.nodes.push_back(std::move(of.nodes[i]));
        }
        out.looked += of.looked;
        out.whole &= of.whole;
    };
    std::vector<size_t> inner;
    if (kind(relation) == RelKind::plain && k.sys == Sys::none) {
        inner.push_back(k.base);
    }
    for (const auto& [phase, wish]: k.wishes) {
        inner.push_back(wish.in);
        if (!wish.out) {
            continue;
        }
        // Taken away by a wish of this step.
        std::optional<Row> gone;
        program_.circuit().rows(*wish.out, [&](std::span<const Word> row) {
            if (!gone && std::ranges::equal(cells, row, [](const auto& c, Word w) { return !c || *c == w; })) {
                gone.emplace(row.begin(), row.end());
            }
        });
        if (gone) {
            LOGOS_TRY(const auto e, program_.circuit().why(*wish.out, *gone, limits));
            tree(e);
        }
    }
    bool rules = false;
    for (const size_t r: inner) {
        LOGOS_TRY(const auto e, program_.circuit().why_not(r, cells, limits));
        if (e.nodes[0].kind == Reason::missing) {
            rules |= e.nodes[0].what != "no rules";
            add(e);
        }
        else {
            // Wished, and not there: an event for the next step, or a later phase took it away.
            rules = true;
            tree(e);
        }
    }
    if (!rules) {
        out.nodes[0].what = "no rules";
    }
    return out;
}

// The circuit's tree without what the machine put between: versions of a relation, what is kept to see
// a change by.
Explanation Machine::in_terms(const Explanation& of) const
{
    const auto& nodes = of.nodes;
    std::vector<std::vector<size_t>> kids(nodes.size());
    for (size_t i = 1; i < nodes.size(); i++) {
        kids[nodes[i].parent].push_back(i);
    }
    Explanation out;
    out.looked = of.looked;
    std::vector<std::optional<size_t>> now(nodes.size());   // where a node went
    struct Todo {
        size_t node, parent;
    };
    std::vector<Todo> todo{{0, 0}};
    for (size_t next = 0; next < todo.size(); next++) {
        size_t i = todo[next].node;
        std::vector<size_t> passed;
        char change = 0;
        // Down through our own rules, to the row that each passes on. A row that is told elsewhere is told here if it is not
        // yet: where it was may be below a row that is not gone into.
        while (true) {
            i = nodes[i].kind == Reason::again ? nodes[i].same : i;
            passed.push_back(i);
            if (now[i] || nodes[i].kind != Reason::derived || ours_.contains(nodes[i].rule)) {
                break;
            }
            const auto n = named_.find(*nodes[i].relation);
            if (n != named_.end() && n->second.change) {
                change = n->second.change;
            }
            if (change == '-' || (n != named_.end() && known_[n->second.relation].sys != Sys::none)) {
                break;                              // it was there, and is not; or what a phase did, which is not gone into
            }
            const auto kid = std::ranges::find_if(kids[i], [&](size_t x) { return nodes[x].kind != Reason::absent; });
            if (kid == kids[i].end()) {
                break;
            }
            i = *kid;
        }
        Reason r = nodes[i];
        r.parent = todo[next].parent;
        r.rule = 0;
        if (now[i]) {
            r.kind = Reason::again;
            r.same = *now[i];
        }
        else if (r.kind == Reason::derived) {
            if (const auto rule = ours_.find(nodes[i].rule); rule != ours_.end()) {
                r.rule = rule->second;
            }
            else {
                r.kind = Reason::given;
            }
        }
        if (r.relation) {
            const auto n = named_.find(*r.relation);
            if (n == named_.end()) {
                continue;                           // only what our own rules ask
            }
            r.relation = n->second.relation;
            r.change = change ? change : n->second.change;
        }
        for (const size_t p: passed) {
            now[p] = r.kind == Reason::again ? r.same : out.nodes.size();
        }
        if (r.kind != Reason::given && r.kind != Reason::again) {
            for (const size_t kid: kids[i]) {
                todo.push_back({kid, out.nodes.size()});
            }
        }
        out.whole &= r.kind != Reason::deeper;
        out.nodes.push_back(std::move(r));
    }
    return out;
}

std::optional<int64_t> Machine::wake() const noexcept
{
    return timers_.empty() ? std::nullopt : std::optional(timers_.begin()->first);
}

bool Machine::waiting() const noexcept
{
    for (const size_t r: special_) {
        if (kind(r) != RelKind::timer && !known_[r].pending.empty()) {
            return true;
        }
    }
    return !program_.circuit().finished() || (time_ && !timers_.empty() && timers_.begin()->first <= *time_);
}

}
