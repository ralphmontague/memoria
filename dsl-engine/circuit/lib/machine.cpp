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
#include <memoria/ee/values.hpp>

#include <algorithm>
#include <format>

namespace memoria::circuit {

namespace {

using ee::Expr;
using ee::ExprOp;
using ee::ExprPtr;
using ee::LitKind;
using ee::Literal;
using ee::RelKind;

constexpr size_t NOW = 0;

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
    if (const auto r = declare(p); !r) {
        panic("a machine's own relation: {}", r.error().message());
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
    for (auto& r: inner.rels) {
        if (r.name == "now" && !known_.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: 'now' is the step's time, which every program has", more.file,
                              r.loc.line, r.loc.column);
        }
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
    for (const auto& r: more.rels) {
        Known k;
        k.base = size_t(program_.declared().find_rel(r.name));
        k.given = r.is == RelKind::plain && r.input;
        user_.add_rel(r);
        known_.push_back(std::move(k));
        if (r.is == RelKind::timer) {
            LOGOS_TRY(known_.back().waits, hidden(r.name + " waiting", r.attrs));
        }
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

Expected<size_t> Machine::hidden(const std::string& name, const std::vector<ee::Attr>& attrs)
{
    ee::Program p;
    ee::RelDecl d;
    d.name = name;
    d.attrs = attrs;
    d.input = d.output = true;          // no notes about it
    p.rels.push_back(std::move(d));
    LOGOS_TRY_VOID(program_.declare(p));
    return size_t(program_.declared().find_rel(name));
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
    for (const auto& [q, wish]: k.wishes) {
        if (q >= phase) {
            break;
        }
        auto it = k.versions.find(q);
        if (it == k.versions.end()) {
            LOGOS_TRY(const size_t v, hidden(name(relation) + in_phase("after", q), user_.rels[relation].attrs));
            LOGOS_TRY_VOID(own_rule(v, {{wish.in, true}}, 1));
            LOGOS_TRY_VOID(wish.out ? own_rule(v, {{is, true}, {*wish.out, false}}, 1) : own_rule(v, {{is, true}}, 1));
            fresh_.emplace(v, is);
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
    for (auto it = fresh_.find(inner); it != fresh_.end(); it = fresh_.find(it->second)) {
        w.begins_as = it->second;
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
    LOGOS_TRY(w.in, hidden("+" + is, attrs));
    if (kind(relation) != RelKind::event) {
        LOGOS_TRY(w.out, hidden("-" + is, attrs));
    }
    std::vector<uint64_t> later;
    for (const uint64_t id: k.read_later) {
        const Kept& r = kept_.at(id);
        if (r.phase > phase) {
            LOGOS_TRY(const auto rule, translated(*r.tree, r.phase));
            for (uint64_t i = 0; i < r.times; i++) {
                LOGOS_TRY_VOID(program_.remove(copy_of(rule), r.place));
            }
            ours_.erase(program_.last().rule);
            later.push_back(id);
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
        const Kept& r = kept_.at(id);
        LOGOS_TRY(const auto rule, translated(*r.tree, r.phase));
        for (uint64_t i = 0; i < r.times; i++) {
            LOGOS_TRY(const auto notes, program_.add(copy_of(rule), r.place));
            (void)notes;
        }
        ours_.emplace(program_.last().rule, id);
    }
    return w;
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
        if (kind(r) == RelKind::state || kind(r) == RelKind::event) {
            LOGOS_TRY(is, seen(r, phase));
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
    k.place = file;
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
        if (kind(r) == RelKind::action) {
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
           && size_t(r) != NOW;
}

Expected<std::vector<Note>> Machine::add(ee::Rule rule, const std::string& file)
{
    if (is_fact(rule)) {
        LOGOS_TRY_VOID(fact(rule, file, 1));
        return std::vector<Note>{};
    }
    LOGOS_TRY(Kept k, look_at(rule, file));
    LOGOS_TRY(auto inner, translated(rule, k.phase));
    LOGOS_TRY(auto notes, program_.add(std::move(inner), file));
    const RuleChange change = program_.last();
    if (change.times > 1) {
        kept_.at(ours_.at(change.rule)).times = change.times;
        return notes;
    }
    const uint64_t id = ++last_;
    ours_.emplace(change.rule, id);
    Known& h = known_[k.head];
    h.filled_by.insert(id);
    for (const size_t r: k.reads) {
        known_[r].readers[k.phase]++;
        if (k.phase > 0 && (kind(r) == RelKind::state || kind(r) == RelKind::event)) {
            known_[r].read_later.insert(id);
            if (!k.tree) {
                k.tree = copy_of(rule);
            }
        }
    }
    for (const size_t r: k.rests_on) {
        known_[r].rested_on_by.insert(id);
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
    const bool wish = rule.head.change != 0;
    if (phase == phases_.size() || head == NOW || (wish && !known_[head].wishes.contains(phase))) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    if (rule.head.change == '-' && !known_[head].wishes.at(phase).out) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    LOGOS_TRY(auto inner, translated(rule, phase));
    LOGOS_TRY_VOID(program_.remove(std::move(inner), file));
    const RuleChange change = program_.last();
    const uint64_t id = ours_.at(change.rule);
    if (change.times > 0) {
        kept_.at(id).times = change.times;
        return {};
    }
    ours_.erase(change.rule);
    const Kept k = std::move(kept_.at(id));
    kept_.erase(id);
    known_[k.head].filled_by.erase(id);
    for (const size_t r: k.reads) {
        if (--known_[r].readers[k.phase] == 0) {
            known_[r].readers.erase(k.phase);
        }
        known_[r].read_later.erase(id);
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
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: a fact of a state, an event or a timer has constants only", file, e.loc.line,
                      e.loc.column);
}

Expected<void> Machine::fact(const ee::Rule& rule, const std::string& file, int weight)
{
    ee::Rule r = copy_of(rule);
    LOGOS_TRY_VOID(ee::check_rule(user_, r, file));
    Row row;
    for (const auto& a: r.head.args) {
        LOGOS_TRY(const Word w, constant(*a, file));
        row.push_back(w);
    }
    return change(size_t(r.head.rel_id), row, weight);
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
    if (relation == NOW || kind(relation) == RelKind::action) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "'{}' has no rows from outside", name(relation));
    }
    Known& k = known_[relation];
    const Row row(given.begin(), given.end());
    const bool on = weight > 0;
    switch (kind(relation)) {
        case RelKind::plain:
            if (!k.given) {
                LOGOS_TRY_VOID(may_last(relation, "given from outside,"));
                const bool was = momentary(relation);
                k.given = true;
                if (was) {
                    lasts({relation});
                }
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
            c.rows(*from, [&](auto row) { give(w.before, row, 1); });
        }
        else {
            c.changes(inner, [&](auto row, int64_t by) { give(w.before, row, by > 0 ? 1 : -1); });
        }
    }
    fresh_.clear();
    known_[NOW].pending = {{Row{flow::word_of_int(time)}, true}};
    while (!timers_.empty() && timers_.begin()->first <= time) {
        const auto [relation, row] = timers_.begin()->second;
        timers_.erase(timers_.begin());
        Known& k = known_[relation];
        k.pending[row] = false;
        give(k.base, row, 1);
        k.due.push_back(row);
    }
    for (size_t r = 0; r < known_.size(); r++) {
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
    for (size_t r = 0; r < known_.size(); r++) {
        Known& k = known_[r];
        if (k.wishes.empty()) {
            continue;
        }
        if (kind(r) == RelKind::state) {
            std::set<Row> changed = std::exchange(k.taken_back, {});
            const auto look = [&](size_t inner) { c.changes(inner, [&](auto row, int64_t) { changed.emplace(row.begin(), row.end()); }); };
            look(k.base);
            if (!k.versions.empty()) {
                look(k.versions.rbegin()->second);
            }
            for (const auto& [phase, wish]: k.wishes) {
                if (k.versions.empty() || phase > k.versions.rbegin()->first) {
                    look(wish.in);
                    look(*wish.out);
                }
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
    LOGOS_TRY_VOID(feed(time));
    LOGOS_TRY_VOID(program_.step());
    time_ = time;
    collect();
    ok_ = true;
    return {};
}

void Machine::rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const
{
    const Circuit& c = program_.circuit();
    const Known& k = known_[relation];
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
        default: c.rows(k.versions.empty() ? k.base : k.versions.rbegin()->second, fn);
    }
}

void Machine::actions(const std::function<void(size_t, std::span<const Word>)>& fn) const
{
    for (size_t r = 0; r < known_.size(); r++) {
        if (kind(r) == RelKind::action) {
            rows(r, [&](auto row) { fn(r, row); });
        }
    }
}

std::optional<int64_t> Machine::wake() const noexcept
{
    return timers_.empty() ? std::nullopt : std::optional(timers_.begin()->first);
}

bool Machine::waiting() const noexcept
{
    for (size_t r = 0; r < known_.size(); r++) {
        if (kind(r) != RelKind::timer && !known_[r].pending.empty()) {
            return true;
        }
    }
    return time_ && !timers_.empty() && timers_.begin()->first <= *time_;
}

}
