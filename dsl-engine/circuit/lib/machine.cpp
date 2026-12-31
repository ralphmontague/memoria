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

#include "machine_log.hpp"
#include "product.hpp"

#include <algorithm>
#include <bit>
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
constexpr std::string_view CIRCLE = ": the rule closes a circle through";
constexpr std::string_view HINT = "\n  If it is meant so, each relation on it is declared `circular`, and what the rules do not decide is in the gap";
constexpr const char* SEATS[] = {"self", "world", "unseen"};     // where a row is from: what a trace and a date say
constexpr size_t MOST_SIDES = 4;    // `may` and `gap` in a rule: each makes up to three of one

std::string place_at(const std::string& file, ee::Loc loc) { return std::format("{}:{}:{}", file, loc.line, loc.column); }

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

// `may r(..)` or `gap r(..)`.
bool is_side(const ee::Atom& a) noexcept { return a.change == 'm' || a.change == 'g'; }

// It has one that is not written out yet (by_sides).
bool sided(const ee::Rule& rule)
{
    return std::ranges::any_of(rule.body, [](const Literal& l) { return l.kind == LitKind::atom && is_side(l.atom); });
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

// What stands beside a relation with a key is that relation's: which one, and whether it is those that are beaten.
static std::pair<std::string, bool> key_of(const std::string& inner)
{
    const bool beaten = inner.starts_with("beaten ");
    const size_t from = beaten ? 7 : inner.starts_with("held ") ? 5 : std::string::npos;
    return {from == std::string::npos ? "" : inner.substr(from, inner.find(", round ") - from), beaten};
}

void Machine::answer()
{
    program_.circuit().set_holder([this](const auto& mark) { words(mark); });
    program_.set_names([this](size_t inner) -> std::string {
        if (const Form* const f = form_of_.get(inner)) {
            return (forms_.contains(*f) && forms_.at(*f).asked == inner ? "?" : "") + name(f->relation);
        }
        const Named* const n = named_.get(inner);
        if (n) {
            return std::string(ee::sign_text(n->change)) + told(n->relation);
        }
        const auto [of, beaten] = key_of(inner_name(inner));
        return of.empty() ? "" : beaten ? "may " + of : of;
    });
    // Of no use if one of them cannot be, or if each of them is.
    program_.set_advice([this](const std::vector<size_t>& circle) -> std::string {
        bool more = false;
        for (const size_t inner: circle) {
            const Named* const n = named_.get(inner);
            const std::string is = inner_name(inner), of = key_of(is).first;
            const int r = n ? int(n->relation) : user_.find_rel(of.empty() ? is : of);
            // A state is on a circle by `sys_over` alone, and what that leads to is no relation of the user's.
            if (r < 0 || on_demand(size_t(r))) {
                return "";
            }
            more = more || !circular(size_t(r));
        }
        return more ? std::string(HINT) : "";
    });
}

Machine::Machine(const Options& options): program_(options)
{
    program_.set_told(false);
    program_.circuit().trust(true);
    program_.circuit().revive(true);
    answer();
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
    own("sys_rule", {{"rule", number}, {"phase", symbol}, {"place", symbol}, {"text", symbol}, {"label", symbol}, {"name", symbol}}, RelKind::plain);
    if (const auto r = declare(p); !r) {
        panic("a machine's own relation: {}", r.error().message());
    }
    constexpr Sys SYS[] = {Sys::now, Sys::fired, Sys::changed, Sys::rounds, Sys::tail, Sys::unfinished, Sys::rules};
    for (size_t i = 0; i < std::size(SYS); i++) {
        known_.change(i).sys = SYS[i];
    }
}

Machine::Machine(std::shared_ptr<const MachineType> type): type_(std::move(type)), user_(ee::Program::on(type_->machine().user_)),
    program_(Program::on(type_->machine().program_))
{
    const Machine& b = type_->machine();
    const auto on = [](auto& mine, const auto& its) { mine = std::remove_cvref_t<decltype(its)>::on(its); };
    phases_ = b.phases_;
    on(known_, b.known_);
    on(has_, b.has_);
    on(watches_, b.watches_);
    on(unused_, b.unused_);
    on(kept_, b.kept_);
    on(files_, b.files_);
    on(file_ids_, b.file_ids_);
    on(ours_, b.ours_);
    on(asks_of_, b.asks_of_);
    on(suspects_, b.suspects_);
    on(products_, b.products_);
    on(special_, b.special_);
    on(wish_of_, b.wish_of_);
    on(named_, b.named_);
    on(user_of_, b.user_of_);
    cuts_ = b.cuts_;
    opens_ = b.opens_;
    on(forms_, b.forms_);
    on(spare_, b.spare_);
    on(form_of_, b.form_of_);
    looks_ = b.looks_;
    trace_ = b.trace_;
    suppose_ = b.suppose_;
    program_texts_ = b.program_texts_;
    row_budgets_ = b.row_budgets_;
    circular_ = b.circular_;
    reader_ = b.reader_;
    demands_ = b.demands_;
    last_ = b.last_;
    touched_ = b.touched_;
    coming_ = b.coming_;
    touched_since_ = b.touched_since_;
    answer();
}

Machine::~Machine() noexcept = default;

// A change of rules, or what makes one for a while. If a text could not be read, and what was done was not taken back, the machine is of no use.
struct Machine::Operation {
    explicit Operation(Machine& m): of(m) { of.operations_++; }
    ~Operation()
    {
        if (--of.operations_ == 0) {
            of.ok_ = of.ok_ && !of.unread_;
            of.unread_ = false;
            of.near_.clear();
        }
    }
    Operation(const Operation&) = delete;

    Machine& of;
};

Expected<void> Machine::freeze()
{
    if (!ok_ || type_ || time_ || fed_ || !marks_.empty() || !past_.empty() || !timers_.empty()) {
        return make_error(ErrorCode::CONFLICT, "{}", type_ ? "a type is made of a machine that is of none itself"
                                                     : fed_ ? "a type has rules, and no rows from outside: they are for its machines"
                                                            : "a type is made of a machine that has made no step");
    }
    // Its machines are on many threads: all that it has is in memory.
    for (const auto& [id, rule]: kept_) {
        if (!rule.bytes.size()) {
            LOGOS_TRY(const std::string is, bytes(id, rule));
            kept_.change(id).bytes = ee::Few<char, 8>(is);
        }
    }
    texts_ = {};
    log_.reset();
    limits_ = {};
    history_ = 0;
    program_.circuit().set_limits({});
    keep_journal();
    // What was given is there to stay.
    given_.clear();
    given_rows_.clear();
    said_.clear();
    ahead_.clear();
    // As the first step leaves it, for before it there is nothing to have been seen.
    std::vector<size_t> watched;
    for (const auto& [inner, w]: watches_) {
        watched.push_back(inner);
    }
    for (const size_t inner: watched) {
        Watch& w = watches_.change(inner);
        w = {.before = w.before, .came = w.came, .went = w.went, .begins_as = {}};
    }
    fresh_.clear();
    unfilled_.clear();
    gone_.clear();
    moved_.clear();
    removed_.clear();
    wished_.clear();
    diagnosis_.reset();
    ok_ = false;                                        // it makes no step
    return program_.freeze();
}

Expected<std::shared_ptr<const MachineType>> MachineType::make(std::unique_ptr<Machine> of)
{
    LOGOS_TRY_VOID(of->freeze());
    return std::shared_ptr<const MachineType>(new MachineType(std::move(of)));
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
    const bool orders = user_.find_rel(OVER) < 0 && std::ranges::any_of(more.rels, [](const auto& r) { return !r.key.empty(); });
    if (orders) {
        ee::RelDecl over;
        over.name = OVER;
        over.attrs = {{"above", ee::Kind::symbol, "symbol", ""}, {"below", ee::Kind::symbol, "symbol", ""}};
        over.input = over.output = true;
        rels.push_back(over);
        over.name = std::string("by ") + OVER;
        over.input = false;
        rels.push_back(std::move(over));
    }
    const bool traced = trace_.has_value();
    for (const auto& r: more.rels) {
        if (auto all = own ? std::vector<ee::RelDecl>() : ee::relations_with(r.name); !all.empty()) {
            if (user_.find_rel(all[0].name) < 0 && !std::ranges::contains(rels, all[0].name, &ee::RelDecl::name)) {
                std::ranges::move(all, std::back_inserter(rels));
            }
            continue;
        }
        if (!own && (r.name == "now" || r.name.starts_with("sys_"))) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", more.file_of(r.loc), r.loc.line, r.loc.column,
                              r.name == "now" ? "'now' is the step's time, which every program has"
                                              : std::format("'{}': names that begin with 'sys_' are the machine's own", r.name));
        }
        rels.push_back(r);
        if (r.circular) {
            LOGOS_TRY_VOID(may_be_circular(r, more.file_of(r.loc)));
        }
        if (r.best) {
            LOGOS_TRY_VOID(may_keep_best(r, more.file_of(r.loc)));
        }
        if (!r.key.empty()) {
            LOGOS_TRY_VOID(may_have_key(r, more.file_of(r.loc)));
            ee::RelDecl by = r;
            by.name = "by " + r.name;
            by.attrs.insert(by.attrs.begin(), {"rule", ee::Kind::symbol, "symbol", ""});
            by.key.clear();
            by.output = true;
            rels.push_back(std::move(by));
        }
        if (!own && (r.is == RelKind::event || r.is == RelKind::timer)) {
            rels.push_back(r);
            rels.back().name = "sys_unanswered_" + r.name;
            rels.back().is = RelKind::event;
        }
        if (r.open && r.is != RelKind::state) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' is {}: only a state can be open", more.file_of(r.loc), r.loc.line, r.loc.column, r.name,
                              word_for(r.is));
        }
        if (r.open) {
            // What is known not to be so, and what may be.
            for (const char* const word: {"not ", "may "}) {
                rels.push_back(r);
                rels.back().name = word + r.name;
                rels.back().open = false;
                rels.back().dated = false;
            }
            rels.back().is = RelKind::plain;
            rels.back().input = false;
            rels.back().output = true;
        }
    }
    // A type may be declared again as it was: a text that is read by itself has to.
    const auto again = [&](const std::string& name, bool alike, auto& of) -> Expected<void> {
        if (!user_.records.contains(name) && !user_.adts.contains(name) && !user_.types.contains(name)) {
            return {};
        }
        if (!alike) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: type '{}' is declared already, and otherwise", more.file, name.starts_with("$") ? name.substr(1) : name);
        }
        of.erase(name);
        return {};
    };
    const auto same = [](const ee::Attr& a, const ee::Attr& b) {
        return a.name == b.name && a.kind == b.kind && a.record == b.record && a.domain == b.domain;
    };
    for (const auto& [name, fields]: more.records) {
        const auto* const was = user_.records.get(name);
        LOGOS_TRY_VOID(again(name, was && std::ranges::equal(*was, fields, same), inner.records));
    }
    for (const auto& [name, branches]: more.adts) {
        const auto* const was = user_.adts.get(name);
        for (const auto& b: branches) {
            if (!was && user_.records.contains("$" + b)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}: branch '{}' of the type '{}' is another type's already", more.file, b, name);
            }
        }
        LOGOS_TRY_VOID(again(name, was && *was == branches, inner.adts));
    }
    for (const auto& [name, is]: more.types) {
        const auto* const was = user_.types.get(name);
        LOGOS_TRY_VOID(again(name, was && same(*was, is), inner.types));
    }
    // The same definition once more is none.
    for (const auto& [name, c]: more.components) {
        if (const auto* const was = user_.components.get(name); was && was->text != c.text) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: component '{}' is defined already, and otherwise ({})", place_at(c.file, c.loc), name,
                              place_at(was->file, was->loc));
        }
    }
    for (const auto& [name, text]: more.uses) {
        if (const auto* const was = user_.uses.get(name); was && *was != text) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: the library's text '{}' is in use already, and is another one", more.file, name);
        }
    }
    for (const auto& r: more.rels) {
        if (r.demand && (r.is != RelKind::plain || r.input)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' is {}: only a relation that rules derive is on demand", more.file_of(r.loc),
                              r.loc.line, r.loc.column, r.name, r.is == RelKind::plain ? "an input" : word_for(r.is));
        }
        if (r.demand && !demands_) {
            demands_ = true;
        }
    }
    inner.rels = {};
    inner.by_name.clear();
    for (ee::RelDecl r: rels) {
        if (r.is == RelKind::timer && (r.attrs.empty() || r.attrs[0].kind != ee::Kind::number || !r.attrs[0].record.empty())) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: the first attribute of the timer '{}' is its time, a number", more.file_of(r.loc),
                              r.loc.line, r.loc.column, r.name);
        }
        r.input = r.input || (r.is != RelKind::plain && r.is != RelKind::action);
        r.output = r.output || r.is == RelKind::action;
        r.is = RelKind::plain;
        r.open = false;
        r.key.clear();
        inner.rels.push_back(std::move(r));
    }
    for (const auto& b: more.budgets) {
        const auto fresh = std::ranges::find(rels, b.rel, &ee::RelDecl::name);
        const int there = user_.find_rel(b.rel);
        const ee::RelDecl* const r = fresh != rels.end() ? &*fresh : there >= 0 ? &user_.rels[size_t(there)] : nullptr;
        if (const std::string no = no_budget(b.rel, r), why = no.empty() ? no_levels(*r, int64_t(b.levels)) : no; !why.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", more.file_of(b.loc), b.loc.line, b.loc.column, why);
        }
    }
    LOGOS_TRY_VOID(program_.declare(inner));
    for (const auto& r: inner.rels) {
        program_.circuit().set_key(size_t(program_.declared().find_rel(r.name)), r.name);
    }
    for (const auto& [name, fields]: more.records) {
        user_.records.emplace(name, fields);
    }
    for (const auto& [name, branches]: more.adts) {
        user_.adts.emplace(name, branches);
    }
    for (const auto& [name, is]: more.types) {
        user_.types.emplace(name, is);
    }
    for (const auto& [name, c]: more.components) {
        user_.components.emplace(name, c);
    }
    for (const auto& [name, text]: more.uses) {
        user_.uses.emplace(name, text);
    }
    for (const auto& r: rels) {
        Known k;
        k.base = size_t(program_.declared().find_rel(r.name));
        k.given = r.is == RelKind::plain && r.input;
        k.rests = r.demand;
        named_.emplace(k.base, Named{known_.size(), 0});
        if (r.is == RelKind::plain) {
            user_of_.emplace(k.base, known_.size());
        }
        if (!own && r.name.starts_with("sys_unanswered_")) {
            k.sys = Sys::unanswered;
            k.of = known_.size() - 1;
        }
        else if (r.is != RelKind::plain) {
            special_.push_back(known_.size());
        }
        if (r.open && !opens_) {
            opens_ = true;
        }
        if (r.name == TRACE || r.name == SUPPOSE || r.name == TEXTS || r.name == BUDGETS) {
            (r.name == TRACE ? trace_ : r.name == SUPPOSE ? suppose_ : r.name == TEXTS ? program_texts_ : row_budgets_) = known_.size();
        }
        else if (std::ranges::contains(TOLD, r.name)) {
            k.sys = Sys::told;
        }
        else if (ee::is_dates(r.name)) {
            k.sys = Sys::dates;
        }
        user_.add_rel(r);
        known_.push_back(std::move(k));
        has_.emplace_back();
        if (r.is == RelKind::timer) {
            LOGOS_TRY(known_.change_last().waits, hidden(r.name + " waiting", r.attrs));
        }
    }
    if (orders) {
        const auto attrs = user_.rels[size_t(user_.find_rel(OVER))].attrs;
        for (const char* const n: {EVERY_OVER, ABOVE}) {
            LOGOS_TRY(const size_t made, hidden(n, attrs));
            (void)made;
        }
        LOGOS_TRY_VOID(over_rules(1));
    }
    for (const auto& r: more.rels) {
        if (r.circular) {
            LOGOS_TRY_VOID(make_circular(size_t(user_.find_rel(r.name))));
        }
        if (!r.key.empty()) {
            LOGOS_TRY_VOID(make_key(size_t(user_.find_rel(r.name))));
        }
    }
    for (size_t r = 0; trace_ && !traced && r < known_.size(); r++) {
        // Whose the rows are that there are already nobody can say.
        if (kind(r) != RelKind::plain && kind(r) != RelKind::action && known_[r].sys == Sys::none &&
            (!has_[r].pending.empty() || program_.circuit().size(known_[r].base) > 0)) {
            Known& k = known_.change(r);
            k.outside = true;
            k.written = time_.has_value();
        }
    }
    for (const auto& b: more.budgets) {
        const auto relation = size_t(user_.find_rel(b.rel));
        known_.change(relation).budget = b.levels;
        LOGOS_TRY_VOID(set_levels(relation, false));
    }
    if (!more.budgets.empty() || row_budgets_) {
        LOGOS_TRY_VOID(guard());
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
    if (log_ && !taking_back_) {
        log_->declared(more);                       // whoever did it: it stays, though the step, or what was supposed, is taken back
    }
    return {};
}

Expected<size_t> Machine::hidden(const std::string& name, const std::vector<ee::Attr>& attrs, size_t stage)
{
    if (const auto was = unused_.extract(name)) {
        program_.circuit().set_stage(*was, stage);
        return *was;
    }
    ee::Program p;
    ee::RelDecl d;
    d.name = name;
    d.attrs = attrs;
    d.input = d.output = true;          // no notes about it
    p.rels.push_back(std::move(d));
    LOGOS_TRY_VOID(program_.declare(p));
    const auto id = size_t(program_.declared().find_rel(name));
    program_.circuit().set_key(id, name);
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
        return into().remove(std::move(r), "");
    }
    LOGOS_TRY(const auto notes, into().add(std::move(r), ""));
    (void)notes;
    return {};
}

// The relation a phase reads a state or an event in: with the wishes of the phases before it.
Expected<size_t> Machine::seen(size_t relation, size_t phase)
{
    const auto& wishes = known_[relation].wishes;
    size_t is = known_[relation].base;
    if (kind(relation) == RelKind::timer) {
        return is;                          // one that a phase sets comes when it is due
    }
    for (const auto& [q, wish]: wishes) {
        if (q >= phase) {
            break;
        }
        const auto& versions = known_[relation].versions;
        if (const auto it = versions.find(q); it != versions.end()) {
            is = it->second;
        }
        else {
            LOGOS_TRY(const size_t v, hidden(name(relation) + in_phase("after", q), user_.rels[relation].attrs, q));
            LOGOS_TRY_VOID(own_rule(v, {{wish.in, true}}, 1));
            LOGOS_TRY_VOID(wish.out ? own_rule(v, {{is, true}, {*wish.out, false}}, 1) : own_rule(v, {{is, true}}, 1));
            fresh_.emplace(v, std::pair{is, wish});
            named_.emplace(v, Named{relation, 0});
            known_.change(relation).versions.emplace(q, v);
            is = v;
        }
    }
    return is;
}

Expected<Machine::Watch> Machine::watched(size_t inner)
{
    if (const Watch* const there = watches_.get(inner)) {
        return *there;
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
    if (const Named* const it = named_.get(inner)) {
        const size_t of = it->relation;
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

// The rules of later phases than this that read a state or an event.
std::vector<uint64_t> Machine::read_after(const Known& k, size_t phase) const
{
    std::vector<uint64_t> later;
    std::ranges::copy_if(k.read_later, std::back_inserter(later), [&](uint64_t id) { return kept_.at(id).phase > phase; });
    return later;
}

// The first wish of a phase for a state or an event makes a version of it, if later phases read
// it: their rules are taken out and come again to read that.
Expected<Machine::Wish> Machine::wished(size_t relation, size_t phase)
{
    const auto s = pair_of(relation);
    if (!s || known_[relation].wishes.contains(phase)) {
        return wished_alone(relation, phase);
    }
    for (const size_t r: {*s, *s + 1}) {
        LOGOS_TRY(const Wish w, wished_alone(r, phase));
        (void)w;
    }
    LOGOS_TRY_VOID(wish_rules(*s, phase, 1));
    return known_[relation].wishes.at(phase);
}

// What is wished of an open state and of what is known not to be so: the later word takes the place of the earlier. In is stronger than out, so
// what one phase says both ways is in both.
Expected<void> Machine::wish_rules(size_t state, size_t phase, int weight)
{
    const Wish is = known_[state].wishes.at(phase), is_not = known_[state + 1].wishes.at(phase);
    LOGOS_TRY_VOID(own_rule(*is_not.out, {{is.in, true}}, weight));
    LOGOS_TRY_VOID(own_rule(*is.out, {{is_not.in, true}}, weight));
    return own_rule(*is_not.out, {{*is.out, true}}, weight);
}

Expected<Machine::Wish> Machine::wished_alone(size_t relation, size_t phase)
{
    if (const auto it = known_[relation].wishes.find(phase); it != known_[relation].wishes.end()) {
        return it->second;
    }
    Known& k = known_.change(relation);
    const std::vector<uint64_t> later = read_after(k, phase);
    LOGOS_TRY_VOID(ready(later));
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
    if (cuts_) {
        program_.circuit().set_decided(w.in);
        if (w.out) {
            program_.circuit().set_decided(*w.out);
        }
    }
    for (const uint64_t id: later) {
        LOGOS_TRY_VOID(put(id, -1));
    }
    // What sys_unanswered says of an event in a phase speaks of the version that the phase before it saw.
    std::vector<size_t> asked;
    if (const Known* const asks = unanswered_of(relation)) {
        for (const auto& [q, inner]: asks->sights) {
            if (q - 1 > phase) {
                LOGOS_TRY_VOID(unanswered(relation, q, -1));
                asked.push_back(q);
            }
        }
    }
    const auto state = pair_of(relation);
    LOGOS_TRY_VOID(later_sides(state, phase, -1));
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
    wished_.emplace_back(relation, phase);
    if (next != k.versions.end()) {
        LOGOS_TRY_VOID(next_reads(1));
    }
    for (const uint64_t id: later) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    for (const size_t q: asked) {
        LOGOS_TRY_VOID(unanswered(relation, q, 1));
    }
    LOGOS_TRY_VOID(later_sides(state, phase, 1));
    return w;
}

// As if a phase had never wished anything of the relation: the rule that was the first to is taken back, and none came after it.
Expected<void> Machine::unwished(size_t relation, size_t phase)
{
    if (const auto s = pair_of(relation); s && known_[*s].wishes.contains(phase) && known_[*s + 1].wishes.contains(phase)) {
        LOGOS_TRY_VOID(wish_rules(*s, phase, -1));
    }
    return unwished_alone(relation, phase);
}

Expected<void> Machine::unwished_alone(size_t relation, size_t phase)
{
    Known& k = known_.change(relation);
    const Wish w = k.wishes.at(phase);
    const auto unused = [&](size_t inner) {
        named_.erase(inner);
        wish_of_.erase(inner);
        unused_.emplace(inner_name(inner), inner);
    };
    const auto at = k.versions.find(phase);
    if (at != k.versions.end()) {
        const size_t v = at->second;
        const std::vector<uint64_t> later = read_after(k, phase);
        LOGOS_TRY_VOID(ready(later));
        for (const uint64_t id: later) {
            LOGOS_TRY_VOID(put(id, -1));
        }
        std::vector<size_t> asked;
        if (const Known* const asks = unanswered_of(relation)) {
            for (const auto& [q, inner]: asks->sights) {
                if (q - 1 > phase) {
                    LOGOS_TRY_VOID(unanswered(relation, q, -1));
                    asked.push_back(q);
                }
            }
        }
        const auto state = pair_of(relation);
        LOGOS_TRY_VOID(later_sides(state, phase, -1));
        LOGOS_TRY(const size_t is, seen(relation, phase));
        const auto next = std::next(at);
        const auto next_reads = [&](size_t from, int weight) -> Expected<void> {
            const auto& out = k.wishes.at(next->first).out;
            return out ? own_rule(next->second, {{from, true}, {*out, false}}, weight) : own_rule(next->second, {{from, true}}, weight);
        };
        if (next != k.versions.end()) {
            LOGOS_TRY_VOID(next_reads(is, 1));
            LOGOS_TRY_VOID(next_reads(v, -1));
        }
        if (const auto watch = watches_.extract(v)) {
            const Watch& of = *watch;
            LOGOS_TRY_VOID(own_rule(of.came, {{v, true}, {of.before, false}}, -1));
            LOGOS_TRY_VOID(own_rule(of.went, {{of.before, true}, {v, false}}, -1));
            for (const size_t inner: {of.before, of.came, of.went}) {
                unused(inner);
            }
        }
        LOGOS_TRY_VOID(own_rule(v, {{w.in, true}}, -1));
        LOGOS_TRY_VOID(w.out ? own_rule(v, {{is, true}, {*w.out, false}}, -1) : own_rule(v, {{is, true}}, -1));
        if (const auto was = fresh_.extract(v)) {
            for (auto& [other, from]: fresh_) {
                from.first = from.first == v ? was.mapped().first : from.first;
            }
        }
        unused(v);
        k.versions.erase(at);
        k.wishes.erase(phase);
        for (const uint64_t id: later) {
            LOGOS_TRY_VOID(put(id, 1));
        }
        for (const size_t q: asked) {
            LOGOS_TRY_VOID(unanswered(relation, q, 1));
        }
        LOGOS_TRY_VOID(later_sides(state, phase, 1));
    }
    else {
        k.wishes.erase(phase);
    }
    unused(w.in);
    if (w.out) {
        unused(*w.out);
    }
    return {};
}

Expected<void> Machine::unwished(const Wishes& wishes)
{
    for (const auto& [relation, phase]: wishes | std::views::reverse) {
        LOGOS_TRY_VOID(unwished(relation, phase));
    }
    return {};
}

Expected<void> Machine::put(uint64_t id, int weight)
{
    LOGOS_TRY(const ee::Rule rule, read(id, kept_.at(id)));
    stir(id);
    if (kept_.at(id).loc.line != rule.loc.line) {
        kept_.change(id).loc = rule.loc;        // it came from an image
    }
    const Kept& k = kept_.at(id);
    const size_t phase = k.phase;
    const std::string file = files_[k.file];
    First first;
    for (uint64_t i = 0; i < k.times; i++) {
        LOGOS_TRY_VOID(enter(rule, phase, file, id, weight, {}, first, nullptr, true));
    }
    return answers(rule, phase, file, {}, weight);
}

// ---- Relations on demand (docs/datalog-why-design.md, 6)

bool Machine::rewritten(const ee::Rule& rule) const
{
    if (!demands_) {
        return false;
    }
    bool is = false;
    const auto look = [&](const std::string& rel) {
        const int r = user_.find_rel(rel);
        is |= r >= 0 && on_demand(size_t(r));
    };
    look(rule.head.rel);
    const auto see = [&](const ee::Atom& a, bool) { look(a.rel); };
    atoms(rule.body, true, see);
    for (const auto& a: rule.head.args) {
        atoms(*a, see);
    }
    return is;
}

Expected<Machine::FormAt> Machine::form(const Form& f)
{
    if (const FormAt* const there = forms_.get(f)) {
        return *there;
    }
    if (finding_) {
        return make_error(ErrorCode::NOT_FOUND, "there is no such rule");
    }
    FormAt at{};
    if (const auto spare = spare_.extract(f)) {
        at = *spare;
    }
    else {
        const auto attrs = user_.rels[f.relation].attrs;
        std::vector<ee::Attr> known;
        std::string is = name(f.relation) + "[";
        for (size_t c = 0; c < attrs.size() && c < 64; c++) {
            if (f.known >> c & 1) {
                is += (known.empty() ? "" : ", ") + attrs[c].name;
                known.push_back(attrs[c]);
            }
        }
        is += "]" + in_phase("asked in", f.stage);
        LOGOS_TRY(at.rows, hidden(is, attrs, f.stage));
        LOGOS_TRY(at.asked, hidden("?" + is, known, f.stage));
        named_.emplace(at.rows, Named{f.relation, 0});
        form_of_.emplace(at.rows, f);
        form_of_.emplace(at.asked, f);
    }
    forms_.emplace(f, at);
    made_.push_back(f);
    return at;
}

Expected<OnDemand> Machine::in_form(const ee::Rule& rule, size_t phase, const std::optional<Form>& f)
{
    const auto of = [&](const ee::Atom& a) { return user_.find_rel(a.rel); };
    Demand d;
    d.relation = [&](const ee::Atom& a) { return of(a) >= 0 && on_demand(size_t(of(a))) ? std::optional(size_t(of(a))) : std::nullopt; };
    d.binds = [&](const ee::Atom& a) {
        const int r = of(a);
        // Of an open state what it may be has rules of its own.
        return r < 0 || (!known_[size_t(r)].denies && !(open(size_t(r)) && (!a.change || a.change == '^' || is_side(a)) && known_[size_t(r) + 2].denies));
    };
    d.form = [&](const Form& f) -> Expected<FormNames> {
        LOGOS_TRY(const FormAt at, form(f));
        return FormNames{inner_name(at.rows), inner_name(at.asked)};
    };
    return circuit::on_demand(rule, f ? f->stage : phase, f, d);
}

// The circuit gave other numbers to rules that are there.
void Machine::renumber()
{
    for (Machine* const m: {this, into_}) {
        for (auto* const of: {m ? &m->ours_ : nullptr, m ? &m->asks_of_ : nullptr}) {
            std::vector<std::pair<uint64_t, uint64_t>> moved;
            for (const auto& [from, to]: of ? std::span(into().renumbered()) : std::span<const std::pair<uint64_t, uint64_t>>{}) {
                if (const auto n = of->extract(from)) {
                    moved.emplace_back(to, *n);
                }
            }
            for (const auto& [to, n]: moved) {
                of->emplace(to, n);
            }
        }
    }
}

// The rule in or out of the circuit, in all its forms or in one; those without rules yet get theirs from fill_forms().
Expected<void> Machine::enter(const ee::Rule& rule, size_t phase, const std::string& file, uint64_t id, int weight, const std::optional<Form>& only,
                              First& first, std::vector<Entered>* in, bool moves)
{
    const auto one = [&](ee::Rule is, bool asks) -> Expected<void> {
        auto& numbers = asks ? asks_of_ : ours_;
        if (weight < 0) {
            LOGOS_TRY_VOID(into().remove(std::move(is), file));
            const RuleChange c = into().last();
            const std::optional<uint64_t> at = numbers.contains(c.rule) ? std::optional(numbers.at(c.rule)) : std::nullopt;
            if (!asks && !first.change) {
                first.change = c;
                first.id = at.value_or(0);
            }
            if (c.times == 0 && at) {
                if (!asks && !moves) {
                    removed_.push_back(c.rule);
                }
                if (moves && !asks) {
                    gone_.emplace(c.rule, *at);
                    moved_.insert(*at);
                }
                numbers.erase(c.rule);
                if (into_) {
                    (asks ? into_->asks_of_ : into_->ours_).erase(c.rule);
                }
            }
            renumber();
            return {};
        }
        // A rule that somebody gives is a new one, though the same went before the step.
        const bool fresh = !asks && id == coming_ && !taking_back_;
        into().circuit().revive(!fresh);
        auto added = into().add(in ? copy_of(is) : std::move(is), file);
        into().circuit().revive(true);
        LOGOS_TRY(auto notes, std::move(added));
        renumber();
        if (in) {
            in->push_back({std::move(is), file, fresh});
        }
        const RuleChange c = into().last();
        numbers.emplace(c.rule, id);
        if (!asks && !first.change) {
            first = {c, std::move(notes), id};
        }
        return {};
    };
    if (sided(rule)) {
        for (const auto& r: by_sides(rule)) {
            LOGOS_TRY_VOID(enter(r, phase, file, id, weight, only, first, in, moves));
        }
        return {};
    }
    const bool acting = acts(rule);
    const size_t head = size_t(user_.find_rel(rule.head.rel));
    // Once, or for each side, and of a circular relation for each round.
    const auto each_side = [&](const ee::Rule& of) -> Expected<void> {
        LOGOS_TRY(auto main, translated(of, phase, acting));
        LOGOS_TRY_VOID(one(std::move(main), false));
        if (acting || !known_[head].may) {
            return {};
        }
        LOGOS_TRY(auto may, translated(of, phase, false, true));
        return one(std::move(may), true);
    };
    const auto each = [&](const ee::Rule& of) -> Expected<void> {
        if (!circular(head)) {
            return each_side(of);
        }
        const size_t last = known_[head].rounds.size() + 1;
        for (size_t at = 1; at <= last; at++) {
            for (const bool may: {true, false}) {
                round_ = Round{*known_[head].circle, at, may};
                auto is = translated(of, phase, false, may);
                round_.reset();
                if (!is) {
                    return std::unexpected(std::move(is.error()));
                }
                LOGOS_TRY_VOID(one(std::move(*is), may || at < last));
            }
        }
        return {};
    };
    if (!rewritten(rule)) {
        return each(rule);
    }
    std::vector<std::optional<Form>> forms;
    if (only || !on_demand(head)) {
        forms.push_back(only);
    }
    else {
        for (auto it = forms_.lower_bound(Form{head, 0, 0}); it != forms_.end() && it->first.relation == head; ++it) {
            // Of a relation that was derived in an earlier phase once there are forms that nobody can ask in any more.
            if (it->first.stage >= phase && std::ranges::find(made_, it->first) == made_.end()) {
                forms.push_back(it->first);
            }
        }
    }
    for (const auto& f: forms) {
        const bool finding = std::exchange(finding_, weight < 0);
        auto is = in_form(rule, phase, f);
        finding_ = finding;
        if (!is) {
            return std::unexpected(std::move(is.error()));
        }
        // It reads nothing that has two sides, and what it gives is on both.
        LOGOS_TRY_VOID(each(is->rule));
        for (const auto& a: is->asks) {
            LOGOS_TRY(auto asks, translated(a, phase, false));
            LOGOS_TRY_VOID(one(std::move(asks), true));
        }
    }
    return {};
}

// The rules of the forms just made, and of those that these make in turn. `coming`: a rule that is not among those kept yet.
Expected<void> Machine::fill_forms(const ee::Rule* coming, const Kept* as, uint64_t id, First& first, std::vector<Entered>& in)
{
    for (size_t i = 0; i < made_.size(); i++) {
        const Form f = made_[i];
        for (const uint64_t of: known_[f.relation].filled_by) {
            const Kept& k = kept_.at(of);
            LOGOS_TRY(const ee::Rule rule, read(of, k));
            First other;
            stir(of);
            for (uint64_t n = 0; n < k.times; n++) {
                LOGOS_TRY_VOID(enter(rule, k.phase, files_[k.file], of, 1, f, other, &in));
            }
        }
        if (coming && as->head == f.relation) {
            LOGOS_TRY_VOID(enter(*coming, as->phase, files_[as->file], id, 1, f, first, &in));
        }
    }
    return {};
}

Expected<void> Machine::take_out(std::vector<Entered>& in)
{
    for (auto& e: in | std::views::reverse) {
        LOGOS_TRY_VOID(program_.remove(std::move(e.rule), e.file));
        if (const RuleChange c = program_.last(); c.times == 0) {
            ours_.erase(c.rule);
            asks_of_.erase(c.rule);
            if (e.fresh) {
                program_.circuit().never(c.rule);
            }
        }
    }
    in.clear();
    return {};
}

// What the marks of relations would be with this rule: those that differ.
Machine::Marks Machine::marks_with(const Kept& rule)
{
    std::map<size_t, std::pair<bool, bool>> now;
    const auto marks = [&](size_t r) {
        const auto it = now.find(r);
        return it == now.end() ? std::pair{known_[r].rests, known_[r].denies} : it->second;
    };
    std::vector<const Kept*> todo{&rule};
    while (!todo.empty()) {
        const Kept& k = *todo.back();
        todo.pop_back();
        if (kind(k.head) != RelKind::plain) {
            continue;
        }
        const auto was = marks(k.head);
        auto is = was;
        for (const auto& r: k.reads) {
            is.first |= marks(r.relation).first;
            is.second |= marks(r.relation).second || (r.aside && marks(r.relation).first);
        }
        if (is == was) {
            continue;
        }
        now[k.head] = is;
        for (const uint64_t id: known_[k.head].read_by) {
            todo.push_back(&kept_.at(id));
        }
        if (rule.has(k.head)) {
            todo.push_back(&rule);
        }
    }
    Marks out;
    for (const auto& [r, m]: now) {
        out.emplace_back(r, m.first, m.second);
    }
    return out;
}

// And now that a rule of `head` is gone. Those above it that have marks begin without.
Machine::Marks Machine::marks_without(size_t head)
{
    std::map<size_t, std::pair<bool, bool>> now;
    std::vector<size_t> open{head};
    while (!open.empty()) {
        const size_t r = open.back();
        open.pop_back();
        if (kind(r) != RelKind::plain || !(known_[r].rests || known_[r].denies) || !now.emplace(r, std::pair{on_demand(r), false}).second) {
            continue;
        }
        for (const uint64_t id: known_[r].read_by) {
            open.push_back(kept_.at(id).head);
        }
    }
    const auto marks = [&](size_t r) {
        const auto it = now.find(r);
        return it == now.end() ? std::pair{known_[r].rests, known_[r].denies} : it->second;
    };
    for (const auto& [r, m]: now) {
        open.push_back(r);
    }
    while (!open.empty()) {
        const size_t r = open.back();
        open.pop_back();
        auto is = now.at(r);
        for (auto it = known_[r].filled_by.begin(); it != known_[r].filled_by.end() && !(is.first && is.second); ++it) {
            const Kept& k = kept_.at(*it);
            for (const auto& x: k.reads) {
                is.first |= marks(x.relation).first;
                is.second |= marks(x.relation).second || (x.aside && marks(x.relation).first);
            }
        }
        if (is == now.at(r)) {
            continue;
        }
        now.at(r) = is;
        for (const uint64_t id: known_[r].read_by) {
            if (now.contains(kept_.at(id).head)) {
                open.push_back(kept_.at(id).head);
            }
        }
    }
    Marks out;
    for (const auto& [r, m]: now) {
        if (m != std::pair{known_[r].rests, known_[r].denies}) {
            out.emplace_back(r, m.first, m.second);
        }
    }
    return out;
}

// The rules that ask by what one of the relations binds, whose marks will be others.
std::vector<uint64_t> Machine::turned_by(const Marks& marks) const
{
    std::set<uint64_t> again;
    for (const auto& [r, rests, denies]: marks) {
        if (denies == known_[r].denies) {
            continue;
        }
        for (const uint64_t id: known_[r].read_by) {
            const Kept& k = kept_.at(id);
            if (on_demand(k.head) || std::ranges::any_of(k.reads, [&](const Kept::Read& x) { return on_demand(x.relation); })) {
                again.insert(id);
            }
        }
    }
    return {again.begin(), again.end()};
}

// The marks are these, and `marks` what they were. Those rules are written anew.
Expected<void> Machine::turn_to(Marks& marks)
{
    const auto again = turned_by(marks);
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, -1));
    }
    for (auto& [r, rests, denies]: marks) {
        Known& k = known_.change(r);
        std::swap(rests, k.rests);
        std::swap(denies, k.denies);
    }
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    return {};
}

// Forms made for something that is refused.
void Machine::unmake()
{
    for (const Form& f: std::exchange(made_, {})) {
        spare_.emplace(f, forms_.at(f));
        forms_.erase(f);
    }
}

// ---- What the phases did

Expected<void> Machine::answers(const ee::Rule& rule, size_t phase, const std::string& file, std::optional<size_t> only, int weight)
{
    if (sided(rule)) {
        std::vector<ee::Rule> copies = by_sides(rule);
        for (size_t i = 0; i < copies.size(); i++) {
            if (auto st = answers(copies[i], phase, file, only, weight); !st) {
                while (weight > 0 && i-- > 0) {
                    LOGOS_TRY_VOID(answers(copies[i], phase, file, only, -1));
                }
                return st;
            }
        }
        return {};
    }
    std::vector<ee::Rule> done;
    if (on_demand(size_t(user_.find_rel(rule.head.rel)))) {
        return {};                              // a question takes no event
    }
    const bool acting = acts(rule);             // one that a cut keeps back has not matched
    std::optional<ee::Rule> written;            // with the forms it reads, once it is wanted
    for (size_t i = 0; i < rule.body.size(); i++) {
        if (rule.body[i].kind != LitKind::atom || user_.find_rel(rule.body[i].atom.rel) < 0) {
            continue;                           // the last: what by_sides() put there
        }
        const auto r = size_t(user_.find_rel(rule.body[i].atom.rel));
        const auto to = known_[r].answered.find(phase);
        if (to == known_[r].answered.end() || (only && *only != r)) {
            continue;
        }
        if (!written) {
            written = copy_of(rule);
            if (rewritten(rule)) {
                LOGOS_TRY(auto in, in_form(rule, phase, {}));
                written = std::move(in.rule);
            }
        }
        ee::Rule a = copy_of(*written);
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
        LOGOS_TRY(a, translated(a, phase, acting));
        a.head.rel = inner_name(to->second);
        if (weight < 0) {
            LOGOS_TRY_VOID(into().remove(std::move(a), file));
            continue;
        }
        if (auto st = into().add(copy_of(a), file); !st) {
            for (const auto& d: done) {
                LOGOS_TRY_VOID(into().remove(copy_of(d), file));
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
    known_.change(relation).sights.emplace(phase, inner);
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
        known_.change(event).answered.emplace(p, a);
        for (const uint64_t id: known_[event].matched_by) {
            const Kept& k = kept_.at(id);
            if (k.phase == p) {
                stir(id);
                LOGOS_TRY(const ee::Rule rule, read(id, k));
                LOGOS_TRY_VOID(answers(rule, p, files_[k.file], event, 1));
            }
        }
    }
    LOGOS_TRY_VOID(unanswered(event, phase, 1));
    unfilled_.insert(inner);
    return inner;
}

Expected<Machine::Row> Machine::described(uint64_t id, const Kept& rule)
{
    LOGOS_TRY(auto is, read(id, rule));
    const Word label = symbols().intern(keyed_by(rule.head) ? is.head.args[0]->text : "");
    return Row{flow::word_of_int(int64_t(id)), symbols().intern(phases_[rule.phase]), symbols().intern(place(rule)),
               symbols().intern(text(std::move(is))), label, symbols().intern(ee::text_in(file_of(rule)))};
}

Expected<void> Machine::show(size_t relation, size_t to, size_t of)
{
    Circuit& c = program_.circuit();
    Holds& h = held(relation);
    auto& there = h.shown[{to, of}];
    static const std::vector<Row> NONE;
    const auto& now = of < h.latest.size() ? h.latest[of] : NONE;
    if (there == now) {
        return {};
    }
    const size_t inner = known_[relation].sights.at(to);
    for (const Row& row: there) {
        LOGOS_TRY_VOID(c.change(inner, row, -1));
    }
    for (const Row& row: now) {
        LOGOS_TRY_VOID(c.change(inner, row, 1));
    }
    if (before_) {
        before_->shown.emplace_back(relation, std::pair{to, of}, std::move(there));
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
        const uint64_t* const is = ours_.get(rule);
        const auto was = gone_.find(rule);
        if (!is && (was == gone_.end() || !kept_.contains(was->second))) {
            return;                                     // one of the machine's own, or taken away
        }
        const uint64_t id = is ? *is : was->second;
        // What a rule has in one form and loses in another it has: whether it has moved or not.
        if (moved_.contains(id) || on_demand(kept_.at(id).head)) {
            moved[{id, Row(row.begin(), row.end())}] += by;
        }
        else {
            count(rules[id], by);
        }
    };
    w.went_round = [&](size_t relation, uint64_t n) {
        if (const size_t* const u = user_of_.get(relation)) {
            rounds.push_back({of, symbols().intern(name(*u)), number(int64_t(n))});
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
        if (const size_t* const u = user_of_.get(inner)) {
            return known_[*u].phase == phase && !beside(*u) ? name(*u) : "";
        }
        if (const Form* const f = form_of_.get(inner)) {
            return f->stage == phase && forms_.contains(*f) && forms_.at(*f).rows == inner ? name(f->relation) : "";
        }
        if (const auto* const wish = wish_of_.get(inner); wish && wish->first == phase && !user_.rels[wish->second].hidden) {
            const Wish& in = known_[wish->second].wishes.at(phase);
            return (kind(wish->second) == RelKind::action ? "" : in.in == inner ? "+" : "-") + name(wish->second);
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
    std::set<size_t> gaps;                              // the groups that have something in the gap: without it one round more would change nothing
    for (const size_t r: circular_) {
        if (c.size(known_[r].base) != c.size(*known_[r].may)) {         // of one with a key its candidates: where none is open, a tie is for good
            gaps.insert(*known_[r].circle);
        }
    }
    for (const size_t r: circular_) {
        if (known_[r].phase == phase && gaps.contains(*known_[r].circle) && !(decided(r) && (!keyed_by(r) || decided(*keyed_by(r))))) {
            unfinished.push_back({of, symbols().intern(told(r)), symbols().intern("rounds")});
        }
    }
    std::map<std::string, Sums> by_name;                // a relation on demand has many
    c.changed([&](size_t inner) {
        const auto is = called(inner);
        if (is.empty()) {
            return;
        }
        c.changes(inner, [&](auto, int64_t by) { count(by_name[is], by); });
    });
    for (const auto& [is, n]: by_name) {
        if (n != Sums{}) {
            changed.push_back({of, symbols().intern(is), number(n.first), number(n.second)});
        }
    }

    for (size_t r = 0; r < OWN; r++) {
        const Known& k = known_[r];
        std::vector<Row>* rows = k.sys == Sys::fired ? &fired : k.sys == Sys::changed ? &changed : k.sys == Sys::rounds ? &rounds
                                 : k.sys == Sys::tail ? &tails : k.sys == Sys::unfinished ? &unfinished : nullptr;
        if (!rows || k.sights.empty()) {
            continue;
        }
        std::ranges::sort(*rows);
        const auto twice = std::ranges::unique(*rows);
        rows->erase(twice.begin(), twice.end());
        Holds& h = held(r);
        if (h.latest.size() <= phase) {
            h.latest.resize(phases_.size());
        }
        std::swap(h.latest[phase], *rows);
        if (before_) {
            before_->latest.emplace_back(r, phase, std::move(*rows));
        }
        for (auto it = k.sights.upper_bound(phase); it != k.sights.end(); ++it) {
            LOGOS_TRY_VOID(show(r, it->first, phase));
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
        if (l.atom.rel == CUT && l.atom.side == 'm') {
            // Of which relation: known now, by the phase.
            std::string& of = l.atom.args[0]->text;
            const auto r = size_t(user_.find_rel(of));
            if (open(r)) {
                LOGOS_TRY(const auto both, sides(r, phase));
                of = inner_name(both.second);
            }
            else if (known_[r].may) {
                of = inner_name(*known_[r].may);
            }
        }
        if (user_.find_rel(l.atom.rel) < 0) {
            continue;                                   // a form's
        }
        const size_t r = size_t(user_.find_rel(l.atom.rel));
        size_t is = known_[r].base;
        const bool changes = l.atom.change && l.atom.change != '^';
        if (!in_place(known_[r].sys)) {
            LOGOS_TRY(is, sight(r, phase));
        }
        else if (open(r) && !changes) {
            LOGOS_TRY(const auto both, sides(r, phase));
            is = l.atom.side == 'm' ? both.second : both.first;
        }
        else if (known_[r].may && !changes) {
            // `may r` and `gap r` ask for the end of the rounds.
            const bool may = l.atom.side == 'm', in = round_ && known_[r].circle == round_->group && l.atom.change != '^';
            is = in ? in_round(r, round_->may && !may ? round_->at - 1 : round_->at, may) : may ? *known_[r].may : is;
        }
        else if (kind(r) == RelKind::state || kind(r) == RelKind::event) {
            LOGOS_TRY(is, seen(r, phase));
        }
        else if (known_[r].sys == Sys::rules && known_[r].sights.empty()) {
            std::vector<Row> rows;
            rows.reserve(kept_.size());
            for (const auto& [id, k]: kept_) {
                LOGOS_TRY(rows.emplace_back(), described(id, k));
            }
            known_.change(r).sights.emplace(0, is);
            for (const Row& row: rows) {
                LOGOS_TRY_VOID(program_.circuit().change(is, row, 1));
            }
        }
        if (const char sign = std::exchange(l.atom.change, 0); changes) {
            LOGOS_TRY(const Watch w, watched(is));
            is = sign == '+' ? w.came : w.went;
        }
        l.atom.rel = inner_name(is);
    }
    return {};
}

// The rule for the circuit, on the relations that its phase reads and writes.
Expected<ee::Rule> Machine::translated(const ee::Rule& rule, size_t phase, bool acts, bool may)
{
    ee::Rule r = copy_of(rule);
    r.phase.clear();
    if (opens_) {
        if (acts) {
            all_certain(r);
        }
        mark_sides(r.body, may);
    }
    if (acts && cuts_) {
        std::map<std::pair<std::string, char>, bool> reads;     // of a side: whether more than its rows is asked, that these are all
        const auto see = [&](const ee::Atom& a, bool own) {
            if (a.at_once || a.change == '^') {
                return;
            }
            const int of = user_.find_rel(a.rel);
            const int inner = of >= 0 ? -1 : program_.declared().find_rel(a.rel);
            // An open state is decided. What it may be is derived.
            if (of >= 0 ? (kind(size_t(of)) == RelKind::plain && known_[size_t(of)].sys == Sys::none) || (open(size_t(of)) && a.side == 'm' && !a.change)
                        : inner >= 0 && form_of_.contains(size_t(inner))) {
                reads[{a.rel, a.side == 'm' ? 'm' : 'u'}] |= !own;
            }
        };
        atoms(r.body, true, see);
        for (const auto& [of, all]: reads) {
            r.body.push_back(side_cut(of.first, all, false, of.second));
        }
    }
    LOGOS_TRY_VOID(translate(r.body, phase));
    for (auto& a: r.head.args) {
        LOGOS_TRY_VOID(translate(*a, phase));
    }
    if (user_.find_rel(r.head.rel) < 0) {
        return r;
    }
    if (const char sign = std::exchange(r.head.change, 0)) {
        LOGOS_TRY(const Wish w, wished(size_t(user_.find_rel(r.head.rel)), phase));
        r.head.rel = inner_name(sign == '+' ? w.in : *w.out);
    }
    else if (const auto h = size_t(user_.find_rel(r.head.rel)); kind(h) == RelKind::action) {
        LOGOS_TRY(const Wish w, wished(h, phase));
        r.head.rel = inner_name(w.in);
    }
    else if (round_) {
        r.head.rel = inner_name(in_round(h, round_->at, may));
    }
    else if (may) {
        r.head.rel = inner_name(*known_[h].may);
    }
    return r;
}

// ---- Two sides of a relation (docs/deem-sides-design.md)

// What follows from it is done, and is not taken back when more is found.
bool Machine::acts(const ee::Rule& rule) const
{
    const int head = user_.find_rel(rule.head.rel);
    return head >= 0 && kind(size_t(head)) != RelKind::plain;
}

// The first budget, `may` or `gap`: rules that act get their conditions.
Expected<void> Machine::guard()
{
    if (cuts_) {
        return {};
    }
    const Operation operation(*this);
    std::vector<uint64_t> acting;
    for (const size_t r: special_) {
        acting.insert(acting.end(), known_[r].filled_by.begin(), known_[r].filled_by.end());
    }
    LOGOS_TRY_VOID(ready(acting));
    for (const uint64_t id: acting) {
        LOGOS_TRY_VOID(put(id, -1));
    }
    LOGOS_TRY(cuts_, hidden(CUT, {{"relation", ee::Kind::symbol, "symbol", ""}, {"side", ee::Kind::symbol, "symbol", ""}}));
    for (const auto& [inner, of]: wish_of_) {
        program_.circuit().set_decided(inner);
    }
    for (const uint64_t id: acting) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    return {};
}

// That a side of a relation of the circuit cannot be used now, or that it can.
// `side`: of the relation of the user's of that name, `m`, that of what may be.
Literal Machine::side_cut(const std::string& relation, bool may, bool is, char side)
{
    Literal l;
    l.atom.side = side;
    l.kind = is ? LitKind::atom : LitKind::negation;
    l.atom.rel = CUT;
    l.atom.last = !is;
    for (const std::string& text: {relation, std::string(may ? "may" : "must")}) {
        auto e = std::make_shared<Expr>();
        e->op = ExprOp::constant;
        e->text = text;
        e->literal_string = true;
        l.atom.args.push_back(std::move(e));
    }
    return l;
}

// A rule with `may` or `gap` as rules without, of which no two match by the same rows. The first is there always. `unbound`: whether some would
// have a variable that nothing binds, and are left out.
std::vector<ee::Rule> Machine::by_sides(const ee::Rule& rule, bool* unbound) const
{
    struct Line {
        ee::Rule rule;
        std::vector<Literal> cuts;
    };
    std::vector<Line> lines;
    lines.push_back({copy_of(rule), {}});
    const bool acting = acts(rule);
    for (size_t i = 0; i < rule.body.size(); i++) {
        const Literal& l = rule.body[i];
        if (l.kind != LitKind::atom || !is_side(l.atom)) {
            continue;
        }
        const std::string& relation = l.atom.rel;
        const bool gap = l.atom.change == 'g', two = two_sides(size_t(user_.find_rel(relation)));
        std::vector<Line> next;
        for (const Line& of: lines) {
            const auto with = [&](bool there, bool not_there, std::optional<bool> may) {
                Line& to = next.emplace_back(copy_of(of.rule), of.cuts);
                Literal& at = to.rule.body[i];
                Literal no = copy_of(std::vector<Literal>{at})[0];
                no.kind = LitKind::negation;
                no.atom.change = 0;
                no.atom.at_once = true;
                no.atom.side = 'u';
                at.atom.change = '^';
                at.atom.side = may && !*may ? 'u' : 'm';
                if (!there) {
                    if (gap && two) {
                        to.rule.body.push_back(copy_of(std::vector<Literal>{no})[0]);
                    }
                    no.atom.side = 'm';
                    to.rule.body[i] = std::move(no);
                }
                else if (not_there) {
                    to.rule.body.push_back(std::move(no));
                }
                if (may) {
                    to.cuts.push_back(side_cut(relation, *may, true, *may ? 'm' : 'u'));
                }
            };
            // The rows that there are; the others, all of them possible; those that are there and may go.
            with(true, gap, {});
            if (acting) {
                with(false, true, true);
                if (gap) {
                    with(true, false, false);
                }
                if (gap && two) {
                    // These have to be possible: the other side may be finished, and know that they go.
                    Line never = next.back();
                    never.rule = copy_of(never.rule);
                    Literal is = copy_of(std::vector<Literal>{next.back().rule.body[i]})[0];
                    is.atom.side = 'm';
                    Literal no = copy_of(std::vector<Literal>{is})[0];
                    next.back().rule.body.push_back(std::move(is));
                    no.kind = LitKind::negation;
                    no.atom.change = 0;
                    no.atom.at_once = true;
                    never.rule.body.push_back(std::move(no));
                    never.cuts.push_back(side_cut(relation, true, true, 'm'));
                    next.push_back(std::move(never));
                }
            }
        }
        lines = std::move(next);
    }
    std::vector<ee::Rule> out;
    for (Line& of: lines) {
        ee::Rule r = copy_of(of.rule);
        if (!ee::check_rule(user_, r, "")) {
            if (unbound) {
                *unbound = true;
            }
            continue;
        }
        // Another rule than one without `may`, which may be there too.
        of.cuts.push_back(side_cut("", true, false));
        of.rule.body.insert(of.rule.body.end(), std::make_move_iterator(of.cuts.begin()), std::make_move_iterator(of.cuts.end()));
        out.push_back(std::move(of.rule));
    }
    return out;
}

// What of the phase, which has run, is not finished, for its rules that act and for those of later ones. Whether that is another than it was.
Expected<bool> Machine::cut(size_t phase)
{
    Circuit& c = program_.circuit();
    if (!cuts_ || (c.finished() && c.size(*cuts_) == 0)) {
        return false;
    }
    std::map<Row, int> rows;                    // 1: to come, -1: to go
    c.rows(*cuts_, [&](std::span<const Word> row) {
        const int is = program_.declared().find_rel(std::string(symbols().text(row[0])));
        if (is >= 0 && c.stage(size_t(is)) == phase) {
            rows.emplace(Row(row.begin(), row.end()), -1);
        }
    });
    const auto now = [&](size_t inner, const char* side) {
        const auto [it, fresh] = rows.try_emplace(Row{symbols().intern(inner_name(inner)), symbols().intern(side)}, 1);
        it->second = fresh || it->second > 0;
    };
    c.unfinished([&](size_t inner, bool) {
        const Named* const n = named_.get(inner);
        if (c.stage(inner) != phase || (!user_of_.contains(inner) && !form_of_.contains(inner) && !(n && n->change == 'm'))) {
            return;
        }
        now(inner, "may");
        if (!c.certain(inner)) {
            now(inner, "must");
        }
    });
    bool other = false;
    for (const auto& [row, by]: rows) {
        if (by) {
            LOGOS_TRY_VOID(c.change(*cuts_, row, by));
            other = true;
        }
    }
    return other;
}

// A condition on `cut` as the user has it.
bool Machine::is_cut(Reason& r) const
{
    if (!cuts_ || r.relation != cuts_ || (r.kind != Reason::against && r.kind != Reason::holds && r.kind != Reason::given && r.kind != Reason::deeper) || !r.cells[0]) {
        return false;
    }
    const auto inner = program_.declared().find_rel(std::string(program_.circuit().symbols().text(*r.cells[0])));
    const Named* const n = inner >= 0 ? named_.get(size_t(inner)) : nullptr;
    if (!n) {
        return false;
    }
    r = Reason{.kind = Reason::cut, .parent = r.parent, .relation = n->relation, .cells = {}, .equal = {}, .what = {}, .kinds = {}, .more = r.kind == Reason::against};
    return true;
}

// ---- Open states, and what rests on them

// `+!r`, `!r` and `may r` in the terms of the relations that an open state has beside it.
Expected<ee::Rule> Machine::plainly(ee::Rule rule, const std::string& file) const
{
    const auto of = [&](ee::Atom& a) -> Expected<void> {
        const auto refused = [&](const std::string& why) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", file, a.loc.line, a.loc.column, why);
        };
        const char change = a.change;
        const int r = user_.find_rel(a.rel);
        if (change == 'g') {
            return refused(std::format("`gap {}(..)` asks: a rule can say `may {}(..)`, that it is possible", a.rel, a.rel));
        }
        if (r >= 0 && !open(size_t(r))) {
            return refused(std::format("`{}{}(..)`: only of an open state it is said that it {}, and '{}' is {}", ee::sign_text(change), a.rel,
                                       change == 'm' ? "may be so" : "is not so", a.rel, known_[size_t(r)].sys != Sys::none ? "the machine's own" : word_for(kind(size_t(r)))));
        }
        if (change == 'n' && !rule.body.empty()) {
            return refused(std::format("`!{}(..)` is a fact: a rule wishes it by `+!{}(..)`", a.rel, a.rel));
        }
        if (r >= 0) {
            a.rel = (change == 'm' ? "may " : "not ") + a.rel;
        }
        a.change = change == '!' ? '+' : char{};
        return {};
    };
    if (const char c = rule.head.change; c && c != '+' && c != '-') {
        LOGOS_TRY_VOID(of(rule.head));
    }
    const int head = user_.find_rel(rule.head.rel);
    const std::string where = std::format("{}:{}:{}", file, rule.loc.line, rule.loc.column);
    if (head < 0 && rule.head.rel == OVER) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}: what is over what decides between rules for a relation with a key, and none has one: `.decl r(..) key a`", where);
    }
    if (rule.head.rel == OVER && rule.body.empty() && !rule.head.change) {
        ee::Rule checked = copy_of(rule);
        LOGOS_TRY_VOID(ee::check_rule(user_, checked, file));
        rule = copy_of(rule);
        rule.head.rel = name(size_t(head) + 1);
        rule.phase.clear();
        return rule;
    }
    if (!rule.label.empty() && head >= 0 && !keyed(size_t(head))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}: the label '{}' says which rule wins, and '{}' has no key by which its rows could exclude each other: "
                          "`.decl {}(..) key a`", where, rule.label, rule.head.rel, rule.head.rel);
    }
    if (head >= 0 && keyed(size_t(head)) && !rule.head.change) {
        if (rule.body.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: '{}' has a key, and rules derive it: a rule can carry a fact over from an input", where, rule.head.rel);
        }
        // In the user's terms first.
        ee::Rule checked = copy_of(rule);
        LOGOS_TRY_VOID(ee::check_rule(user_, checked, file));
        rule = copy_of(rule);
        auto label = std::make_shared<Expr>();
        label->op = ExprOp::constant;
        label->text = std::exchange(rule.label, {});
        label->literal_string = true;
        label->loc = rule.head.loc;
        rule.head.args.insert(rule.head.args.begin(), std::move(label));
        rule.head.rel = "by " + rule.head.rel;
    }
    bool has = false;
    atoms(rule.body, true, [&](const ee::Atom& a, bool) { has |= a.change == '!'; });
    if (!has) {
        return rule;
    }
    rule = copy_of(rule);
    Expected<void> st{};
    const std::function<void(std::vector<Literal>&)> body = [&](std::vector<Literal>& ls) {
        const std::function<void(Expr&)> expr = [&](Expr& e) {
            for (auto& a: e.args) {
                expr(*a);
            }
            body(e.body);
        };
        for (auto& l: ls) {
            if (l.kind == LitKind::constraint) {
                expr(*l.cond);
            }
            else if (l.atom.change == '!' && st) {
                st = of(l.atom);
            }
        }
    };
    body(rule.body);
    LOGOS_TRY_VOID(std::move(st));
    return rule;
}

// ---- Relations with a key

Expected<void> Machine::may_have_key(const ee::RelDecl& r, const std::string& file) const
{
    const char* const why = r.is != RelKind::plain ? "derive a relation with a key, and act by it" : r.demand ? "what is on demand cannot have one yet"
                            : r.input ? "an input's rows are given, and no rule wins over them" : nullptr;
    return !why ? Expected<void>{} : make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' has a key and is {}: {}", file, r.loc.line, r.loc.column, r.name,
                                                r.is != RelKind::plain ? word_for(r.is) : r.demand ? "on demand" : "an input", why);
}

// The relations of ours that stand beside it: its candidates that are held back, and those that are beaten.
Expected<void> Machine::make_key(size_t relation)
{
    opens_ = true;
    LOGOS_TRY(const size_t may, hidden("may " + name(relation), user_.rels[relation].attrs));
    known_.change(relation).may = may;
    named_.emplace(may, Named{relation, 'm'});
    for (const char* const word: {"held ", "beaten "}) {
        LOGOS_TRY(const size_t made, hidden(word + name(relation), user_.rels[relation + 1].attrs));
        (void)made;
    }
    return key_rules(relation, 1);
}

namespace {

ExprPtr variable(std::string name)
{
    auto e = std::make_shared<Expr>();
    e->op = ExprOp::var;
    e->name = std::move(name);
    return e;
}

std::string of_round(const std::string& relation, size_t at) { return std::format("{}, round {}", relation, at); }

ee::Atom atom_of(std::string relation, const std::vector<std::string>& variables)
{
    ee::Atom a;
    a.rel = std::move(relation);
    for (const auto& v: variables) {
        a.args.push_back(variable(v));
    }
    return a;
}

}

// docs/deem-exceptions-design.md, 4. `by` and `possibly`: the candidates that are certain, and those that may be.
Expected<void> Machine::key_rules(size_t relation, int weight)
{
    const auto& d = user_.rels[relation];
    const Known& by = known_[relation + 1];
    std::vector<std::string> row, one{"m"}, other{"n"};
    for (size_t c = 0; c < d.attrs.size(); c++) {
        const bool in_key = std::ranges::find(d.key, int(c)) != d.key.end();
        row.push_back(std::format("x{}", c));
        one.push_back(row.back());
        other.push_back(in_key ? row.back() : std::format("y{}", c));
    }
    const auto change = [&](ee::Atom head, std::vector<Literal> body) -> Expected<void> {
        ee::Rule r;
        r.head = std::move(head);
        r.body = std::move(body);
        if (weight < 0) {
            return into().remove(std::move(r), "");
        }
        LOGOS_TRY(const auto notes, into().add(std::move(r), ""));
        (void)notes;
        return {};
    };
    const auto each_other = [&](const auto& fn) -> Expected<void> {
        for (size_t c = 0; c < d.attrs.size(); c++) {
            if (other[c + 1] == one[c + 1]) {
                continue;
            }
            Literal l;
            l.kind = LitKind::constraint;
            l.cond = std::make_shared<Expr>();
            l.cond->op = ExprOp::functor;
            l.cond->name = "!=";
            l.cond->args = {variable(one[c + 1]), variable(other[c + 1])};
            LOGOS_TRY_VOID(fn(std::move(l)));
        }
        return {};
    };
    const std::string held = "held " + d.name, beaten = "beaten " + d.name;
    // `out`: who is held back, by any rival that may be; `lost`: who is beaten, by a certain one.
    const auto rules = [&](size_t must, size_t may, const std::string& certain, const std::string& possible, const std::string& out, const std::string& lost) -> Expected<void> {
        LOGOS_TRY_VOID(change(atom_of(inner_name(must), row), {{LitKind::atom, atom_of(certain, one), {}}, {LitKind::negation, atom_of(out, one), {}}}));
        return change(atom_of(inner_name(may), row), {{LitKind::atom, atom_of(possible, one), {}}, {LitKind::negation, atom_of(lost, one), {}}});
    };
    if (!circular(relation)) {
        const std::string certain = inner_name(by.base), possible = inner_name(by.may.value_or(by.base));
        LOGOS_TRY_VOID(each_other([&](Literal differs) -> Expected<void> {
            const std::vector<Literal> both{std::move(differs)};
            LOGOS_TRY_VOID(change(atom_of(held, one), {{LitKind::atom, atom_of(certain, one), {}}, {LitKind::atom, atom_of(possible, other), {}}, copy_of(both)[0],
                                                       {LitKind::negation, atom_of(ABOVE, {"m", "n"}), {}}}));
            return change(atom_of(beaten, one), {{LitKind::atom, atom_of(possible, one), {}}, {LitKind::atom, atom_of(certain, other), {}}, copy_of(both)[0],
                                                 {LitKind::atom, atom_of(ABOVE, {"n", "m"}), {}}});
        }));
        return rules(known_[relation].base, *known_[relation].may, certain, possible, held, beaten);
    }
    // In rounds. What holds a row back does not ask whether the row is certain, and what beats it is of the round before: within one round either would close
    // the circle that the rounds are there to open.
    const size_t last = known_[relation].rounds.size() + 1;
    for (size_t at = 1; at <= last; at++) {
        const std::string possible = inner_name(in_round(relation + 1, at, true));
        const std::string out = at < last ? of_round(held, at) : held, lost = at < last ? of_round(beaten, at) : beaten;
        LOGOS_TRY_VOID(each_other([&](Literal differs) -> Expected<void> {
            const std::vector<Literal> both{std::move(differs)};
            LOGOS_TRY_VOID(change(atom_of(out, one), {{LitKind::atom, atom_of(possible, one), {}}, {LitKind::atom, atom_of(possible, other), {}}, copy_of(both)[0],
                                                      {LitKind::negation, atom_of(ABOVE, {"m", "n"}), {}}}));
            return change(atom_of(lost, one), {{LitKind::atom, atom_of(inner_name(in_round(relation + 1, at - 1, true)), one), {}},
                                               {LitKind::atom, atom_of(inner_name(in_round(relation + 1, at - 1, false)), other), {}}, copy_of(both)[0],
                                               {LitKind::atom, atom_of(ABOVE, {"n", "m"}), {}}});
        }));
        LOGOS_TRY_VOID(rules(in_round(relation, at, false), in_round(relation, at, true), inner_name(in_round(relation + 1, at, false)), possible, out, lost));
    }
    return {};
}

// ---- Circles through a negation (docs/deem-circles-design.md)

Expected<void> Machine::may_be_circular(const ee::RelDecl& r, const std::string& file)
{
    const char* const why = r.is != RelKind::plain ? word_for(r.is) : r.input ? "an input" : nullptr;
    if (why) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' is circular and {}: only what rules derive can be on a circle through a negation", file, r.loc.line,
                          r.loc.column, r.name, why);
    }
    return !r.demand ? Expected<void>{} : make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: '{}' is circular and on demand: what is on demand cannot be on a circle yet",
                                                     file, r.loc.line, r.loc.column, r.name);
}

Expected<void> Machine::may_keep_best(const ee::RelDecl& r, const std::string& file)
{
    const std::string is = std::format("{}:{}:{}: '{}' keeps the {}", file, r.loc.line, r.loc.column, r.name, r.best < 0 ? "least" : "greatest");
    const char* const why = r.is != RelKind::plain ? word_for(r.is) : r.input ? "an input" : nullptr;
    if (why) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} and is {}: only of what rules derive can it be kept. A relation derived from this one can", is, why);
    }
    const char* const with = r.demand ? "is on demand" : r.circular ? "is circular" : !r.key.empty() ? "has a key" : nullptr;
    return !with ? Expected<void>{} : make_error(ErrorCode::INVALID_ARGUMENT, "{} and {}: a relation cannot be both", is, with);
}

// Of one with a key also the relation of its candidates. Each is a group by itself till a rule says otherwise.
Expected<void> Machine::make_circular(size_t relation)
{
    opens_ = true;
    const size_t of = keyed(relation) ? relation + 1 : relation;
    for (size_t r = relation; r <= of; r++) {
        if (!known_[r].may && !keyed(r)) {
            LOGOS_TRY(const size_t may, hidden("may " + name(r), user_.rels[r].attrs));
            known_.change(r).may = may;
            named_.emplace(may, Named{r, 'm'});
        }
        LOGOS_TRY(known_.change(r).nothing, hidden("nothing of " + name(r), user_.rels[r].attrs));
        known_.change(r).circle = of;
        LOGOS_TRY_VOID(have_rounds(r, ROUNDS));
    }
    circular_.push_back(of);
    return {};
}

// What a relation is in a round. Before the first one nothing is certain.
size_t Machine::in_round(size_t relation, size_t at, bool may) const
{
    const Known& k = known_[relation];
    return at == 0 ? *k.nothing : at > k.rounds.size() ? (may ? *k.may : k.base) : may ? k.rounds[at - 1].second : k.rounds[at - 1].first;
}

// So many rounds, the last included. No rule is in the circuit then that names one that goes.
Expected<void> Machine::have_rounds(size_t relation, size_t n)
{
    Known& k = known_.change(relation);
    const auto& attrs = user_.rels[relation].attrs;
    const auto beside = [&](size_t at, const auto& fn) -> Expected<void> {
        for (const char* const word: {"held ", "beaten "}) {
            if (keyed(relation)) {
                LOGOS_TRY_VOID(fn(of_round(word + name(relation), at)));
            }
        }
        return {};
    };
    while (k.rounds.size() + 1 < n) {
        const size_t at = k.rounds.size() + 1, stage = k.phase.value_or(0);
        LOGOS_TRY(const size_t must, hidden(of_round(name(relation), at), attrs, stage));
        LOGOS_TRY(const size_t may, hidden(of_round("may " + name(relation), at), attrs, stage));
        named_.emplace(must, Named{relation, 0});
        named_.emplace(may, Named{relation, 'm'});
        LOGOS_TRY_VOID(beside(at, [&](const std::string& is) -> Expected<void> {
            LOGOS_TRY(const size_t made, hidden(is, user_.rels[relation + 1].attrs, stage));
            (void)made;
            return {};
        }));
        k.rounds.emplace_back(must, may);
    }
    while (k.rounds.size() + 1 > n) {
        const auto unused = [&](size_t inner) { unused_.emplace(inner_name(inner), inner); };
        unused(k.rounds.back().first);
        unused(k.rounds.back().second);
        LOGOS_TRY_VOID(beside(k.rounds.size(), [&](const std::string& is) -> Expected<void> {
            unused(inner(is));
            return {};
        }));
        k.rounds.pop_back();
    }
    return {};
}

// Whether one round more would change nothing of it, if this holds of all its group: the rounds lie within each other, so as many rows are the same rows.
bool Machine::decided(size_t relation) const
{
    const Circuit& c = program_.circuit();
    const Known& k = known_[relation];
    return c.size(k.base) == c.size(in_round(relation, k.rounds.size(), false));
}

Expected<void> Machine::regroup(const Kept* rule, bool coming)
{
    // Which of them read which, and what each reaches by that.
    std::map<size_t, std::set<size_t>> reads, reached;
    const auto read_by = [&](size_t head, const Kept& k) {
        for (const auto& r: k.reads) {
            if (!r.apart && circular(r.relation) && !keyed(r.relation)) {
                reads[head].insert(r.relation);
            }
        }
    };
    for (const size_t r: circular_) {
        for (const uint64_t id: known_[r].filled_by) {
            read_by(r, kept_.at(id));
        }
    }
    if (rule) {
        read_by(rule->head, *rule);
    }
    for (const size_t r: circular_) {
        std::vector<size_t> todo{r};
        while (!todo.empty()) {
            const size_t at = todo.back();
            todo.pop_back();
            for (const size_t x: reads[at]) {
                if (reached[r].insert(x).second) {
                    todo.push_back(x);
                }
            }
        }
    }
    struct Is {
        size_t circle, rounds;
    };
    std::map<size_t, Is> is;
    std::map<size_t, std::optional<size_t>> least;
    for (const size_t r: circular_) {
        size_t circle = r;
        for (const size_t x: reached[r]) {
            circle = reached[x].contains(r) ? std::min(circle, x) : circle;
        }
        is[r].circle = circle;
        if (const auto levels = levels_of(keyed_by(r).value_or(r), coming)) {
            least[circle] = std::min(least[circle].value_or(*levels), *levels);
        }
    }
    std::set<uint64_t> ids;
    std::vector<size_t> changed;
    for (auto& [r, x]: is) {
        x.rounds = least[x.circle].value_or(ROUNDS);
        const Known& k = known_[r];
        if (k.circle == x.circle && k.rounds.size() + 1 == x.rounds) {
            continue;
        }
        changed.push_back(r);
        ids.insert(k.filled_by.begin(), k.filled_by.end());
        std::ranges::copy_if(k.read_by, std::inserter(ids, ids.end()), [&](uint64_t id) { return circular(kept_.at(id).head); });
    }
    if (changed.empty()) {
        return {};
    }
    const std::vector<uint64_t> again(ids.begin(), ids.end());
    LOGOS_TRY_VOID(ready(again));
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, -1));
    }
    for (const size_t r: changed) {
        const auto of = keyed_by(r);
        if (of) {
            LOGOS_TRY_VOID(key_rules(*of, -1));
        }
        for (size_t x = of.value_or(r); x <= r; x++) {
            known_.change(x).circle = is.at(r).circle;
            LOGOS_TRY_VOID(have_rounds(x, is.at(r).rounds));
        }
        if (of) {
            LOGOS_TRY_VOID(key_rules(*of, 1));
        }
    }
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    return {};
}

// What is over what, by any way; and what is above what: labels in a circle are not above each other.
Expected<void> Machine::over_rules(int weight)
{
    const auto over = size_t(user_.find_rel(OVER));
    const size_t given = known_[over].base, every = inner(EVERY_OVER), above = inner(ABOVE);
    LOGOS_TRY_VOID(own_rule(given, {{known_[over + 1].base, true}}, weight));
    LOGOS_TRY_VOID(own_rule(every, {{given, true}}, weight));
    const auto change = [&](size_t head, std::vector<Literal> body) -> Expected<void> {
        ee::Rule r;
        r.head = atom_of(inner_name(head), {"a", "b"});
        r.body = std::move(body);
        if (weight < 0) {
            return into().remove(std::move(r), "");
        }
        LOGOS_TRY(const auto notes, into().add(std::move(r), ""));
        (void)notes;
        return {};
    };
    LOGOS_TRY_VOID(change(every, {{LitKind::atom, atom_of(inner_name(every), {"a", "c"}), {}}, {LitKind::atom, atom_of(inner_name(given), {"c", "b"}), {}}}));
    return change(above, {{LitKind::atom, atom_of(inner_name(every), {"a", "b"}), {}}, {LitKind::negation, atom_of(inner_name(every), {"b", "a"}), {}}});
}

void Machine::set_phase(size_t relation, std::optional<size_t> phase)
{
    known_.change(relation).phase = phase;
    if (const auto of = keyed_by(relation)) {
        known_.change(*of).phase = phase;
    }
}

// The phase in which a derived relation comes to be, and what we made beside it.
void Machine::set_stage(size_t relation, size_t stage)
{
    Circuit& c = program_.circuit();
    if (const auto of = keyed_by(relation)) {
        for (const char* const word: {"held ", "beaten "}) {
            c.set_stage(inner(word + name(*of)), stage);
        }
    }
    for (const size_t r: {relation, keyed_by(relation).value_or(relation)}) {
        c.set_stage(known_[r].base, stage);
        if (known_[r].may) {
            c.set_stage(*known_[r].may, stage);
        }
        for (size_t at = 0; at < known_[r].rounds.size(); at++) {
            const auto [must, may] = known_[r].rounds[at];
            c.set_stage(must, stage);
            c.set_stage(may, stage);
            if (keyed(r)) {
                c.set_stage(inner(of_round("held " + name(r), at + 1)), stage);
                c.set_stage(inner(of_round("beaten " + name(r), at + 1)), stage);
            }
        }
    }
    if (name(relation) == OVER) {
        c.set_stage(inner(EVERY_OVER), stage);
        c.set_stage(inner(ABOVE), stage);
    }
}

// An open state as a phase reads it: what is certain, and what may be.
Expected<std::pair<size_t, size_t>> Machine::sides(size_t state, size_t phase)
{
    if (const auto it = known_[state].sides.find(phase); it != known_[state].sides.end()) {
        return it->second;
    }
    const auto attrs = user_.rels[state].attrs;
    LOGOS_TRY(const size_t must, hidden(name(state) + " certain" + in_phase("in", phase), attrs, phase));
    LOGOS_TRY(const size_t may, hidden(name(state) + " possible" + in_phase("in", phase), attrs, phase));
    named_.emplace(must, Named{state, 0});
    named_.emplace(may, Named{state, 'm'});
    known_.change(state).sides.emplace(phase, std::pair{must, may});
    LOGOS_TRY_VOID(side_rules(state, phase, 1));
    return std::pair{must, may};
}

Expected<void> Machine::side_rules(size_t state, size_t phase, int weight)
{
    const auto [must, may] = known_[state].sides.at(phase);
    LOGOS_TRY(const size_t is, seen(state, phase));
    LOGOS_TRY(const size_t is_not, seen(state + 1, phase));
    LOGOS_TRY_VOID(own_rule(must, {{is, true}, {is_not, false}}, weight));
    LOGOS_TRY_VOID(own_rule(may, {{is, true}}, weight));
    return own_rule(may, {{known_[state + 2].base, true}, {is_not, false}}, weight);
}

// Those of the phases after one, when what they read becomes another.
Expected<void> Machine::later_sides(std::optional<size_t> state, size_t phase, int weight)
{
    if (state) {
        const auto sides = known_[*state].sides;
        for (auto it = sides.upper_bound(phase); it != sides.end(); ++it) {
            LOGOS_TRY_VOID(side_rules(*state, it->first, weight));
        }
    }
    return {};
}

// The derived relations that have a second side once this rule is there: its head, if it reads something that has, and what rests on that.
std::vector<size_t> Machine::widened_by(const Kept& rule) const
{
    std::vector<size_t> out;
    if (kind(rule.head) != RelKind::plain || two_sides(rule.head)
        || std::ranges::none_of(rule.reads, [&](const Kept::Read& r) { return !r.apart && two_sides(size_t(r.relation)); })) {
        return out;
    }
    out.push_back(rule.head);
    for (size_t i = 0; i < out.size(); i++) {
        for (const uint64_t id: known_[out[i]].read_by) {
            const Kept& k = kept_.at(id);
            if (kind(k.head) == RelKind::plain && !two_sides(k.head) && std::ranges::find(out, size_t(k.head)) == out.end()
                && std::ranges::any_of(k.reads, [&](const Kept::Read& r) { return !r.apart && r.relation == out[i]; })) {
                out.push_back(k.head);
            }
        }
    }
    return out;
}

// And those that have none any more, a rule of `head` being gone. That they rest on each other does not count.
std::vector<size_t> Machine::narrowed_at(size_t head) const
{
    if (!known_[head].may || circular(head)) {
        return {};
    }
    std::vector<size_t> region{head}, out;
    for (size_t i = 0; i < region.size(); i++) {
        for (const uint64_t id: known_[region[i]].read_by) {
            const Kept& k = kept_.at(id);
            if (known_[k.head].may && !circular(k.head) && std::ranges::find(region, size_t(k.head)) == region.end()
                && std::ranges::any_of(k.reads, [&](const Kept::Read& r) { return !r.apart && r.relation == region[i]; })) {
                region.push_back(k.head);
            }
        }
    }
    std::set<size_t> without(region.begin(), region.end());
    for (bool more = true; std::exchange(more, false);) {
        for (const size_t r: region) {
            if (without.contains(r) && std::ranges::any_of(known_[r].filled_by, [&](uint64_t id) {
                    return std::ranges::any_of(kept_.at(id).reads, [&](const Kept::Read& x) {
                        return !x.apart && two_sides(size_t(x.relation)) && !without.contains(size_t(x.relation));
                    });
                })) {
                without.erase(r);
                more = true;
            }
        }
    }
    std::ranges::copy_if(region, std::back_inserter(out), [&](size_t r) { return without.contains(r); });
    return out;
}

// Relations get a second side, or lose it: the rules that fill or read them are put in anew.
Expected<void> Machine::have_sides(const std::vector<size_t>& relations, bool two)
{
    std::set<uint64_t> ids;
    for (const size_t r: relations) {
        ids.insert(known_[r].filled_by.begin(), known_[r].filled_by.end());
        ids.insert(known_[r].read_by.begin(), known_[r].read_by.end());
    }
    const std::vector<uint64_t> again(ids.begin(), ids.end());
    LOGOS_TRY_VOID(ready(again));
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, -1));
    }
    const auto keys = [&](int weight) -> Expected<void> {
        for (const size_t r: relations) {
            if (const auto of = keyed_by(r)) {
                LOGOS_TRY_VOID(key_rules(*of, weight));
            }
        }
        return {};
    };
    LOGOS_TRY_VOID(keys(-1));
    Circuit& c = program_.circuit();
    for (const size_t r: relations) {
        Known& k = known_.change(r);
        if (two) {
            LOGOS_TRY(const size_t may, hidden("may " + name(r), user_.rels[r].attrs, k.phase.value_or(0)));
            LOGOS_TRY_VOID(c.set_budget(may, c.budget(k.base)));
            named_.emplace(may, Named{r, 'm'});
            k.may = may;
        }
        else {
            const size_t may = *std::exchange(k.may, {});
            named_.erase(may);
            unused_.emplace(inner_name(may), may);
        }
    }
    LOGOS_TRY_VOID(keys(1));
    for (const uint64_t id: again) {
        LOGOS_TRY_VOID(put(id, 1));
    }
    return {};
}

// Whether the rule, and those that are there, can be what they are once `widened` have a second side.
Expected<void> Machine::may_have_sides(const ee::Rule& rule, const std::string& where, const std::vector<size_t>& widened) const
{
    const std::set<size_t> more(widened.begin(), widened.end());
    const auto two = [&](size_t r) { return two_sides(r) || more.contains(r); };
    const auto look = [&](const ee::Rule& rule, const std::string& at) -> Expected<void> {
        const bool acting = acts(rule), demands = rewritten(rule);
        std::string wrong;
        std::function<void(const std::vector<Literal>&, size_t)> body;
        const std::function<void(const Expr&, size_t)> expr = [&](const Expr& e, size_t depth) {
            for (const auto& a: e.args) {
                expr(*a, depth);
            }
            body(e.body, depth + 1);
        };
        body = [&](const std::vector<Literal>& ls, size_t depth) {
            for (const auto& l: ls) {
                if (l.kind == LitKind::constraint) {
                    expr(*l.cond, depth);
                    continue;
                }
                const int r = user_.find_rel(l.atom.rel);
                if (!wrong.empty() || r < 0 || !two(size_t(r)) || is_side(l.atom) || (open(size_t(r)) && l.atom.change)) {
                    continue;
                }
                const std::string is = std::format("'{}' {}", l.atom.rel, open(size_t(r)) ? "is an open state" : circular(size_t(r)) ? "is circular, and rules can leave it undecided"
                                                   : keyed(size_t(r)) ? "has a key, and rules for it can conflict"
                                                   : !circular_.empty() ? "rests on what is not certain, an open state, a relation with a key or a circular one"
                                                   : user_.find_rel(OVER) < 0 ? "rests on an open state" : "rests on an open state or on a relation with a key");
                if (demands) {
                    wrong = std::format("{}, and a rule with a relation on demand cannot read it yet", is);
                }
                else if (l.atom.change && !acting) {
                    wrong = std::format("{}: what came or went of it can be asked where something is done, and not where a relation is derived", is);
                }
                else if (depth && !acting) {
                    wrong = std::format("{}, so there may be more of it, and an aggregate of that is not known. Aggregate where something is done, or decide first: "
                                        "wish for a state by it, and aggregate that", is);
                }
                else if (const int h = user_.find_rel(rule.head.rel); h >= 0 && user_.rels[size_t(h)].best) {
                    const char* const best = user_.rels[size_t(h)].best < 0 ? "least" : "greatest";
                    wrong = std::format("{}, and the {} of what is certain is not certainly the {}. Decide first: wish for a state by it, and read that", is, best, best);
                }
                else if (depth > 1) {
                    wrong = std::format("{}: an aggregate within an aggregate cannot read it yet", is);
                }
            }
        };
        body(rule.body, 0);
        return wrong.empty() ? Expected<void>{} : make_error(ErrorCode::INVALID_ARGUMENT, "{}: {}", at, wrong);
    };
    LOGOS_TRY_VOID(look(rule, where));
    for (const size_t r: more) {
        if (name(r) == OVER) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: with this rule what is over what rests on an open state or on a relation with a key: precedence has to be "
                              "certain", where);
        }
        if (const auto s = state_of(r)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: with this rule what '{}' may be rests on an open state itself: its bounds have to be certain", where, name(*s));
        }
        for (const uint64_t id: known_[r].read_by) {
            LOGOS_TRY(const ee::Rule there, read(id, kept_.at(id)));
            LOGOS_TRY_VOID(look(there, std::format("{}: with this rule '{}' rests on an open state, and {} reads it", where, name(r), place(kept_.at(id)))));
        }
    }
    return {};
}

// Which side each condition reads. A rule's first form takes what is certain, and so a negation asks that a row is not even possible; the second,
// `may`, the reverse.
void Machine::mark_sides(std::vector<Literal>& body, bool may) const
{
    for (auto& l: body) {
        if (l.kind == LitKind::constraint) {
            mark_sides(*l.cond, may);
            continue;
        }
        for (auto& a: l.atom.args) {
            mark_sides(*a, may);
        }
        if (const int r = user_.find_rel(l.atom.rel); r >= 0 && !l.atom.side && two_sides(size_t(r))) {
            l.atom.side = (l.kind == LitKind::negation) != may ? 'm' : 'u';
        }
    }
}

void Machine::mark_sides(Expr& e, bool may) const
{
    for (auto& a: e.args) {
        mark_sides(*a, may);
    }
    mark_sides(e.body, may);
}

// A rule that acts: an aggregate of it is known if there are as many matches on both sides, for the certain ones are among those that may be.
void Machine::all_certain(ee::Rule& rule) const
{
    std::vector<Literal> more;
    const std::function<void(const Expr&)> expr = [&](const Expr& e) {
        for (const auto& a: e.args) {
            expr(*a);
        }
        if (e.op != ExprOp::aggregate || std::ranges::none_of(e.body, [&](const Literal& l) {
                const int r = l.kind == LitKind::constraint ? -1 : user_.find_rel(l.atom.rel);
                return r >= 0 && two_sides(size_t(r)) && !l.atom.change;
            })) {
            return;
        }
        const auto count = [&](bool may) {
            auto c = std::make_shared<Expr>();
            c->op = ExprOp::aggregate;
            c->name = "count";
            c->loc = e.loc;
            c->body = copy_of(e.body);
            mark_sides(c->body, may);
            return c;
        };
        Literal l;
        l.kind = LitKind::constraint;
        l.cond = std::make_shared<Expr>();
        l.cond->op = ExprOp::functor;
        l.cond->name = "=";
        l.cond->loc = e.loc;
        l.cond->args = {count(false), count(true)};
        more.push_back(std::move(l));
    };
    for (const auto& l: rule.body) {
        if (l.kind == LitKind::constraint) {
            expr(*l.cond);
        }
    }
    rule.body.insert(rule.body.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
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
    return rule.on_event || std::ranges::any_of(rule.reads, [&](const Kept::Read& r) { return r.rests && !but.contains(r.relation) && momentary(size_t(r.relation)); });
}

Expected<Machine::Looked> Machine::look_at(const ee::Rule& given, const std::string& file) const
{
    ee::Rule rule = copy_of(given);
    LOGOS_TRY_VOID(ee::check_rule(user_, rule, file));
    const auto refused = [&](ee::Loc at, const std::string& why) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", file, at.line, at.column, why);
    };
    Looked out;
    Kept& k = out.kept;
    k.head = uint32_t(rule.head.rel_id);
    k.loc = rule.loc;
    if (!rule.phase.empty()) {
        const auto p = std::ranges::find(phases_, rule.phase);
        if (p == phases_.end()) {
            return refused(rule.loc, std::format("phase '{}' is not declared", rule.phase));
        }
        k.phase = uint32_t(p - phases_.begin());
    }
    if (user_.rels[k.head].input && rule.body.empty()) {
        k.phase = known_[k.head].filled_by.empty() ? 0 : uint32_t(*known_[k.head].phase);     // an input's fact is of no phase
    }

    // The head: what the rule may say of its relation.
    const std::string& head = told(k.head);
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
    std::map<size_t, Kept::Read> reads;
    std::optional<std::pair<ee::Loc, std::string>> wrong;
    size_t sides = 0;
    const auto earlier = [&](size_t r, ee::Loc at) {
        if (kind(r) != RelKind::plain || fillers(r).empty() || wrong) {
            return;
        }
        if (const Kept& by = kept_.at(*fillers(r).begin()); by.phase > k.phase) {
            wrong.emplace(at, std::format("'{}' is derived in the later phase '{}' ({}): carry it over by a state", name(r), phases_[by.phase], place(by)));
        }
    };
    atoms(rule.body, true, [&](const ee::Atom& a, bool own) {
        const size_t r = size_t(a.rel_id);
        if (wrong) {
            return;
        }
        if (known_[r].sys == Sys::unanswered && k.phase == 0) {
            wrong.emplace(a.loc, std::format("'{}' speaks of the phases before this one, and this is the first", name(r)));
        }
        else if (trace_ && r == *trace_) {
            wrong.emplace(a.loc, "'sys_trace' asks the machine, which answers by 'sys_step' and 'sys_end': no rule reads it");
        }
        else if (suppose_ && r == *suppose_) {
            wrong.emplace(a.loc, "'sys_suppose' asks the machine, which answers by 'sys_would' and 'sys_supposed': no rule reads it");
        }
        else if (kind(r) == RelKind::action) {
            wrong.emplace(a.loc, std::format("'{}' is an action: it is handed out, and no rule reads it", name(r)));
        }
        else if (is_side(a) && !own) {
            wrong.emplace(a.loc, std::format("`{}{}` is a condition of the rule itself, and not of an aggregate", ee::sign_text(a.change), name(r)));
        }
        else if (is_side(a) && !open(r) && (kind(r) != RelKind::plain || known_[r].sys != Sys::none)) {
            wrong.emplace(a.loc, std::format("'{}' is {}, and what it has is certain: `{}` is for a relation that rules derive, or an open state", name(r),
                                             known_[r].sys != Sys::none ? "the machine's own" : word_for(kind(r)), ee::sign_text(a.change).substr(0, 3)));
        }
        else if (is_side(a) && on_demand(r)) {
            wrong.emplace(a.loc, std::format("'{}' is on demand: `{}` cannot ask for it yet", name(r), ee::sign_text(a.change).substr(0, 3)));
        }
        else if (is_side(a) && ++sides > MOST_SIDES) {
            wrong.emplace(a.loc, std::format("more than {} of `may` and `gap` in one rule", MOST_SIDES));
        }
        else if (a.change && (kind(r) == RelKind::event || kind(r) == RelKind::timer)) {
            wrong.emplace(a.loc, std::format("'{}' is {}, there for one step: match it without `{}`", name(r), word_for(kind(r)), a.change));
        }
        else if (a.change && on_demand(r)) {
            wrong.emplace(a.loc, std::format("'{}' is on demand: what comes and goes of it is what is asked, and `{}` cannot say what is so", name(r), a.change));
        }
        else {
            earlier(r, a.loc);
        }
        const auto [at, fresh] = reads.emplace(r, Kept::Read{});
        Kept::Read& read = at->second;
        read.relation = uint32_t(r);
        read.apart = a.change && (fresh || read.apart);
        if (open(r) && !(a.change && !is_side(a))) {
            // And what it may be.
            earlier(r + 2, a.loc);
            Kept::Read& may = reads.emplace(r + 2, Kept::Read{}).first->second;
            may.relation = uint32_t(r + 2);
            may.aside = may.apart = 1;
        }
        if (own && is_side(a)) {
            read.rests = read.rests || is == RelKind::plain;    // a rule that acts may match though no row is there
        }
        else if (own) {
            if (a.change || kind(r) == RelKind::event || kind(r) == RelKind::timer) {
                k.on_event = true;
            }
            else if (kind(r) == RelKind::plain) {
                read.rests = 1;
            }
        }
        else if (kind(r) == RelKind::plain) {
            read.aside = 1;
        }
    });
    if (wrong) {
        return refused(wrong->first, wrong->second);
    }
    if (keyed_by(k.head)) {
        // Which rule wins is asked of what is over what.
        const auto over = size_t(user_.find_rel(OVER));
        earlier(over, rule.loc);
        if (wrong) {
            return refused(wrong->first, wrong->second);
        }
        Kept::Read& read = reads.emplace(over, Kept::Read{}).first->second;
        read.relation = uint32_t(over);
        read.aside = 1;
    }
    // Whoever reads a relation with a key rests on the rules for it, which are of the one after it.
    for (auto& [r, read]: reads) {
        if (keyed(r)) {
            Kept::Read& by = reads.emplace(r + 1, Kept::Read{}).first->second;
            by = read;
            by.relation = uint32_t(r + 1);
            read.rests = 0;
        }
    }
    k.reads = ee::Few<Kept::Read, 2>(reads | std::views::values);
    out.place = place_at(file, rule.loc);
    const Known& h = known_[k.head];
    if (is == RelKind::plain) {
        if (!h.filled_by.empty()) {
            const Kept& by = kept_.at(*h.filled_by.begin());
            if (by.phase != k.phase) {
                return refused(rule.loc, std::format("'{}' is derived in phase '{}' ({}), and this rule is in phase '{}'", head,
                                                     phases_[by.phase], place(by), phases_[k.phase]));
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
        LOGOS_TRY_VOID(may_last(k.head, std::format("{}: with this rule", out.place)));
    }
    out.product = product(user_, rule);
    if (sides && acts(given)) {
        bool unbound = false;
        (void)by_sides(given, &unbound);
        if (unbound) {
            out.product = "`may` or `gap` has a variable that no other condition binds: while its relation is not finished, what is not found yet is not among "
                          "the rule's matches";
        }
    }
    if (ee::of_library(out.place)) {
        out.product.clear();
    }
    return out;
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
                                  told(relation), name(k.head), word_for(kind(k.head)), place(k));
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
            if (!kept_.at(id).momentary || momentary(kept_.at(id))) {
                continue;
            }
            kept_.change(id).momentary = false;
            const size_t head = kept_.at(id).head;
            if (kind(head) == RelKind::plain && momentary(head)) {
                relations.push_back(head);
            }
            known_.change(head).lasting++;
        }
    }
}

// `relation` and those that may last because of it.
std::set<size_t> Machine::lasting_by(size_t relation) const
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
    return region;
}

// Whether `relation` lasts still, whatever became of one of its rules: it has rows from outside, or another rule that rests on
// nothing that lasts because of it. Mostly the first rule looked at is one: of a relation with a million rules one can go
// without a look at the others.
bool Machine::stands(size_t relation) const
{
    if (known_[relation].given) {
        return true;
    }
    std::optional<std::set<size_t>> region;
    for (const uint64_t id: known_[relation].filled_by) {
        const Kept& k = kept_.at(id);
        if (k.momentary) {
            continue;
        }
        const auto rests = [&](const Kept::Read& x) { return x.rests && !known_[x.relation].given; };
        if (std::ranges::none_of(k.reads, rests)) {
            return true;
        }
        if (!region) {
            region = lasting_by(relation);
        }
        if (std::ranges::none_of(k.reads, [&](const Kept::Read& x) { return rests(x) && region->contains(x.relation); })) {
            return true;
        }
    }
    return false;
}

// A rule that made `relation` last is gone. It, and those that lasted because of it, are taken for
// momentary until something else says no: so it does not matter that they rest on each other.
void Machine::settle(size_t relation)
{
    if (stands(relation)) {
        return;
    }
    const std::set<size_t> region = lasting_by(relation);
    std::vector<size_t> last;
    std::map<size_t, uint64_t> lasting;
    for (const size_t r: region) {
        for (const uint64_t id: known_[r].filled_by) {
            const Kept& k = kept_.at(id);
            const bool is = k.on_event || std::ranges::any_of(k.reads, [&](const Kept::Read& x) {
                return x.rests && (region.contains(x.relation) ? !known_[x.relation].given : momentary(size_t(x.relation)));
            });
            if (is != k.momentary) {
                kept_.change(id).momentary = is;
            }
            lasting[r] += !is;
        }
    }
    for (const size_t r: region) {
        if (known_[r].lasting != lasting[r]) {
            known_.change(r).lasting = lasting[r];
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

// The types of the facts that the rule makes values of. They are declared as any other, so a journal and an image have them before the rows.
Expected<void> Machine::know_facts(const ee::Rule& rule)
{
    ee::Program more;
    const auto look = [&](const auto& self, const ee::ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (e->op == ExprOp::functor && e->name == "@pack" && ee::Program::is_fact_type(e->text) && !user_.records.contains(e->text)) {
            std::string_view name = std::string_view(e->text).substr(ee::Program::FACT.size() + 1);
            name.remove_prefix(name.starts_with('!'));
            if (const int r = user_.find_rel(name); r >= 0) {
                more.records.emplace(e->text, ee::Program::fact_fields(user_.rels[size_t(r)]));
            }
        }
        for (const auto& a: e->args) {
            self(self, a);
        }
        for (const auto& l: e->body) {
            self(self, l.cond);
            for (const auto& a: l.atom.args) {
                self(self, a);
            }
        }
    };
    for (const auto& a: rule.head.args) {
        look(look, a);
    }
    for (const auto& l: rule.body) {
        look(look, l.cond);
        for (const auto& a: l.atom.args) {
            look(look, a);
        }
    }
    return more.records.empty() ? Expected<void>{} : declare(more);
}

Expected<std::vector<Note>> Machine::add(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY_VOID(may_change());
    LOGOS_TRY_VOID(know_facts(rule));
    LOGOS_TRY(rule, plainly(std::move(rule), file));
    const Operation operation(*this);
    if (is_fact(rule)) {
        LOGOS_TRY_VOID(fact(rule, file, 1));
        return std::vector<Note>{};
    }
    std::string bytes = journal_ ? ee::pack(rule) : std::string();
    std::optional<ee::Rule> again = !blank_ && !taking_back_ ? std::optional(copy_of(rule)) : std::nullopt;
    auto notes = add_rule(std::move(rule), file);
    if (!notes && again && notes.error().message().contains(CIRCLE)) {
        LOGOS_TRY(const auto why, circle(std::move(*again), file));
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}", why);
    }
    if (notes) {
        if (tells()) {
            log_->rule(bytes, file, 1);
        }
        say({.rule = std::move(bytes), .file = file, .relation = {}, .row = {}, .weight = 1, .rows = {}});
    }
    return notes;
}

// Another machine with what is declared here, and no rule.
Expected<std::unique_ptr<Machine>> Machine::blank() const
{
    auto m = std::make_unique<Machine>();
    m->blank_ = true;
    ee::Program is;
    is.phases = phases_;
    is.records = user_.records;
    is.adts = user_.adts;
    is.types = user_.types;
    for (size_t r = OWN; r < user_.rels.size(); r++) {
        const ee::RelDecl& d = user_.rels[r];
        // The reader declares a state's dates, and all others that stand beside a relation come with it.
        const bool beside = d.name.contains(' ') ? !ee::is_dates(d.name) : d.name.starts_with("sys_");
        if (!beside || !ee::relations_with(d.name).empty()) {
            ee::RelDecl declared = d;
            declared.loc.text = 0;                  // the texts are not here
            is.add_rel(std::move(declared));
        }
    }
    LOGOS_TRY_VOID(m->declare(is));
    return m;
}

// What a rule is refused for is a row, if a text had it, and rests on the rules alone: the program has a rule at the place where it was read first, though that
// place may be gone, and what was asked of a relation on demand leaves rules in the circuit,
// and by them the circle is found at the place of another rule. So it is told by a machine that has the rules that may lie on it, in their order, and this one.
Expected<std::string> Machine::circle(ee::Rule rule, const std::string& file) const
{
    std::vector<std::vector<size_t>> reads(user_.rels.size()), read_by(user_.rels.size());
    const auto edge = [&](size_t head, size_t read) {
        reads[head].push_back(read);
        read_by[read].push_back(head);
    };
    for (const auto& [number, k]: kept_) {
        for (const auto& read: k.reads) {
            edge(k.head, read.relation);
        }
    }
    const int over = user_.find_rel(OVER);
    for (size_t r = 0; r < known_.size(); r++) {
        if (keyed(r) && over >= 0) {
            edge(r, size_t(over));
        }
    }
    LOGOS_TRY(const Looked looked, look_at(rule, file));
    const auto reached = [&](std::vector<size_t> todo, const std::vector<std::vector<size_t>>& to) {
        std::vector<uint8_t> is(user_.rels.size());
        while (!todo.empty()) {
            const size_t r = todo.back();
            todo.pop_back();
            if (!std::exchange(is[r], 1)) {
                todo.append_range(to[r]);
            }
        }
        return is;
    };
    std::vector<size_t> begin;
    for (const auto& read: looked.kept.reads) {
        begin.push_back(read.relation);
    }
    const auto down = reached(std::move(begin), reads), up = reached({looked.kept.head}, read_by);

    LOGOS_TRY(const auto m, blank());
    std::vector<std::tuple<std::string_view, uint32_t, uint32_t, std::string>> rules;
    for (const auto& [number, k]: kept_) {
        if (down[k.head] && up[k.head]) {
            LOGOS_TRY(auto text, bytes(number, k));
            const Where at = where(k);
            rules.emplace_back(files_[at.file], at.loc.line, at.loc.column, std::move(text));
        }
    }
    std::ranges::sort(rules);
    for (const auto& [at, line, column, text]: rules) {
        ee::Rule rule = ee::unpack(text);
        rule.loc = {line, column, 0};
        LOGOS_TRY(auto notes, m->add(std::move(rule), std::string(at)));
        (void)notes;
    }
    const auto st = m->add(std::move(rule), file);
    const std::string_view why = st ? std::string_view() : st.error().message();
    const size_t at = why.find(CIRCLE);
    if (at == why.npos) {
        return std::format("{}{} a negation or an aggregate", looked.place, CIRCLE);
    }
    // A line for each reading on the circle, that of this rule the first.
    const size_t lines = std::min(why.find('\n', at), why.size());
    const size_t own = why.find(std::format("({})", looked.place), lines);
    const size_t first = own == why.npos ? lines : why.rfind('\n', own);
    return std::format("{}{}{}{}", looked.place, why.substr(at, lines - at), why.substr(first), why.substr(lines, first - lines));
}

Expected<void> Machine::may_change() const
{
    return ok_ || taking_back_ ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
}

// Something was given: what was to come is not to come any more.
void Machine::say(Said s)
{
    if (quiet_) {
        return;
    }
    ahead_.clear();
    if (journal_) {
        s.rows = given_rows_.size();
        said_.push_back(std::move(s));
    }
}

Expected<std::vector<Note>> Machine::add_rule(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY(Looked looked, look_at(rule, file));
    Kept& k = looked.kept;
    k.file = file_id(file);
    const bool begins = kind(k.head) == RelKind::plain && known_[k.head].filled_by.empty();
    const auto phase = known_[k.head].phase;
    if (begins) {
        set_phase(k.head, k.phase);
        set_stage(k.head, k.phase);
    }
    std::vector<Entered> in;
    Marks marks;
    bool turned = false, grouped = false;
    std::vector<size_t> widened;                // relations that have a second side by this rule
    wished_.clear();
    const auto refused = [&](auto e) -> Expected<std::vector<Note>> {
        LOGOS_TRY_VOID(take_out(in));
        if (grouped) {
            LOGOS_TRY_VOID(regroup());
        }
        if (!widened.empty()) {
            LOGOS_TRY_VOID(have_sides(widened, false));
        }
        if (turned) {
            LOGOS_TRY_VOID(turn_to(marks));
        }
        unmake();
        LOGOS_TRY_VOID(unwished(std::exchange(wished_, {})));
        if (begins) {
            set_phase(k.head, phase);
            set_stage(k.head, 0);
        }
        unread_ = false;
        return std::unexpected(std::move(e));
    };
    First first;
    const uint64_t new_id = coming_ = again_ ? *again_ : last_ + 1;
    const auto all = [&]() -> Expected<void> {
        if (sided(rule)) {
            LOGOS_TRY_VOID(guard());
        }
        if (opens_) {
            const std::vector<size_t> more = widened_by(k);
            LOGOS_TRY_VOID(may_have_sides(rule, looked.place, more));
            if (!more.empty()) {
                LOGOS_TRY_VOID(have_sides(more, true));
                widened = more;
            }
        }
        if (circular(k.head) && std::ranges::any_of(k.reads, [&](const Kept::Read& r) { return circular(r.relation) && known_[r.relation].circle != known_[k.head].circle; })) {
            grouped = true;
            LOGOS_TRY_VOID(regroup(&k));
        }
        if (demands_) {
            marks = marks_with(k);
            LOGOS_TRY_VOID(ready(turned_by(marks)));
            turned = true;
            LOGOS_TRY_VOID(turn_to(marks));
            if (on_demand(k.head)) {
                // Nothing known, asked by nobody: what the circuit does not take is said now.
                LOGOS_TRY_VOID(form({k.head, 0, k.phase}));
            }
        }
        LOGOS_TRY_VOID(enter(rule, k.phase, file, new_id, 1, {}, first, &in));
        return fill_forms(&rule, &k, new_id, first, in);
    };
    if (auto st = all(); !st) {
        return refused(std::move(st.error()));
    }
    const RuleChange change = *first.change;
    std::vector<Note> notes;
    if (change.times > 1) {
        notes = std::move(first.notes);         // that it is there already
    }
    else {
        if (!looked.product.empty()) {
            notes.push_back({Note::product, std::format("{}: {}", looked.place, looked.product)});
        }
        for (const auto& r: k.reads) {
            if (r.relation != k.head && fillers(r.relation).empty() && !beside(r.relation)) {
                note(r.relation, false, looked.place, notes);
            }
        }
        if (known_[k.head].read_by.empty() && !k.has(k.head)) {
            note(beside(k.head).value_or(k.head), true, looked.place, notes);
        }
    }
    if (change.times > 1) {
        const uint64_t id = ours_.at(change.rule);
        auto all = places(kept_.at(id));
        all.push_back({k.file, k.loc});
        if (auto st = set_places(id, std::move(all)); !st) {
            return refused(std::move(st.error()));
        }
    }
    touched_since_ = true;
    if (journal_) {
        given_.push_back([bytes = ee::pack(rule), file, last = last_, first = change.times == 1, head = k.head, phase, wishes = wished_](Machine& m) -> Expected<void> {
            LOGOS_TRY_VOID(m.remove(ee::unpack(bytes), file));
            for (const uint64_t number: m.removed_) {
                m.program_.circuit().never(number);
            }
            LOGOS_TRY_VOID(m.unwished(wishes));
            m.set_phase(head, phase);               // of a relation without rules too: its rows went in that one
            if (first) {
                m.last_ = last;
            }
            return {};
        });
    }
    if (change.times > 1) {
        touched_ = ours_.at(change.rule);
        kept_.change(touched_).times = change.times;
        if (log_) {
            log_->rules().insert(touched_);
        }
        return notes;
    }
    if (auto st = answers(rule, k.phase, file, {}, 1); !st) {
        if (journal_) {
            given_.pop_back();
        }
        return refused(std::move(st.error()));
    }
    made_.clear();
    const uint64_t id = touched_ = again_ ? *std::exchange(again_, {}) : ++last_;
    k.bytes = ee::Few<char, 8>(ee::pack(rule));
    stir(id);
    enlist(id, k, std::move(looked.product));
    if (log_) {
        log_->rules().insert(id);
    }
    if (!known_[RULES].sights.empty()) {
        LOGOS_TRY(const Row row, described(id, k));
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, row, 1));
    }
    const bool last = !k.momentary && kind(k.head) == RelKind::plain;
    const bool begins_to = last && momentary(k.head);
    const size_t head = k.head;
    kept_.emplace(id, std::move(k));
    if (last) {
        known_.change(head).lasting++;
    }
    if (begins_to) {
        lasts({head});
    }
    return notes;
}

void Machine::enlist(uint64_t id, const Kept& k, std::string product)
{
    known_.change(k.head).filled_by.insert(id);
    suspect(k.head);
    if (!product.empty()) {
        products_.insert_or_assign(id, std::move(product));
    }
    for (const auto& read: k.reads) {
        const size_t r = read.relation;
        Known& of = known_.change(r);
        of.read_by.insert(id);
        suspect(r);
        of.readers[k.phase]++;
        if (read.rests) {
            of.rested_on_by.insert(id);
        }
        if (k.phase > 0 && (kind(r) == RelKind::state || kind(r) == RelKind::event)) {
            of.read_later.insert(id);
        }
        if (r >= OWN && (kind(r) == RelKind::event || kind(r) == RelKind::timer)) {
            of.matched_by.insert(id);
        }
    }
}

Expected<void> Machine::remove(ee::Rule rule, const std::string& file, bool own)
{
    LOGOS_TRY_VOID(may_change());
    LOGOS_TRY_VOID(know_facts(rule));
    LOGOS_TRY(rule, plainly(std::move(rule), file));
    const Operation operation(*this);
    if (is_fact(rule)) {
        return fact(rule, file, -1);
    }
    std::string bytes = journal_ ? ee::pack(rule) : std::string();
    LOGOS_TRY_VOID(remove_rule(std::move(rule), file, own));
    if (tells()) {
        log_->rule(bytes, file, -1);
    }
    say({.rule = std::move(bytes), .file = file, .relation = {}, .row = {}, .weight = -1, .rows = {}});
    return {};
}

void Machine::delist(uint64_t id, const Kept& k)
{
    known_.change(k.head).filled_by.erase(id);
    products_.erase(id);
    suspect(k.head);
    for (const auto& read: k.reads) {
        const size_t r = read.relation;
        Known& of = known_.change(r);
        of.read_by.erase(id);
        suspect(r);
        if (--of.readers[k.phase] == 0) {
            of.readers.erase(k.phase);
        }
        of.read_later.erase(id);
        of.matched_by.erase(id);
        of.rested_on_by.erase(id);
    }
}

void Machine::stir(uint64_t id)
{
    if (type_ && type_->machine().kept_.contains(id)) {
        stirred_.insert(id);
    }
}

Expected<void> Machine::remove_rule(ee::Rule rule, const std::string& file, bool own)
{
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
    if (!wish) {
        phase = known_[head].phase.value_or(phase);     // its text may name another: all rules of a relation have the same
    }
    if (!cuts_ && sided(rule)) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    if (rule.head.change == '-' && !known_[head].wishes.at(phase).out) {
        return make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column);
    }
    First first;
    removed_.clear();
    if (auto st = enter(rule, phase, file, 0, -1, {}, first); !st || !first.change) {
        return st && !first.change ? make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column)
                                   : std::move(st);
    }
    const RuleChange change = *first.change;
    const uint64_t id = first.id;
    const bool touched_since = std::exchange(touched_since_, true);
    const auto touched = std::exchange(touched_, id);
    if (log_) {
        log_->rules().insert(id);
    }
    // Back it goes, if its text cannot be told, or if it is another's.
    const auto stays = [&](Error why) -> Expected<void> {
        First back;
        const bool taking = std::exchange(taking_back_, true);
        auto st = enter(rule, phase, file, id, 1, {}, back);
        taking_back_ = taking;
        LOGOS_TRY_VOID(std::move(st));
        unread_ = false;
        touched_since_ = touched_since;
        touched_ = touched;
        return std::unexpected(std::move(why));
    };
    // Which of them goes: the one that was read there; one of that file; the last that no text of sys_program has; the last.
    auto all = places(kept_.at(id));
    const auto in_file = [&](const Where& w) { return files_[w.file] == file; };
    auto goes = std::ranges::find_if(all, [&](const Where& w) { return in_file(w) && w.loc.line == rule.loc.line && w.loc.column == rule.loc.column; });
    if (goes == all.end()) {
        goes = std::ranges::find_if(all, in_file);
    }
    if (goes == all.end()) {
        if (own) {
            return stays(make_error(ErrorCode::NOT_FOUND, "{}:{}:{}: there is no such rule", file, rule.loc.line, rule.loc.column));
        }
        const auto last = std::ranges::find_last_if(all, [&](const Where& w) { return ee::text_in(files_[w.file]).empty(); });
        goes = last.empty() ? all.end() - 1 : last.begin();
    }
    if (change.times > 0) {
        const Where gone = *goes;
        all.erase(goes);
        if (auto st = set_places(id, std::move(all)); !st) {
            return stays(std::move(st.error()));
        }
        kept_.change(id).times = change.times;
        if (journal_) {
            ee::Rule again = std::move(rule);
            again.phase = phases_[kept_.at(id).phase];      // the text may have named another
            again.loc = gone.loc;
            given_.push_back([bytes = ee::pack(again), file = files_[gone.file]](Machine& m) -> Expected<void> {
                LOGOS_TRY(const auto notes, m.add(ee::unpack(bytes), file));
                (void)notes;
                return {};
            });
        }
        return {};
    }
    auto text = bytes(id, kept_.at(id));
    if (!text) {
        return stays(std::move(text.error()));
    }
    const ee::Rule was = ee::unpack(*text);
    Kept k = std::move(*kept_.extract(id));
    k.bytes = ee::Few<char, 8>(*text);
    if (journal_) {
        given_.push_back([bytes = std::move(*text), file = files_[k.file], id, at = all[0], numbers = std::move(removed_)](Machine& m) -> Expected<void> {
            m.again_ = id;
            LOGOS_TRY(const auto notes, m.add(ee::unpack(bytes), file));
            (void)notes;
            LOGOS_TRY_VOID(m.set_places(id, {at}));
            for (const uint64_t number: numbers) {
                if (!m.ours_.contains(number)) {
                    m.gone_.emplace(number, id);        // the rows of then have it
                    m.moved_.insert(id);
                }
            }
            return {};
        });
    }
    LOGOS_TRY_VOID(answers(was, k.phase, files_[k.file], {}, -1));
    if (!known_[RULES].sights.empty()) {
        LOGOS_TRY(const Row row, described(id, k));
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, row, -1));
    }
    delist(id, k);
    if (kind(k.head) == RelKind::plain && known_[k.head].filled_by.empty()) {
        // Whoever asks for its absence need not wait for its phase.
        set_stage(k.head, 0);
    }
    if (!k.momentary && kind(k.head) == RelKind::plain) {
        known_.change(k.head).lasting--;
        settle(k.head);
    }
    if (demands_ && kind(k.head) == RelKind::plain) {
        Marks marks = marks_without(k.head);
        LOGOS_TRY_VOID(turn_to(marks));
        std::vector<Entered> in;
        First none;
        LOGOS_TRY_VOID(fill_forms(nullptr, nullptr, 0, none, in));
        made_.clear();
    }
    if (const auto one = narrowed_at(k.head); !one.empty()) {
        LOGOS_TRY_VOID(have_sides(one, false));
    }
    if (circular(k.head) && std::ranges::any_of(k.reads, [&](const Kept::Read& r) { return r.relation != k.head && known_[r.relation].circle == known_[k.head].circle; })) {
        LOGOS_TRY_VOID(regroup());
    }
    return {};
}

Expected<void> Machine::remove(uint64_t number)
{
    const Kept* const k = kept_.get(number);
    if (!k) {
        return make_error(ErrorCode::NOT_FOUND, "there is no rule {}", number);
    }
    LOGOS_TRY(auto rule, read(number, *k));
    const Where at = where(*k);
    rule.loc = at.loc;
    return remove(std::move(rule), std::string(files_[at.file]));
}

Expected<std::vector<Note>> Machine::check(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY_VOID(may_change());
    LOGOS_TRY_VOID(know_facts(rule));
    LOGOS_TRY(rule, plainly(std::move(rule), file));
    const Operation operation(*this);
    if (is_fact(rule)) {
        ee::Rule c = copy_of(rule);
        LOGOS_TRY_VOID(ee::check_rule(user_, c, file));
        return std::vector<Note>{};
    }
    const bool touched = touched_since_;
    const size_t given = given_.size();
    const uint64_t last = last_;
    LOGOS_TRY(auto notes, add_rule(copy_of(rule), file));
    const Wishes wishes = std::exchange(wished_, {});
    LOGOS_TRY_VOID(remove_rule(std::move(rule), file));
    LOGOS_TRY_VOID(unwished(wishes));
    given_.resize(given);
    last_ = last;
    touched_since_ = touched;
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

// ---- A program that its rules change (docs/deem-program-design.md)

Machine::Waited Machine::texts_waiting() const
{
    Waited out;
    const bool texts = program_texts_ && !has_[*program_texts_].pending.empty(), budgets = row_budgets_ && !has_[*row_budgets_].pending.empty();
    if (program_texts_ && (texts || budgets)) {
        for (size_t r = *program_texts_; r < *program_texts_ + 4; r++) {
            out.emplace_back(r, has_[r].pending);
        }
    }
    if (budgets) {
        out.emplace_back(*row_budgets_, has_[*row_budgets_].pending);
    }
    return out;
}

// As calls from outside would do it, and a part of the step: neither the record nor what forward() makes again has it, for the step does it once more.
Expected<void> Machine::rewrite()
{
    const bool texts = program_texts_ && !has_[*program_texts_].pending.empty(), budgets = row_budgets_ && !has_[*row_budgets_].pending.empty();
    if (!texts && !budgets) {
        return {};
    }
    const bool part = std::exchange(part_, true), quiet = std::exchange(quiet_, true), journal = std::exchange(journal_, true);
    auto st = texts ? change_texts() : Expected<void>{};
    if (st && budgets) {
        st = change_budgets();                      // after them: a budget can be for what a text declares
    }
    journal_ = journal;
    quiet_ = quiet;
    part_ = part;
    return st;
}

Expected<std::pair<size_t, Machine::Row>> Machine::say_of(size_t relation, const Row& row, size_t event, const std::string& what)
{
    const std::vector<std::optional<Word>> cells(row.begin(), row.end());
    LOGOS_TRY(const Word fact, fact_of(relation, cells));
    return std::pair{event, Row{fact, symbols().intern(what)}};
}

std::string Machine::no_budget(const std::string& name, const ee::RelDecl* r)
{
    if (r && r->demand) {
        return std::format("'{}' is on demand: what is asked of it is asked whole, without a budget", name);
    }
    // What the machine keeps beside a relation has a name of two words.
    const bool own = r && (r->name == "now" || r->name.starts_with("sys_")), none = !r || r->name.contains(' ');
    return !none && !own && r->is == RelKind::plain ? "" : std::format("a budget is for a relation that rules derive, and '{}' is {}", name, none ? "not declared" : own ? "the machine's own" : word_for(r->is));
}

// Or why it cannot be so many.
std::string Machine::no_levels(const ee::RelDecl& of, int64_t levels)
{
    if (levels < 1) {
        return std::format("a budget is a number of levels, 1 or more, not {}", levels);
    }
    if (of.circular && levels < int64_t(LEAST_ROUNDS)) {
        return std::format("'{}' is circular, and that is told by two rounds: a budget of {} at least, not {}", of.name, LEAST_ROUNDS, levels);
    }
    return !of.circular || levels <= int64_t(MOST_ROUNDS) ? ""
           : std::format("'{}' is circular, and each round of it is a copy of its rows: a budget of {} at most, not {}", of.name, MOST_ROUNDS, levels);
}

std::optional<size_t> Machine::levels_of(size_t relation, bool coming)
{
    Circuit& c = program_.circuit();
    std::optional<size_t> levels;
    if (row_budgets_) {
        const auto& pending = has_[*row_budgets_].pending;
        const Word of = symbols().intern(name(relation));
        const auto take = [&](std::span<const Word> row) {
            const auto n = size_t(flow::int_of_word(row[1]));
            levels = levels ? std::min(*levels, n) : n;
        };
        c.rows(known_[*row_budgets_].base, std::vector<std::optional<Word>>{of, std::nullopt}, [&](std::span<const Word> row) {
            if (!coming || !pending.contains(Row(row.begin(), row.end()))) {
                take(row);
            }
        });
        for (const auto& [row, on]: pending) {
            if (coming && on && row[0] == of && no_levels(user_.rels[relation], flow::int_of_word(row[1])).empty()) {     // another is refused, and waits till all is done
                take(row);
            }
        }
    }
    return levels ? levels : known_[relation].budget;
}

Expected<void> Machine::set_levels(size_t relation, bool coming)
{
    if (circular(relation)) {
        return regroup(nullptr, coming);
    }
    Circuit& c = program_.circuit();
    const Known& k = known_[relation];
    const std::optional<size_t> levels = levels_of(relation, coming);
    LOGOS_TRY_VOID(c.set_budget(k.base, levels));
    return k.may ? c.set_budget(*k.may, levels) : Expected<void>{};
}

Expected<void> Machine::tell_left_out()
{
    const int refused = user_.find_rel(TOLD[4]);
    if (refused < 0) {
        return {};
    }
    for (const LeftOut& x: program_.circuit().left_out()) {
        const int r = user_.find_rel(inner_name(x.relation));
        if (r < 0) {
            continue;                           // what is on demand has forms, and no fact names a row of one
        }
        const std::string why = x.why == LeftOut::better ? "it is better than what it rests on: no step may make better what is kept as the least or the greatest"
                                : x.why == LeftOut::too_far ? std::format("its number is out of bounds: what is kept as the least or the greatest is less than {} either way", int64_t{1} << 46)
                                                            : "it is more than 65535 steps away from where its number was reached";
        LOGOS_TRY(auto told, say_of(size_t(r), x.row, size_t(refused), why));
        held(told.first).pending.emplace(std::move(told.second), true);
    }
    return {};
}

Expected<void> Machine::change_budgets()
{
    const size_t budgets = *row_budgets_;
    const int refused = user_.find_rel(TOLD[4]);
    std::set<size_t> changed;
    std::vector<Row> no;
    std::vector<std::pair<size_t, Row>> told;
    for (const Row& row: has_[budgets].pending | std::views::keys) {
        const std::string name(symbols().text(row[0]));
        const int r = user_.find_rel(name);
        std::string why = no_budget(name, r < 0 ? nullptr : &user_.rels[size_t(r)]);
        if (why.empty()) {
            why = no_levels(user_.rels[size_t(r)], flow::int_of_word(row[1]));
        }
        if (why.empty()) {
            changed.insert(size_t(r));
            continue;
        }
        no.push_back(row);
        if (refused >= 0) {
            LOGOS_TRY(told.emplace_back(), say_of(budgets, row, size_t(refused), why));
        }
    }
    for (const size_t r: changed) {
        // By the rows that there are then, and by what the program says itself by then.
        given_.push_back([r](Machine& m) { return m.set_levels(r, false); });
        LOGOS_TRY_VOID(set_levels(r, true));
    }
    for (const Row& row: no) {
        held(budgets).pending.erase(row);
    }
    for (auto& [relation, row]: told) {
        held(relation).pending.emplace(std::move(row), true);
    }
    return {};
}

// Those that go, then those that come. A name changes whole or not at all: is its new text refused, the old one stays, and all is done again with it there,
// for another text may have come by its absence.
Expected<void> Machine::change_texts()
{
    // An error of the text. All others are the step's: where the rules are kept could not be read, or a limit was met.
    const auto says_no = [&](const Error& e) {
        const ErrorCode is = error_code(e);
        return ok_ && (is == ErrorCode::INVALID_ARGUMENT || is == ErrorCode::PARSE_ERROR || is == ErrorCode::UNSUPPORTED);
    };
    struct Text {
        std::string name, text;
        Row row;
        auto operator<=>(const Text&) const = default;
    };
    const size_t texts = *program_texts_, before = given_.size();
    std::vector<Text> go, come;
    std::map<Word, size_t> of;                          // how many texts a name is to have
    for (const auto& [row, on]: has_[texts].pending) {
        (on ? come : go).push_back({std::string(symbols().text(row[0])), std::string(symbols().text(row[1])), row});
        of[row[0]] += on;
    }
    for (auto& [name, n]: of) {
        program_.circuit().rows(known_[texts].base, std::vector<std::optional<Word>>{name, std::nullopt},
                                [&](auto row) { n += !has_[texts].pending.contains(Row(row.begin(), row.end())); });
    }
    std::ranges::sort(come);                            // the rules get their numbers in this order
    std::map<Text, std::string> stay, refused;          // of names that stay as they are, and in this round
    std::set<Word> names;                               // that stay
    std::vector<std::pair<const Text*, std::string>> notes;
    for (const Text& t: come) {
        if (const size_t n = of.at(t.row[0]); n > 1) {
            stay.emplace(t, std::format("'{}' would have {} texts: take the one that is there away in the same step", t.name, n));
            names.insert(t.row[0]);
        }
    }
    for (bool again = true; std::exchange(again, false);) {
        LOGOS_TRY_VOID(undo(before));
        refused.clear();
        notes.clear();
        const auto refuse = [&](const Text& t, size_t left, const Error& why) -> Expected<void> {
            const bool one = std::ranges::none_of(go, [&](const Text& g) { return g.row[0] == t.row[0]; });
            (one ? refused : stay).emplace(t, why.message());
            if (one) {
                return undo(left);
            }
            names.insert(t.row[0]);
            again = true;
            return {};
        };
        for (const Text& t: go) {
            if (again || names.contains(t.row[0])) {
                continue;
            }
            if (auto gone = take_text(t.name, t.text); !gone) {
                if (!says_no(gone.error())) {
                    return gone;
                }
                LOGOS_TRY_VOID(refuse(t, 0, gone.error()));
            }
        }
        for (const Text& t: come) {
            if (again || names.contains(t.row[0])) {
                continue;
            }
            const size_t left = given_.size();
            if (auto more = put_text(t.name, t.text); more) {
                for (Note& n: *more) {
                    notes.emplace_back(&t, std::move(n.text));
                }
            }
            else if (!says_no(more.error())) {
                return std::unexpected(std::move(more.error()));
            }
            else {
                LOGOS_TRY_VOID(refuse(t, left, more.error()));
            }
        }
    }
    std::vector<std::pair<size_t, Row>> told;
    refused.merge(stay);
    for (const auto& [t, why]: refused) {
        LOGOS_TRY(told.emplace_back(), say_of(texts, t.row, texts + 2, why));
    }
    for (const auto& [t, note]: notes) {
        LOGOS_TRY(told.emplace_back(), say_of(texts, t->row, texts + 3, note));
    }
    // Nothing fails from here on: till now all that was given waits as it did.
    for (const auto& [t, why]: refused) {
        held(texts).pending.erase(t.row);
    }
    std::erase_if(held(texts).pending, [&](const auto& p) { return names.contains(p.first[0]); });
    for (auto& [relation, row]: told) {
        held(relation).pending.emplace(std::move(row), true);
    }
    return {};
}

Expected<void> Machine::take_text(const std::string& name, std::string_view text)
{
    LOGOS_TRY(auto p, read_text(name, text));
    for (auto& r: p.rules) {
        const std::string file = p.file_of(r.loc);
        if (auto gone = remove(std::move(r), file, true); !gone && error_code(gone.error()) != ErrorCode::NOT_FOUND) {
            return std::unexpected(std::move(gone.error()));                    // of one that is not there somebody has taken it out by its number
        }
    }
    return {};
}

Expected<ee::Program> Machine::read_text(const std::string& name, std::string_view text) const
{
    if (!reader_) {
        return make_error(ErrorCode::UNSUPPORTED, "nobody here reads the texts of rules: 'sys_program' stays as it is");
    }
    LOGOS_TRY(auto p, reader_(text, "{" + name + "}", user_));
    for (std::string& file: p.texts) {
        file = p.file + "/" + file;                 // of the library: it came with this text
    }
    return p;
}

Expected<std::vector<Note>> Machine::put_text(const std::string& name, std::string_view text)
{
    LOGOS_TRY(auto p, read_text(name, text));
    const auto refused = [&](ee::Loc at, const std::string& why) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}", p.file_of(at), at.line, at.column, why);
    };
    if (p.rules.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{{{}}}: there is no rule in it", name);
    }
    if (!p.budgets.empty()) {
        return refused(p.budgets[0].loc, std::format("a budget stays when a text goes: a rule sets one by `+sys_budget(\"{}\", {})`", p.budgets[0].rel, p.budgets[0].levels));
    }
    // An instance stays declared when its text goes. It is there while a rule fills what its own rules fill.
    for (const auto& [name, at]: p.again) {
        for (const auto& r: p.rules) {
            const int head = r.head.rel.starts_with(name + ".") ? user_.find_rel(r.head.rel) : -1;
            if (head >= 0 && !fillers(size_t(head)).empty()) {
                return refused(at, ee::instance_there(name));
            }
        }
    }
    // What was declared stays when a text goes, so one that comes again declares it again.
    const auto rels = std::exchange(p.rels, {});
    p.by_name.clear();
    for (const ee::RelDecl& r: rels) {
        const int was = user_.find_rel(r.name);
        if (was < 0) {
            p.add_rel(r);
        }
        else if (ee::same_declaration(user_.rels[size_t(was)], r)) {
            continue;
        }
        else {
            return refused(r.loc, std::format("relation '{}' is declared already, and otherwise", r.name));
        }
    }
    if (!rels.empty()) {
        // What is declared stays, so what can be wrong with the rules by themselves is looked for before. Also if all is declared from the last time: a
        // text is refused for the same reason then.
        LOGOS_TRY(const auto tried, blank());
        LOGOS_TRY_VOID(tried->declare(p));
        for (const ee::Rule& r: p.rules) {
            const std::string& file = p.file_of(r.loc);
            LOGOS_TRY_VOID(tried->know_facts(r));
            LOGOS_TRY(const ee::Rule plain, tried->plainly(copy_of(r), file));
            LOGOS_TRY_VOID(tried->look_at(plain, file));
        }
    }
    LOGOS_TRY_VOID(declare(p));
    std::vector<Note> notes;
    for (ee::Rule& r: p.rules) {
        if (is_fact(r)) {
            return refused(r.loc, std::format("a text has rules, and '{0}' is {1}: a row of it is wished for, `+{0}(..)`", r.head.rel, word_for(kind(size_t(user_.find_rel(r.head.rel))))));
        }
        const std::string file = p.file_of(r.loc);
        LOGOS_TRY(auto more, add(std::move(r), file));
        std::ranges::move(more, std::back_inserter(notes));
    }
    // Of what the text itself fills and reads.
    std::erase_if(notes, [&](const Note& n) { return !holds(n); });
    return notes;
}

// ---- Steps

Expected<void> Machine::change(size_t relation, std::span<const Word> given, int weight)
{
    LOGOS_TRY_VOID(change_row(relation, given, weight));
    if (tells()) {
        log_->row(user_, symbols(), records(), relation, given, weight);
    }
    return {};
}

// With a journal: what was to come of a row of a state, an event or a timer, so that it can be so again.
void Machine::remember_pending(size_t relation, const Row& row)
{
    if (!journal_) {
        return;
    }
    const auto& pending = has_[relation].pending;
    const auto it = pending.find(row);
    const bool timer = kind(relation) == RelKind::timer;
    given_.push_back([relation, row, was = it == pending.end() ? std::optional<bool>() : it->second,
                      set = timer && timers_.contains({flow::int_of_word(row[0]), {relation, row}}), timer, looked = has_[relation].taken_back.contains(row)](Machine& m) -> Expected<void> {
        Holds& h = m.held(relation);
        h.pending.erase(row);
        if (was) {
            h.pending.emplace(row, *was);
        }
        if (!looked) {
            h.taken_back.erase(row);
        }
        if (timer) {
            const std::pair at{flow::int_of_word(row[0]), std::pair{relation, row}};
            m.set_timer(at, set);
        }
        return {};
    });
}

void Machine::change_state(size_t relation, const Row& row, bool on)
{
    Holds& h = held(relation);
    if (program_.circuit().contains(known_[relation].base, row) != on) {
        h.pending[row] = on;
    }
    else if (h.pending.erase(row)) {
        h.taken_back.insert(row);
    }
}

Expected<void> Machine::change_row(size_t relation, std::span<const Word> given, int weight)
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
    if (on_demand(relation)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "'{}' is on demand: it has the rows that rules derive, and none from outside", name(relation));
    }
    if (keyed(relation) || beside(relation)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "'{}' has the rows that rules derive, and none from outside", told(relation));
    }
    const Known& k = known_[relation];
    const Row row(given.begin(), given.end());
    const bool on = weight > 0;
    if (trace_ && on && !k.outside && kind(relation) != RelKind::plain) {
        known_.change(relation).outside = true;
        if (journal_) {
            given_.push_back([relation](Machine& m) -> Expected<void> {
                m.known_.change(relation).outside = false;
                return {};
            });
        }
    }
    fed_ = true;
    if (kind(relation) != RelKind::plain) {
        remember_pending(relation, row);
    }
    if (kind(relation) != RelKind::plain) {
        say({.rule = {}, .file = {}, .relation = relation, .row = row, .weight = weight, .rows = {}});
    }
    switch (kind(relation)) {
        case RelKind::plain:
            if (!k.given) {
                LOGOS_TRY_VOID(may_last(relation, "given from outside,"));
                const bool was = momentary(relation);
                known_.change(relation).given = true;
                if (was) {
                    lasts({relation});
                }
                if (journal_) {
                    given_.push_back([relation](Machine& m) -> Expected<void> {
                        m.known_.change(relation).given = false;
                        m.settle(relation);
                        return {};
                    });
                }
            }
            ahead_.clear();
            if (journal_) {
                given_rows_.insert(given_rows_.end(), {relation, Word(int64_t(weight))});
                given_rows_.insert(given_rows_.end(), given.begin(), given.end());
            }
            touched_since_ = true;
            return program_.circuit().change(known_[relation].base, given, weight);
        case RelKind::state:
            change_state(relation, row, on);
            if (const auto s = pair_of(relation)) {
                // Whatever is said of an open state's row, the opposite is not known any more.
                const size_t other = relation == *s ? *s + 1 : *s;
                remember_pending(other, row);
                change_state(other, row, false);
            }
            return {};
        case RelKind::timer:
            if (on) {
                set_timer({flow::int_of_word(row[0]), {relation, row}}, true);
            }
            else {
                set_timer({flow::int_of_word(row[0]), {relation, row}}, false);
            }
            held(relation).pending[row] = on;
            return {};
        default:
            if (on) {
                held(relation).pending[row] = true;
            }
            else {
                held(relation).pending.erase(row);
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
    // What each phase saw last. Most watches are as a step leaves them, and then it is the changes that they have not seen.
    const auto as_left = [](const Watch& w) { return !w.begins_as && !w.began && !w.compare; };
    std::vector<size_t> others;
    for (const auto& [inner, w]: watches_.own()) {
        if (!as_left(w)) {
            others.push_back(inner);
        }
    }
    c.changed([&](size_t inner) {
        if (const Watch* const w = watches_.get(inner); w && as_left(*w)) {
            c.changes(inner, [&](auto row, int64_t by) { give(w->before, row, by > 0 ? 1 : -1); });
        }
    });
    for (const size_t inner: others) {
        Watch& w = watches_.change(inner);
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
            w.compare = false;
            if (st) {
                if (auto seen = see(inner, w); !seen) {
                    st = std::unexpected(std::move(seen.error()));
                }
            }
        }
    }
    fresh_.clear();
    unfilled_.clear();
    held(NOW).pending = {{Row{flow::word_of_int(time)}, true}};
    while (!timers_.empty() && timers_.begin()->first <= time) {
        if (before_) {
            before_->timers.push_back(*timers_.begin());
        }
        const auto [relation, row] = timers_.begin()->second;
        set_timer(Timer(*timers_.begin()), false);
        Holds& h = held(relation);
        h.pending[row] = false;
        give(known_[relation].base, row, 1);
        h.due.push_back(row);
    }
    for (size_t r = 0; r < OWN; r++) {
        for (const auto& [to, inner]: known_[r].sights) {
            for (size_t of = to; st && of < has_[r].latest.size(); of++) {
                st = show(r, to, of);
            }
        }
    }
    for (const size_t r: busy_) {
        const Known& k = known_[r];
        // The dates of what rules wished in the step before, those that this one is given for have its time.
        const auto dates = dates_of(r);
        const std::map<Row, bool> own = dates && !has_[*dates].pending.empty() ? std::exchange(has_.change(*dates).pending, {}) : std::map<Row, bool>();
        Holds& h = has_.change(r);
        if (kind(r) == RelKind::event || kind(r) == RelKind::timer) {
            for (const Row& row: std::exchange(h.alive, std::exchange(h.due, {}))) {
                give(k.base, row, -1);
            }
        }
        for (const auto& [row, on]: std::exchange(h.pending, {})) {
            if (kind(r) == RelKind::timer) {
                if (c.contains(*k.waits, row) != on) {
                    give(*k.waits, row, on ? 1 : -1);
                }
                continue;
            }
            if (dates && st) {
                const auto by_rule = own.lower_bound(row);
                st = by_rule != own.end() && std::ranges::equal(row, std::span(by_rule->first).first(row.size())) ? date(r, by_rule->first, on)
                                                                                                                     : date(r, dated(row, time, false), on);
            }
            give(k.base, row, on ? 1 : -1);
            if (kind(r) == RelKind::event) {
                h.alive.push_back(row);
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
    // Those that something was wished of, and the states that changed. What was wished and still is, as an event at each step, was before.
    c.changed([&](size_t inner) {
        if (const auto* const wish = wish_of_.get(inner)) {
            held(wish->second);
        }
        else if (const Named* const n = named_.get(inner); n && known_[n->relation].base == inner && kind(n->relation) == RelKind::state) {
            held(n->relation);
        }
    });
    for (size_t i = 0; i < busy_.size(); i++) {         // dates of a state may be new there
        const size_t r = busy_[i];
        const Known& k = known_[r];
        if (k.wishes.empty() || kind(r) == RelKind::action) {
            continue;
        }
        Holds& h = has_.change(r);
        const auto wrote = [&] {
            if (trace_ && r != *trace_ && !known_[r].written) {
                known_.change(r).written = true;
                if (before_) {
                    before_->written.push_back(r);
                }
            }
        };
        if (kind(r) == RelKind::state) {
            std::set<Row> changed = std::exchange(h.taken_back, {});
            const auto look = [&](size_t inner) { c.changes(inner, [&](auto row, int64_t) { changed.emplace(row.begin(), row.end()); }); };
            // Not at the versions' changes: one that is new says nothing of a row that it never had.
            look(k.base);
            for (const auto& [phase, wish]: k.wishes) {
                look(wish.in);
                look(*wish.out);
            }
            for (const Row& row: changed) {
                if (const bool on = there_after(k, row); on != c.contains(k.base, row)) {
                    h.pending[row] = on;
                    if (on) {
                        wrote();
                    }
                }
            }
            if (const auto dates = dates_of(r)) {
                std::map<Row, bool> own;
                for (const Row& row: h.pending | std::views::keys) {
                    own.emplace(dated(row, *time_, true), true);
                }
                held(*dates).pending = std::move(own);
            }
            continue;
        }
        for (const auto& [phase, wish]: k.wishes) {
            if (kind(r) == RelKind::event) {
                if (phase + 1 == phases_.size() && r != trace_ && r != suppose_ && !is_would(r)) {
                    c.rows(wish.in, [&](auto row) {
                        h.pending[Row(row.begin(), row.end())] = true;
                        wrote();
                    });
                }
                continue;
            }
            const auto set = [&](size_t inner, bool on) {
                c.rows(inner, [&](auto words) {
                    const Row row(words.begin(), words.end());
                    const std::pair at{flow::int_of_word(row[0]), std::pair{r, row}};
                    if (timers_.contains(at) != on) {
                        set_timer(at, on);
                        if (before_) {
                            before_->wished.emplace_back(on, at);
                        }
                    }
                    h.pending[row] = on;
                    if (on) {
                        wrote();
                    }
                });
            };
            set(*wish.out, false);
            set(wish.in, true);
        }
    }
}

// What the rules of a step ask to suppose is its work too. An error in it takes the step back whole, as one in the step itself does. So do the
// machine's limits: an answer that told of them would be another one in a machine that is opened again, since limits are not in the record.
Expected<void> Machine::step(int64_t time)
{
    if (!suppose_ || supposing_ || !journal_ || !ok_) {
        return one_step(time);
    }
    const bool part = std::exchange(part_, true);
    LOGOS_TRY_VOID(suppose());
    part_ = part;
    auto st = one_step(time);
    if (!ok_) {
        return st;
    }
    part_ = true;
    auto why = std::move(diagnosis_);
    auto end = st ? keep() : drop();
    diagnosis_ = std::move(why);
    part_ = part;
    LOGOS_TRY_VOID(std::move(end));
    return st;
}
Expected<void> Machine::one_step(int64_t time)
{
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    diagnosis_.reset();
    if (time_ && time < *time_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a step at {} after one at {}: time does not go back", time, *time_);
    }
    const Waited waited = texts_waiting();
    rewritten_ = given_.size();
    const bool touched_since = touched_since_;          // by what was given, and not by the step's own changes of the program
    const uint64_t touched = touched_;
    const Operation operation(*this);                   // a rule whose text was read for the change is put back without reading it again
    const auto as_given = [&]() -> Expected<void> {
        if (auto st = undo(rewritten_); !st) {
            ok_ = false;
            return st;
        }
        touched_since_ = touched_since;
        touched_ = touched;
        return {};
    };
    if (auto st = rewrite(); !st) {
        if (ok_) {
            LOGOS_TRY_VOID(as_given());
        }
        return st;
    }
    ok_ = false;
    if (journal_) {
        remember(waited);
    }
    if (auto st = make(time); !st) {
        Circuit& c = program_.circuit();
        if (before_ && c.drop()) {
            if (c.diagnosis() && error_code(st.error()) == ErrorCode::REFUSED) {
                diagnosis_ = in_terms(*c.diagnosis());
            }
            recall();
            ok_ = true;
            LOGOS_TRY_VOID(as_given());
        }
        return st;
    }
    const auto was = std::exchange(time_, time);
    collect();
    if (auto st = tell_left_out(); !st) {
        ok_ = false;
        return st;
    }
    if (trace_ && !supposing_) {
        if (auto st = trace(); !st) {
            ok_ = false;
            return st;
        }
    }
    if (history_ || !marks_.empty() || log_) {
        to_history(was, touched_since);
    }
    before_.reset();
    given_.clear();
    given_rows_.clear();
    said_.clear();
    ahead_.clear();
    touched_since_ = given_in_part_ = false;
    gone_.clear();
    moved_.clear();
    ok_ = true;
    const uint64_t rows = program_.circuit().stats().rows;
    spent_ = supposing_ ? spent_ + rows : rows;
    if (suppose_ && !supposing_) {
        if (auto st = suppose_asked(); !st) {
            ok_ = ok_ && journal_;                  // step() goes back over it
            return st;
        }
    }
    if (tells()) {
        log_->step(time, rows);                     // the supposed ones have told of theirs
    }
    return {};
}

Expected<void> Machine::begin(int64_t time)
{
    if (time_ || history_ || limits_ || !marks_.empty() || !ok_) {
        return make_error(ErrorCode::CONFLICT, "a machine begins with another's rows before any step, and with no history, limits or supposition");
    }
    if (auto st = rewrite(); !st) {
        ok_ = false;
        return st;
    }
    ok_ = false;
    Circuit& c = program_.circuit();
    c.set_history(false);                           // nothing before the step below can be gone back over
    for (const size_t r: busy_) {
        if (kind(r) == RelKind::state) {
            for (const auto& [row, on]: std::exchange(has_.change(r).pending, {})) {
                if (dates_of(r)) {
                    LOGOS_TRY_VOID(date(r, dated(row, time, false), on));
                }
                LOGOS_TRY_VOID(c.change(known_[r].base, row, on ? 1 : -1));
            }
        }
    }
    // The circuit alone, till each phase has seen all that there is. What was news to a rule in one round made rows that go in the next, and those that
    // rest on them after it; the rules' order within a step is the bound.
    std::vector<size_t> watches;
    for (const auto& [inner, w]: watches_) {
        watches.push_back(inner);
    }
    constexpr size_t MOST = 1000;
    for (size_t round = 0;; round++) {
        if (round == MOST) {
            return make_error(ErrorCode::REFUSED, "the rules do not come to rest with the rows that the machine begins with");
        }
        do {
            LOGOS_TRY_VOID(c.step());
        } while (!c.finished());
        bool rests = true;
        for (const size_t inner: watches) {
            Watch& w = watches_.change(inner);
            w.begins_as.reset();
            w.through.clear();
            w.began.reset();
            w.compare = true;
            LOGOS_TRY(const bool same, see(inner, w));
            rests = rests && same;
        }
        if (rests) {
            break;
        }
    }
    // What is wished of the states is no news to the step, which looks at them because of this.
    for (size_t r = 0; r < known_.size(); r++) {
        if (kind(r) != RelKind::state) {
            continue;
        }
        for (const auto& [phase, wish]: known_[r].wishes) {
            for (const size_t inner: {wish.in, *wish.out}) {
                c.rows(inner, [&](auto row) { held(r).taken_back.emplace(row.begin(), row.end()); });
            }
        }
    }
    fresh_.clear();
    given_.clear();
    given_rows_.clear();
    said_.clear();
    ahead_.clear();
    touched_since_ = given_in_part_ = false;
    keep_journal();
    ok_ = true;
    LOGOS_TRY_VOID(step(time));
    if (log_) {
        log_->need_image();                         // the record knows of steps alone
    }
    return {};
}

Machine::Row Machine::dated(const Row& row, int64_t time, bool own)
{
    Row with = row;
    with.push_back(flow::word_of_int(time));
    with.push_back(symbols().intern(SEATS[own ? 0 : 1]));
    return with;
}
// A row of a dated state comes with its date as a step begins, or goes with whatever date it has.
Expected<void> Machine::date(size_t relation, const Row& with, bool on)
{
    Circuit& c = program_.circuit();
    const size_t inner = known_[*dates_of(relation)].base;
    if (on) {
        return c.change(inner, with, 1);
    }
    std::vector<Row> went;
    c.rows(inner, std::vector<std::optional<Word>>(with.begin(), with.end() - 2), [&](auto is) { went.emplace_back(is.begin(), is.end()); });
    for (const Row& with: went) {
        LOGOS_TRY_VOID(c.change(inner, with, -1));
    }
    return {};
}

// What the phases saw last of a watched relation is what it has now. Whether it was so.
Expected<bool> Machine::see(size_t inner, const Watch& w)
{
    Circuit& c = program_.circuit();
    std::set<Row> was;
    std::vector<Row> came;
    c.rows(w.before, [&](auto row) { was.emplace(row.begin(), row.end()); });
    c.rows(inner, [&](auto row) {
        if (Row r(row.begin(), row.end()); !was.erase(r)) {
            came.push_back(std::move(r));
        }
    });
    for (const Row& row: came) {
        LOGOS_TRY_VOID(c.change(w.before, row, 1));
    }
    for (const Row& row: was) {
        LOGOS_TRY_VOID(c.change(w.before, row, -1));
    }
    return came.empty() && was.empty();
}

Expected<void> Machine::make(int64_t time)
{
    program_.circuit().hold();
    LOGOS_TRY_VOID(feed(time));
    if (looks_ || cuts_) {
        Circuit& c = program_.circuit();
        LOGOS_TRY_VOID(c.begin());
        for (size_t p = 0; p < phases_.size(); p++) {
            LOGOS_TRY_VOID(c.run(p));
            LOGOS_TRY(const bool other, cut(p));
            if (other) {
                LOGOS_TRY_VOID(c.run(p));
            }
            if (looks_) {
                LOGOS_TRY_VOID(reflect(p));
            }
        }
        return c.end();
    }
    return program_.step();
}

// ---- Limits

void Machine::set_limits(const Limits& limits)
{
    limits_ = limits;
    program_.circuit().set_limits(limits);
    keep_journal();
}

void Machine::set_history(size_t steps, size_t bytes)
{
    history_ = steps;
    history_bytes_ = bytes;
    keep_journal();
}

void Machine::keep_journal()
{
    const bool steps = history_ || !marks_.empty() || log_, on = limits_ || steps;
    program_.circuit().set_history(steps);
    trim();
    given_in_part_ |= on && !journal_ && touched_since_;
    journal_ = on;
    if (!journal_) {
        given_.clear();
        given_rows_.clear();
        said_.clear();
        ahead_.clear();
    }
}

// The oldest steps go, if there are too many. Not while something is supposed: those before it are the history that is there once it is dropped.
void Machine::trim()
{
    Circuit& c = program_.circuit();
    while (marks_.empty() && !past_.empty() && (past_.size() > history_ || past_bytes_ > history_bytes_)) {
        forgotten_++;
        past_bytes_ -= past_.front().bytes;
        past_.pop_front();
        if (c.history() > past_.size()) {
            c.forget_oldest();
        }
    }
}

namespace {

size_t bytes_of(const Machine::Row& row) { return sizeof(row) + row.capacity() * sizeof(Word); }

}

// The step that was made, to be taken back maybe.
void Machine::to_history(std::optional<int64_t> before, bool touched)
{
    Past p{.before = std::move(*before_), .given = std::move(given_), .given_rows = std::move(given_rows_), .said = std::move(said_), .gone = std::move(gone_),
           .moved = std::move(moved_), .touched = touched, .in_part = given_in_part_, .time = before, .rewritten = rewritten_, .bytes = 0};
    p.given.shrink_to_fit();
    p.given_rows.shrink_to_fit();
    p.said.shrink_to_fit();
    size_t n = sizeof(p) + program_.circuit().newest_bytes() + p.given.capacity() * (sizeof(p.given[0]) + 96) + p.given_rows.capacity() * sizeof(Word);
    static constexpr size_t NODE = 48;              // of a tree
    const auto add = [&](const std::vector<Row>& rows) {
        for (const Row& row: rows) {
            n += bytes_of(row);
        }
    };
    for (const Said& s: p.said) {
        n += sizeof(s) + s.rule.capacity() + s.row.capacity() * sizeof(Word);
    }
    for (const auto& [r, pending, alive, due]: p.before.rows) {
        for (const auto& [row, on]: pending) {
            n += NODE + bytes_of(row);
        }
        add(alive);
        add(due);
    }
    for (const auto& [r, rows]: p.before.taken_back) {
        n += rows.size() * (NODE + sizeof(Row));
    }
    for (const auto& t: p.before.timers) {
        n += sizeof(t) + bytes_of(t.second.second);
    }
    for (const auto& [on, t]: p.before.wished) {
        n += sizeof(t) + bytes_of(t.second.second);
    }
    for (const auto& [r, phase, rows]: p.before.latest) {
        add(rows);
    }
    for (const auto& [r, at, rows]: p.before.shown) {
        add(rows);
    }
    for (const auto& [inner, w]: p.before.watches) {
        n += sizeof(w) + (w.began ? w.began->size() * (NODE + sizeof(Row)) : 0);
    }
    p.bytes = n;
    past_bytes_ += n;
    past_.push_back(std::move(p));
    trim();
}

std::vector<Machine::Made> Machine::history() const
{
    std::vector<Made> out;
    for (size_t i = 0; i < past_.size(); i++) {
        size_t rows = 0;
        for (size_t at = 0; at < past_[i].given_rows.size(); at += 2 + user_.rels[past_[i].given_rows[at]].attrs.size()) {
            rows++;
        }
        out.push_back({i + 1 < past_.size() ? *past_[i + 1].time : *time_, past_[i].said.size() + rows, past_[i].bytes});
    }
    return out;
}

Expected<void> Machine::back()
{
    const bool part = std::exchange(part_, true);
    auto st = go_back();
    part_ = part;
    if (st && tells()) {
        log_->back(program_.circuit().stats().rows);
    }
    return st;
}

Expected<void> Machine::go_back()
{
    diagnosis_.reset();
    if (!marks_.empty() && steps_made() == marks_.back().steps) {
        return make_error(ErrorCode::CONFLICT, "there is no step of the supposition to go back over; to be before it, drop it");
    }
    if (past_.empty()) {
        return make_error(ErrorCode::NOT_FOUND, "{}", history_ ? "there is no step to go back over: none was made since the history is kept, or it is too long ago"
                                                               : "there is no step to go back over: no history is kept");
    }
    std::vector<Ahead> ahead = std::move(ahead_);
    ahead.push_back({*time_, std::exchange(said_, {}), given_rows_});
    LOGOS_TRY_VOID(take_back());
    ok_ = false;
    LOGOS_TRY_VOID(program_.circuit().back());
    Past p = std::move(past_.back());
    past_.pop_back();
    past_bytes_ -= p.bytes;
    before_ = std::move(p.before);
    recall();
    given_ = std::move(p.given);
    given_rows_ = std::move(p.given_rows);
    said_ = std::move(p.said);
    ahead_ = std::move(ahead);
    LOGOS_TRY_VOID(undo(p.rewritten));
    gone_.merge(p.gone);                            // rules may have come back with other numbers than their rows have
    moved_.merge(p.moved);
    touched_since_ = p.touched;
    given_in_part_ = p.in_part;
    time_ = p.time;
    ok_ = true;
    return {};
}

Expected<void> Machine::forward()
{
    if (ahead_.empty()) {
        return make_error(ErrorCode::NOT_FOUND, "there is no step to make again: none was gone back over, or something else was given since");
    }
    std::vector<Ahead> ahead = std::move(ahead_);
    if (auto st = step(ahead.back().time); !st) {
        ahead_ = std::move(ahead);              // refused: all is as it was
        return st;
    }
    const Ahead next = std::move(ahead.back());
    ahead.pop_back();
    LOGOS_TRY_VOID(give_again(next.said, next.rows));
    ahead_ = std::move(ahead);
    return {};
}

// What had been given, in its order: `rows` those of plain relations.
Expected<void> Machine::give_again(const std::vector<Said>& said, const std::vector<Word>& rows)
{
    size_t at = 0;
    const auto rows_to = [&](size_t end) -> Expected<void> {
        while (at < end) {
            const size_t relation = rows[at], n = user_.rels[relation].attrs.size();
            LOGOS_TRY_VOID(change(relation, std::span(rows).subspan(at + 2, n), int(int64_t(rows[at + 1]))));
            at += 2 + n;
        }
        return {};
    };
    for (const Said& s: said) {
        LOGOS_TRY_VOID(rows_to(s.rows));
        if (s.rule.empty()) {
            LOGOS_TRY_VOID(change(s.relation, s.row, s.weight));
        }
        else if (s.weight < 0) {
            LOGOS_TRY_VOID(remove(ee::unpack(s.rule), s.file));
        }
        else {
            LOGOS_TRY(const auto notes, add(ee::unpack(s.rule), s.file));
            (void)notes;
        }
    }
    return rows_to(rows.size());
}

void Machine::set_timer(const Timer& t, bool on)
{
    for (Mark& m: marks_) {
        m.timers.try_emplace(t, timers_.contains(t));
    }
    on ? void(timers_.insert(t)) : void(timers_.erase(t));
}

// ---- Suppositions

Expected<void> Machine::suppose()
{
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    Mark m{.steps = steps_made(), .given = given_.size(), .given_rows = given_rows_.size(), .said = said_.size(), .touched = touched_since_,
           .ahead = std::exchange(ahead_, {})};
    for (const size_t r: busy_) {
        if (kind(r) == RelKind::state && !has_[r].pending.empty()) {
            m.pending.emplace_back(r, has_[r].pending);
        }
    }
    marks_.push_back(std::move(m));
    keep_journal();
    if (tells()) {
        log_->suppose();
    }
    return {};
}

Expected<void> Machine::drop()
{
    if (marks_.empty()) {
        return make_error(ErrorCode::NOT_FOUND, "nothing is supposed");
    }
    const bool part = std::exchange(part_, true);
    Expected<void> st{};
    while (st && steps_made() > marks_.back().steps) {
        st = back();
    }
    st = st ? take_back() : std::move(st);
    part_ = part;
    LOGOS_TRY_VOID(std::move(st));
    if (tells()) {
        log_->drop();
    }
    ahead_ = std::move(marks_.back().ahead);
    marks_.pop_back();
    keep_journal();
    return {};
}

Expected<void> Machine::keep()
{
    if (marks_.empty()) {
        return make_error(ErrorCode::NOT_FOUND, "nothing is supposed");
    }
    if (Mark& m = marks_.back(); m.steps == steps_made() && m.said == said_.size() && m.given_rows == given_rows_.size()) {
        ahead_ = std::move(m.ahead);            // nothing came of it
    }
    marks_.pop_back();
    keep_journal();
    if (tells()) {
        log_->keep();
    }
    return {};
}

bool Machine::compared(size_t relation) const
{
    const auto k = kind(relation);
    return known_[relation].sys == Sys::none && !on_demand(relation) && !beside(relation) && (k == RelKind::plain || k == RelKind::state || k == RelKind::timer);
}

Expected<void> Machine::differs(std::optional<size_t> relation, const std::function<void(size_t, std::span<const Word>, bool)>& fn) const
{
    if (marks_.empty()) {
        return make_error(ErrorCode::NOT_FOUND, "nothing is supposed");
    }
    if (relation && (*relation >= known_.size() || !compared(*relation))) {
        return *relation >= known_.size() ? make_error(ErrorCode::INVALID_ARGUMENT, "there is no relation {}", *relation)
               : on_demand(*relation) ? make_error(ErrorCode::INVALID_ARGUMENT, "'{}' is on demand: ask it in the supposition and without it", name(*relation))
                                      : make_error(ErrorCode::INVALID_ARGUMENT, "the rows of '{}' are of one step: compare what the steps told", name(*relation));
    }
    const Mark& m = marks_.back();
    const Circuit& c = program_.circuit();
    std::map<std::pair<size_t, Row>, bool> out;
    std::map<size_t, std::map<Row, int64_t>> states;            // what the steps changed in them
    c.since(steps_made() - m.steps, [&](size_t inner, std::span<const Word> row, int64_t by) {
        const Named* const named = named_.get(inner);
        const size_t of = !named ? NOW : named->relation;
        if (known_[of].base != inner || (relation ? of != *relation : !compared(of)) || kind(of) == RelKind::timer) {
            return;
        }
        if (kind(of) == RelKind::state) {
            states[of].emplace(Row(row.begin(), row.end()), by);
        }
        else {
            out.emplace(std::pair{of, Row(row.begin(), row.end())}, by > 0);
        }
    });
    for (const size_t r: busy_) {
        if (kind(r) != RelKind::state || (relation && *relation != r)) {
            continue;
        }
        const Known& k = known_[r];
        const auto& pending = has_[r].pending;
        static const std::map<Row, bool> NONE;
        const auto was = std::ranges::find(m.pending, r, [](const auto& p) { return p.first; });
        const auto& then = was == m.pending.end() ? NONE : was->second;
        const auto look = [&](const Row& row) {
            const bool base = c.contains(k.base, row);
            const auto changed = states[r].find(row);
            const auto now_is = pending.find(row), then_was = then.find(row);
            const bool now = now_is != pending.end() ? now_is->second : base;
            const bool before = then_was != then.end() ? then_was->second : changed != states[r].end() ? !base : base;
            if (now != before) {
                out.emplace(std::pair{r, row}, now);
            }
        };
        const auto changed = states[r];
        std::ranges::for_each(changed | std::views::keys, look);
        std::ranges::for_each(then | std::views::keys, look);
        std::ranges::for_each(pending | std::views::keys, look);
    }
    for (const auto& [t, was]: m.timers) {
        const size_t r = t.second.first;
        if (timers_.contains(t) != was && (!relation || *relation == r)) {
            out.emplace(std::pair{r, t.second.second}, !was);
        }
    }
    for (const auto& [at, there]: out) {
        fn(at.first, at.second, there);
    }
    return {};
}

// The symbols and records in rows that are in no table of the circuit's.
void Machine::words(const std::function<void(std::span<const Word>)>& mark) const
{
    const auto each = [&](const auto& rows) {
        for (const Row& row: rows) {
            mark(row);
        }
    };
    const auto of = [&](const Before& b) {
        for (const auto& [r, pending, alive, due]: b.rows) {
            each(pending | std::views::keys);
            each(alive);
            each(due);
        }
        for (const auto& [r, rows]: b.taken_back) {
            each(rows);
        }
        for (const auto& t: b.timers) {
            mark(t.second.second);
        }
        for (const auto& [on, t]: b.wished) {
            mark(t.second.second);
        }
        for (const auto& [r, phase, rows]: b.latest) {
            each(rows);
        }
        for (const auto& [r, at, rows]: b.shown) {
            each(rows);
        }
        for (const auto& [inner, w]: b.watches) {
            if (w.began) {
                each(*w.began);
            }
        }
    };
    const auto told = [&](const std::vector<Said>& said) {
        for (const Said& s: said) {
            mark(s.row);
        }
    };
    const auto to_come = [&](const std::vector<Ahead>& ahead) {
        for (const Ahead& a: ahead) {
            told(a.said);
            mark(a.rows);
        }
    };
    for (const Past& p: past_) {
        of(p.before);
        mark(p.given_rows);
        told(p.said);
    }
    told(said_);
    to_come(ahead_);
    if (before_) {
        of(*before_);
    }
    for (const Mark& m: marks_) {
        to_come(m.ahead);
        for (const auto& [r, pending]: m.pending) {
            each(pending | std::views::keys);
        }
        for (const auto& [t, was]: m.timers) {
            mark(t.second.second);
        }
    }
    mark(given_rows_);
    for (const size_t r: busy_) {
        for (const auto& rows: has_[r].latest) {
            each(rows);
        }
        each(has_[r].taken_back);
    }
}

// `waited`: of some relations what waited for the step before it changed the program by them.
void Machine::remember(const Waited& waited)
{
    Before& b = before_.emplace();
    for (const size_t r: busy_) {
        const Holds& h = has_[r];
        if (!h.pending.empty() || !h.alive.empty() || !h.due.empty()) {
            b.rows.emplace_back(r, h.pending, h.alive, h.due);
        }
        if (!h.taken_back.empty()) {
            b.taken_back.emplace_back(r, h.taken_back);
        }
    }
    for (const auto& [inner, w]: watches_.own()) {
        if (w.begins_as || w.began || w.compare) {
            b.watches.emplace_back(inner, w);
        }
    }
    for (const auto& [r, pending]: waited) {
        const auto at = std::ranges::find(b.rows, r, [](const auto& x) { return std::get<0>(x); });
        if (at != b.rows.end()) {
            std::get<1>(*at) = pending;
        }
        else if (!pending.empty()) {
            b.rows.emplace_back(r, pending, std::vector<Row>(), std::vector<Row>());
        }
    }
    b.fresh = fresh_;
    b.unfilled = unfilled_;
}

void Machine::recall()
{
    Before b = std::move(*before_);
    before_.reset();
    for (const size_t r: busy_) {
        Holds& h = has_.change(r);
        h.pending.clear();
        h.alive.clear();
        h.due.clear();
        h.taken_back.clear();
    }
    for (auto& [r, pending, alive, due]: b.rows) {
        Holds& h = held(r);
        h.pending = std::move(pending);
        h.alive = std::move(alive);
        h.due = std::move(due);
    }
    for (auto& [r, rows]: b.taken_back) {
        held(r).taken_back = std::move(rows);
    }
    for (auto& [inner, w]: b.watches) {
        watches_.change(inner) = std::move(w);
    }
    // A version, or a watch, that came since is as new as it was, and those before it are again.
    fresh_.merge(b.fresh);
    unfilled_.merge(b.unfilled);
    std::vector<size_t> begin;
    for (const auto& [inner, w]: watches_.own()) {
        if (w.begins_as && fresh_.contains(*w.begins_as)) {
            begin.push_back(inner);
        }
    }
    for (const size_t inner: begin) {
        Watch& w = watches_.change(inner);
        for (auto it = fresh_.find(*w.begins_as); it != fresh_.end(); it = fresh_.find(*w.begins_as)) {
            w.begins_as = it->second.first;
            w.through.insert(w.through.begin(), it->second.second);
        }
    }
    for (const auto& [on, t]: b.wished | std::views::reverse) {
        set_timer(t, !on);
    }
    for (const auto& t: b.timers) {
        set_timer(t, true);
    }
    for (auto& [r, phase, rows]: b.latest | std::views::reverse) {
        held(r).latest[phase] = std::move(rows);
    }
    for (auto& [r, at, rows]: b.shown | std::views::reverse) {
        held(r).shown[at] = std::move(rows);
    }
    for (const size_t r: b.written) {
        known_.change(r).written = false;
    }
}

Expected<void> Machine::take_back()
{
    LOGOS_TRY_VOID(take_all_back());
    if (tells()) {
        log_->take_back();
    }
    return {};
}

Expected<void> Machine::take_all_back()
{
    const Operation operation(*this);
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    ok_ = false;
    Circuit& c = program_.circuit();
    // What waited when a supposition began stays, if no step has taken it since.
    const Mark* m = !marks_.empty() && marks_.back().steps == steps_made() ? &marks_.back() : nullptr;
    const size_t rows_left = m ? m->given_rows : 0, left = m ? m->given : 0;
    if (given_rows_.size() > rows_left || given_.size() > left) {
        ahead_.clear();
    }
    for (size_t i = rows_left; i < given_rows_.size();) {
        const size_t relation = given_rows_[i], n = user_.rels[relation].attrs.size();
        LOGOS_TRY_VOID(c.change(known_[relation].base, std::span(given_rows_).subspan(i + 2, n), -int64_t(given_rows_[i + 1])));
        i += 2 + n;
    }
    given_rows_.resize(rows_left);
    auto st = undo(left);
    said_.resize(std::min(said_.size(), m ? m->said : 0));
    touched_since_ = m ? m->touched : given_in_part_;
    ok_ = bool(st);
    return st;
}

Expected<void> Machine::undo(size_t left)
{
    const Operation operation(*this);
    const bool journal = std::exchange(journal_, false);        // what takes back is not to be taken back
    const bool taking = std::exchange(taking_back_, true), quiet = std::exchange(quiet_, true);
    Expected<void> st{};
    while (st && given_.size() > left) {
        const auto one = std::move(given_.back());
        given_.pop_back();
        st = one(*this);
    }
    quiet_ = quiet;
    taking_back_ = taking;
    journal_ = journal;
    return st;
}

Diagnosis Machine::in_terms(const Diagnosis& of) const
{
    Diagnosis d = of;
    d.relations.clear();
    d.rules.clear();
    d.grows.clear();
    d.way = {};
    for (auto g: of.relations) {
        if (const Form* const f = form_of_.get(g.relation)) {
            g.change = forms_.at(*f).asked == g.relation ? '?' : char{};
            g.relation = f->relation;
            d.relations.push_back(g);
            continue;
        }
        if (const Named* const n = named_.get(g.relation)) {
            g.change = n->change;
            g.relation = n->relation;
            d.relations.push_back(g);
        }
    }
    for (const uint64_t rule: of.rules) {
        const uint64_t* const id = rule_of(rule);
        if (id && std::ranges::find(d.rules, *id) == d.rules.end()) {
            d.rules.push_back(*id);
        }
    }
    for (auto g: of.grows) {
        if (const Form* const f = form_of_.get(g.relation); f && forms_.at(*f).asked == g.relation) {
            // The column by its place among those known.
            uint64_t known = f->known;
            for (size_t i = 0; i < g.column; i++) {
                known &= known - 1;
            }
            g.column = size_t(std::countr_zero(known));
            g.relation = f->relation;
            d.grows.push_back(g);
            continue;
        }
        if (const Named* const n = named_.get(g.relation)) {
            g.relation = n->relation;
            d.grows.push_back(g);
        }
    }
    if (!of.way.nodes.empty() && named_.contains(*of.way.nodes[0].relation)) {
        d.way = in_terms(of.way);
    }
    return d;
}

// The last version that a step has filled: rules that came since may have made more.
size_t Machine::last_seen(size_t relation) const
{
    const Known& k = known_[relation];
    // An event that the last phase raised is the next step's.
    const auto end = kind(relation) == RelKind::event ? k.versions.lower_bound(phases_.size() - 1) : k.versions.end();
    size_t v = end == k.versions.begin() ? k.base : std::prev(end)->second;
    for (auto it = fresh_.find(v); it != fresh_.end(); it = fresh_.find(v)) {
        v = it->second.first;
    }
    return v;
}

void Machine::rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const
{
    const Circuit& c = program_.circuit();
    const Known& k = known_[relation];
    if (!in_place(k.sys)) {
        for (const auto& of: has_[relation].latest) {
            std::ranges::for_each(of, fn);
        }
        if (k.sys == Sys::unanswered) {
            // The last that a step has filled.
            for (const auto& [phase, inner]: k.sights | std::views::reverse) {
                if (!unfilled_.contains(inner)) {
                    c.rows(inner, fn);
                    break;
                }
            }
        }
        return;
    }
    switch (kind(relation)) {
        case RelKind::state: {
            const auto& pending = has_[relation].pending;
            c.rows(k.base, [&](auto row) {
                if (!pending.contains(Row(row.begin(), row.end()))) {
                    fn(row);
                }
            });
            for (const auto& [row, on]: pending) {
                if (on) {
                    fn(row);
                }
            }
            break;
        }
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
        default: {
            std::set<Row> all;
            if (kind(relation) == RelKind::event && !k.wishes.empty()) {
                // With those raised for a later phase, whether one reads them or not.
                const auto add = [&](auto row) { all.emplace(row.begin(), row.end()); };
                c.rows(last_seen(relation), add);
                for (const auto& [phase, wish]: k.wishes) {
                    if (phase + 1 < phases_.size()) {
                        c.rows(wish.in, add);
                    }
                }
                std::ranges::for_each(all, fn);
                break;
            }
            if (!on_demand(relation)) {
                c.rows(last_seen(relation), fn);
                break;
            }
            for (auto it = forms_.lower_bound(Form{relation, 0, 0}); it != forms_.end() && it->first.relation == relation; ++it) {
                c.rows(it->second.rows, [&](auto row) { all.emplace(row.begin(), row.end()); });
            }
            std::ranges::for_each(all, fn);
        }
    }
}

bool Machine::both_ways(size_t relation, std::span<const Word> row) const
{
    const auto said = [&](size_t r) {
        const auto& pending = has_[r].pending;
        const auto it = pending.find(Row(row.begin(), row.end()));
        return it != pending.end() ? it->second : program_.circuit().contains(known_[r].base, row);
    };
    return open(relation) && said(relation) && said(relation + 1);
}

void Machine::gap(size_t relation, const std::function<void(std::span<const Word>)>& fn) const
{
    const Circuit& c = program_.circuit();
    if (const auto may = known_[relation].may) {
        c.rows(*may, [&](auto row) {
            if (!c.contains(known_[relation].base, row)) {
                fn(row);
            }
        });
    }
    if (!open(relation)) {
        return;
    }
    std::set<Row> is, is_not, out;
    rows(relation, [&](auto row) {
        is.emplace(row.begin(), row.end());
        if (both_ways(relation, row)) {
            out.emplace(row.begin(), row.end());
        }
    });
    rows(relation + 1, [&](auto row) { is_not.emplace(row.begin(), row.end()); });
    rows(relation + 2, [&](auto words) {
        if (Row row(words.begin(), words.end()); !is.contains(row) && !is_not.contains(row)) {
            out.insert(std::move(row));
        }
    });
    std::ranges::for_each(out, fn);
}

// `fn(the form's rows in the circuit)`, with what is asked derived; then all is undone.
Expected<void> Machine::supposing(size_t relation, std::span<const std::optional<Word>> cells, const std::function<Expected<void>(size_t)>& fn)
{
    Form f{relation, 0, phases_.size() - 1};
    Row asked;
    for (size_t i = 0; i < cells.size() && i < 64; i++) {
        if (cells[i]) {
            f.known |= uint64_t{1} << i;
            asked.push_back(*cells[i]);
        }
    }
    const Operation operation(*this);
    std::vector<Entered> in;
    First first;
    auto at = form(f);
    auto st = at ? fill_forms(nullptr, nullptr, 0, first, in) : Expected<void>(std::unexpected(std::move(at.error())));
    if (!st) {
        LOGOS_TRY_VOID(take_out(in));
        unmake();
        unread_ = false;
        return st;
    }
    made_.clear();
    Circuit& c = program_.circuit();
    LOGOS_TRY_VOID(c.suppose());
    st = c.change(at->asked, asked, 1);
    st = st ? c.step() : std::move(st);
    if (st) {
        st = fn(at->rows);
    }
    else if (c.diagnosis()) {
        diagnosis_ = in_terms(*c.diagnosis());
    }
    if (auto back = c.drop(); !back) {
        ok_ = false;
        return back;
    }
    return st;
}

Expected<void> Machine::may_ask()
{
    diagnosis_.reset();
    if (!ok_) {
        return make_error(ErrorCode::CONFLICT, "the machine failed in an earlier step and cannot go on");
    }
    return !touched_since_ ? Expected<void>{}
                           : make_error(ErrorCode::CONFLICT, "something was given or a rule changed since the last step: a step first");
}

Expected<void> Machine::ask(size_t relation, std::span<const std::optional<Word>> cells, const std::function<void(std::span<const Word>)>& fn)
{
    if (relation >= user_.rels.size() || cells.size() != user_.rels[relation].attrs.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a question of {} values for relation {}", cells.size(),
                          relation < user_.rels.size() ? "'" + name(relation) + "'" : std::to_string(relation));
    }
    const auto fits = [&](std::span<const Word> row) {
        if (std::ranges::equal(cells, row, [](const auto& c, Word w) { return !c || *c == w; })) {
            fn(row);
        }
    };
    if (!on_demand(relation)) {
        if (kind(relation) == RelKind::plain && known_[relation].sys == Sys::none) {
            program_.circuit().rows(last_seen(relation), cells, fn);
        }
        else {
            rows(relation, fits);
        }
        return {};
    }
    LOGOS_TRY_VOID(may_ask());
    return supposing(relation, cells, [&](size_t inner) -> Expected<void> {
        program_.circuit().rows(inner, cells, fn);
        return {};
    });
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

std::optional<std::string> Machine::place_of(uint64_t number) const
{
    const Kept* const k = kept_.get(number);
    return k ? std::optional(place(*k)) : std::nullopt;
}

Expected<Machine::Told> Machine::rule(uint64_t number) const
{
    const Kept* const k = kept_.get(number);
    if (!k) {
        return make_error(ErrorCode::NOT_FOUND, "there is no rule {}", number);
    }
    LOGOS_TRY(auto is, read(number, *k));
    Told t{place(*k), text(std::move(is)), k->phase, beside(k->head).value_or(k->head), {}, k->times};
    for (const auto& r: k->reads) {
        t.reads.insert(r.relation);
    }
    return t;
}

Expected<std::string> Machine::bytes(uint64_t id, const Kept& rule) const
{
    if (rule.bytes.size()) {
        return std::string(rule.bytes.begin(), rule.bytes.end());
    }
    if (const auto it = near_.find(id); it != near_.end()) {
        return it->second;
    }
    auto text = texts_ ? texts_(id) : Expected<std::string>(make_error(ErrorCode::INTERNAL, "the text of the rule {} is nowhere", id));
    if (!text) {
        unread_ = operations_ > 0;
        return make_error(error_code(text.error()), "the rule at {} cannot be read: {}", place(rule), text.error().message());
    }
    if (operations_) {
        near_.emplace(id, *text);
    }
    return text;
}

Expected<void> Machine::ready(std::span<const uint64_t> ids) const
{
    for (const uint64_t id: ids) {
        if (const Kept& k = kept_.at(id); !k.bytes.size()) {
            LOGOS_TRY(const auto is, bytes(id, k));
            (void)is;
        }
    }
    return {};
}

Expected<ee::Rule> Machine::read(uint64_t id, const Kept& rule) const
{
    LOGOS_TRY(const std::string is, bytes(id, rule));
    return ee::unpack(is);
}

uint32_t Machine::file_id(const std::string& file)
{
    if (file_ids_.emplace(file, uint32_t(files_.size()))) {
        files_.push_back(file);
    }
    return file_ids_.at(file);
}

std::string Machine::place(const Kept& rule) const
{
    const Where at = where(rule);
    return place_at(files_[at.file], at.loc);
}

std::vector<Machine::Where> Machine::places(const Kept& rule) const
{
    return rule.places.size() ? std::vector<Where>(rule.places.begin(), rule.places.end()) : std::vector<Where>(rule.times, Where{rule.file, rule.loc});
}

Machine::Where Machine::where(const Kept& rule) const { return rule.places.size() ? *rule.places.begin() : Where{rule.file, rule.loc}; }

Expected<void> Machine::set_places(uint64_t id, std::vector<Where> all)
{
    // Those from outside before those of texts: the rule would be there without them.
    std::ranges::sort(all, {}, [&](const Where& w) {
        const std::string_view file = files_[w.file];
        return std::tuple(!ee::text_in(file).empty(), file, w.loc.line, w.loc.column);
    });
    const Kept& k = kept_.at(id);
    const Where first = where(k), as_read{k.file, k.loc};
    const bool told = !known_[RULES].sights.empty() && all[0] != first;
    Row was, is;
    if (told) {
        LOGOS_TRY(was, described(id, k));
    }
    stir(id);
    kept_.change(id).places = std::ranges::all_of(all, [&](const Where& w) { return w == as_read; }) ? ee::Few<Where, 0>() : ee::Few<Where, 0>(all);
    if (told) {
        LOGOS_TRY(is, described(id, kept_.at(id)));
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, was, -1));
        LOGOS_TRY_VOID(program_.circuit().change(known_[RULES].base, is, 1));
    }
    return {};
}

// The reader keeps the text of rules, and none of a fact.
std::string Machine::text(ee::Rule rule) const
{
    if (rule.text.empty()) {
        (void)ee::check_rule(user_, rule, "");      // it was taken: this is for the kinds of its constants
        rule.head.rel = told(size_t(rule.head.rel_id));
        return text_of(rule.head) + ".";
    }
    return rule.text;
}

std::vector<uint64_t> Machine::numbers(uint64_t after) const
{
    std::vector<uint64_t> out;
    for (const auto& [number, k]: kept_) {
        if (number > after) {
            out.push_back(number);
        }
    }
    std::ranges::sort(out);
    return out;
}

std::set<uint64_t> Machine::rules_of(size_t relation) const
{
    const Known& k = known_[relation];
    std::set<uint64_t> out(k.filled_by.begin(), k.filled_by.end());
    if (relation + 1 < known_.size() && beside(relation + 1)) {
        const auto& by = known_[relation + 1].filled_by;
        out.insert(by.begin(), by.end());
    }
    out.insert(k.read_by.begin(), k.read_by.end());
    return out;
}

// ---- Notes

void Machine::suspect(size_t relation)
{
    relation = beside(relation).value_or(relation);
    const Known& k = known_[relation];
    if (kind(relation) == RelKind::plain && k.sys == Sys::none && fillers(relation).empty() != k.read_by.empty()) {
        suspects_.insert(relation);
    }
    else {
        suspects_.erase(relation);
    }
}

void Machine::note(size_t relation, bool filled, const std::string& place, std::vector<Note>& out) const
{
    const auto& d = user_.rels[relation];
    if (d.is != RelKind::plain || known_[relation].sys != Sys::none || state_of(relation)) {
        return;                                     // what may be so of an open state is read whether a rule says something of it or not
    }
    if (filled) {
        if (!d.output && !d.printsize && !d.demand && !ee::of_library(place)) {
            out.push_back({Note::unread, std::format("{}: no rule reads '{}', and it is no output", place, d.name), relation});
        }
        return;
    }
    if (d.input) {
        return;
    }
    std::string near;
    for (const auto& n: user_.rels.size() <= Program::MANY ? ee::near_names(user_, d.name) : std::vector<std::string>()) {
        const auto r = size_t(user_.find_rel(n));
        if (user_.rels[r].input || kind(r) != RelKind::plain || !fillers(r).empty()) {
            near += std::format("{}'{}'", near.empty() ? "; did you mean " : " or ", n);
        }
    }
    out.push_back({Note::unfilled, std::format("{}: nothing fills '{}': no rule, no fact, and it is no input{}{}", place, d.name, near,
                                               near.empty() ? "" : "?"), relation});
}

std::vector<Note> Machine::notes() const
{
    std::vector<Note> out;
    for (const size_t r: suspects_) {
        const bool filled = !fillers(r).empty();
        note(r, filled, place(kept_.at(*(filled ? fillers(r) : known_[r].read_by).begin())), out);
    }
    for (const auto& [id, product]: products_) {
        out.push_back({Note::product, std::format("{}: {}", place(kept_.at(id)), product)});
    }
    return out;
}

Expected<Explanation> Machine::why(size_t relation, std::span<const Word> row, const WhyLimits& limits)
{
    LOGOS_TRY_VOID(may_ask());
    const auto of_circuit = [&](size_t inner) -> Expected<Explanation> {
        auto found = program_.circuit().why(inner, row, limits);
        if (!found) {
            return error_code(found.error()) == ErrorCode::NOT_FOUND ? make_error(ErrorCode::NOT_FOUND, "no such row in '{}'", name(relation))
                                                                     : std::move(found);
        }
        return with_rivals(in_terms(*found), limits);
    };
    if (on_demand(relation)) {
        Explanation out;
        LOGOS_TRY_VOID(supposing(relation, std::vector<std::optional<Word>>(row.begin(), row.end()), [&](size_t inner) -> Expected<void> {
            LOGOS_TRY(out, of_circuit(inner));
            return {};
        }));
        return out;
    }
    const Rooted at = root_of(relation, row);
    if (!at.inner) {
        if (!at.there) {
            return make_error(ErrorCode::NOT_FOUND, "no such row in '{}'", name(relation));
        }
        Explanation one;
        one.nodes.push_back({.kind = Reason::given, .relation = at.relation, .cells = {row.begin(), row.end()}, .equal = {}, .what = {}, .kinds = {}});
        return one;
    }
    return of_circuit(*at.inner);
}

// A row of `rows`, `gap` or `actions`, of a relation that is not on demand, as the last step left them.
Machine::Rooted Machine::root_of(size_t relation, std::span<const Word> row) const
{
    const Known& k = known_[relation];
    const Circuit& c = program_.circuit();
    const Row key(row.begin(), row.end());
    bool there = false;
    std::optional<size_t> inner;
    if (kind(relation) == RelKind::plain && k.sys == Sys::none) {
        inner = k.may && !c.contains(k.base, row) && c.contains(*k.may, row) ? *k.may : k.base;
    }
    else if (kind(relation) == RelKind::event && k.sys == Sys::none) {
        inner = last_seen(relation);
        for (const auto& [phase, wish]: k.wishes) {
            if (phase + 1 < phases_.size() && !c.contains(*inner, row) && c.contains(wish.in, row)) {
                inner = wish.in;
            }
        }
    }
    else if (k.sys != Sys::none) {
        rows(relation, [&](auto r) { there |= std::ranges::equal(r, row); });
    }
    else if (const auto next = has_[relation].pending.find(key); kind(relation) == RelKind::timer) {
        there = timers_.contains({flow::int_of_word(row[0]), {relation, key}});
    }
    else {
        there = kind(relation) == RelKind::action || (next != has_[relation].pending.end() ? next->second : c.contains(k.base, row));
    }
    if (!there && open(relation)) {
        // It may be so, by what its rules say of that.
        gap(relation, [&](auto r) { there |= std::ranges::equal(r, row); });
        if (there) {
            return root_of(relation + 2, row);
        }
    }
    // A wish of this step says more than that the row was there.
    for (auto it = k.wishes.rbegin(); there && !inner && it != k.wishes.rend(); ++it) {
        if (c.contains(it->second.in, row)) {
            inner = it->second.in;
        }
    }
    if (inner || kind(relation) == RelKind::action) {
        there = inner && c.contains(*inner, row);
    }
    return {there, relation, inner};
}

Expected<std::pair<size_t, std::vector<std::optional<Word>>>> Machine::cells_of(const ee::Rule& fact, const std::string& file)
{
    if (fact.head.change == 'm') {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: ask for '{}' itself: what may be is told with what is", file, fact.loc.line, fact.loc.column,
                          fact.head.rel);
    }
    LOGOS_TRY_VOID(know_facts(fact));
    ee::Rule r = copy_of(fact);
    if (r.head.change) {
        LOGOS_TRY(r, plainly(std::move(r), file));
    }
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

Expected<Explanation> Machine::why_not(size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& given)
{
    LOGOS_TRY_VOID(may_ask());
    // `may` and `gap` make more than one rule: those that only an unfinished relation would let match say nothing.
    WhyLimits limits = given;
    limits.unless = cuts_;
    if (on_demand(relation)) {
        Explanation out;
        LOGOS_TRY_VOID(supposing(relation, cells, [&](size_t inner) -> Expected<void> {
            LOGOS_TRY(const auto e, program_.circuit().why_not(inner, cells, limits));
            if (e.nodes[0].kind != Reason::missing) {
                LOGOS_TRY(out, with_rivals(in_terms(e), limits));       // there is one
                return {};
            }
            LOGOS_TRY(out, not_there(relation, {inner}, cells, limits));
            return {};
        }));
        return out;
    }
    // Such a row, or that it is known not to be so.
    for (const size_t r: open(relation) ? std::vector{relation, relation + 1} : std::vector{relation}) {
        std::optional<Row> is;
        rows(r, [&](std::span<const Word> row) {
            if (!is && std::ranges::equal(cells, row, [](const auto& c, Word w) { return !c || *c == w; })) {
                is.emplace(row.begin(), row.end());
            }
        });
        if (is) {
            return why(r, *is, limits);
        }
    }
    if (const auto best = user_.rels[relation].best; best && std::ranges::all_of(cells, [](const auto& c) { return c.has_value(); })) {
        // A better one that is there says all.
        std::vector<std::optional<Word>> same(cells.begin(), cells.end());
        same.back().reset();
        std::optional<Row> kept;
        program_.circuit().rows(known_[relation].base, same, [&](std::span<const Word> row) { kept.emplace(row.begin(), row.end()); });
        if (kept && (best < 0 ? kept->back() < *cells.back() : kept->back() > *cells.back())) {
            Explanation out;
            out.nodes.push_back({.kind = Reason::missing, .relation = relation, .cells = {cells.begin(), cells.end()}, .equal = {}, .what = {}, .kinds = {}});
            out.nodes.push_back({.kind = Reason::against, .relation = relation, .cells = {kept->begin(), kept->end()}, .equal = {}, .what = best < 0 ? "less" : "greater", .kinds = {}});
            out.looked = 1;
            return out;
        }
    }
    const Known& k = known_[relation];
    std::vector<size_t> inner;
    if (kind(relation) == RelKind::plain && k.sys == Sys::none) {
        inner.push_back(k.base);
    }
    for (const auto& [phase, wish]: k.wishes) {
        inner.push_back(wish.in);
    }
    return not_there(relation, inner, cells, limits);
}

// The label of a rule for a relation with a key.
Expected<std::string> Machine::label_of(uint64_t rule) const
{
    const Kept& k = kept_.at(rule);
    if (!keyed_by(k.head)) {
        return std::string();
    }
    LOGOS_TRY(const auto is, read(rule, k));
    return is.head.args[0]->text;
}

// How two labels stand, the one that is over the other first.
std::string Machine::standing(Word of, Word other) const
{
    const Circuit& c = program_.circuit();
    const auto is = [&](const char* relation, Word a, Word b) { return c.contains(inner(relation), Row{a, b}); };
    const auto text = [&](Word label) { return std::format("'{}'", c.symbols().text(label)); };
    if (is(ABOVE, of, other) || is(ABOVE, other, of)) {
        return is(ABOVE, of, other) ? std::format("{} is over {}", text(of), text(other)) : std::format("{} is over {}", text(other), text(of));
    }
    if (c.symbols().text(of).empty() || c.symbols().text(other).empty()) {
        return of == other ? "neither rule has a label" : std::format("{} is not over a rule without a label", text(c.symbols().text(of).empty() ? other : of));
    }
    return of == other ? std::format("both rules are {}", text(of))
           : is(EVERY_OVER, of, other) ? std::format("{} and {} are over each other", text(of), text(other))
                                       : std::format("neither of {} and {} is over the other", text(of), text(other));
}

// Below a node with a row of a relation with a key, by a rule with this label: the rows that exclude it.
Expected<void> Machine::rivals(Explanation& to, size_t node, Word label, bool only_in_the_way)
{
    constexpr size_t MOST = 8;
    Circuit& c = program_.circuit();
    const size_t relation = *to.nodes[node].relation;
    const auto& d = user_.rels[relation];
    const Known& by = known_[relation + 1];
    const auto cells = to.nodes[node].cells;
    std::vector<std::optional<Word>> same(cells.size() + 1);
    for (const int k: d.key) {
        same[size_t(k) + 1] = cells[size_t(k)];
    }
    const size_t above = inner(ABOVE);
    struct Rival {
        bool under;
        std::string label;
        Row row;
    };
    std::vector<Rival> all;
    c.rows(by.may.value_or(by.base), same, [&](std::span<const Word> row) {
        to.looked++;
        const bool under = c.contains(above, Row{label, row[0]});
        if (!std::ranges::equal(row.subspan(1), cells, [](Word a, const auto& b) { return a == *b; }) && !(only_in_the_way && under)) {
            all.push_back({under, std::string(symbols().text(row[0])), Row(row.begin(), row.end())});
        }
    });
    // By what they say: numbers of symbols are not the same in every machine.
    const auto before = [&](const Rival& a, const Rival& b) {
        if (a.under != b.under || a.label != b.label) {
            return a.under != b.under ? b.under : a.label < b.label;
        }
        for (size_t i = 1; i < a.row.size(); i++) {
            if (a.row[i] != b.row[i]) {
                return d.attrs[i - 1].kind == ee::Kind::symbol ? symbols().text(a.row[i]) < symbols().text(b.row[i]) : a.row[i] < b.row[i];
            }
        }
        return false;
    };
    std::ranges::sort(all, before);
    to.nodes[node].more = all.size() > MOST;
    for (const Rival& u: all | std::views::take(MOST)) {
        const bool certain = c.contains(by.base, u.row);
        LOGOS_TRY(const auto of, c.why(certain ? by.base : *by.may, u.row, {.nodes = 2}));
        to.looked += of.looked;
        const uint64_t* const rule = rule_of(of.nodes[0].rule);
        to.nodes.push_back({.kind = Reason::rival, .parent = node, .relation = relation, .cells = {u.row.begin() + 1, u.row.end()}, .equal = {}, .rule = rule ? *rule : 0,
                            .what = standing(label, u.row[0]), .kinds = {}, .change = certain ? char{} : 'm', .more = !u.under});
    }
    return {};
}

// Of every row of a relation with a key in it: what it wins over, and what is in its way.
Expected<Explanation> Machine::with_rivals(Explanation of, const WhyLimits& limits)
{
    for (size_t i = 0, n = of.nodes.size(); i < n && of.nodes.size() < limits.nodes; i++) {
        const Reason& r = of.nodes[i];
        if (r.kind == Reason::derived && r.relation && keyed(*r.relation)) {
            LOGOS_TRY_VOID(rivals(of, i, symbols().intern(r.what), false));
        }
    }
    return of;
}

// Below the root: rows with these cells that rules give and that others exclude. `certain`: one of them is certain.
Expected<void> Machine::candidates(Explanation& to, size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits, bool& certain)
{
    Circuit& c = program_.circuit();
    const Known& by = known_[relation + 1];
    std::vector<std::optional<Word>> like(cells.begin(), cells.end());
    like.insert(like.begin(), std::nullopt);
    std::map<std::string, Row> all;                 // in the order of what they say
    c.rows(by.may.value_or(by.base), like, [&](std::span<const Word> row) {
        to.looked++;
        const bool is = c.contains(by.base, row);
        certain |= is;
        std::string key(is ? "0" : "1");
        for (size_t i = 0; i < row.size(); i++) {
            const bool text = i == 0 || user_.rels[relation].attrs[i - 1].kind == ee::Kind::symbol;
            key += (text ? std::string(symbols().text(row[i])) : std::format("{:020}", row[i])) + '\0';
        }
        all.emplace(std::move(key), Row(row.begin(), row.end()));
        if (all.size() > limits.rules) {
            all.erase(std::prev(all.end()));
            to.nodes[0].more = true;
        }
    });
    for (const Row& row: all | std::views::values) {
        const bool is = c.contains(by.base, row);
        LOGOS_TRY(const auto of, c.why(is ? by.base : *by.may, row, {.nodes = 2}));
        const uint64_t* const rule = rule_of(of.nodes[0].rule);
        const size_t node = to.nodes.size();
        to.nodes.push_back({.kind = Reason::candidate, .parent = 0, .relation = relation, .cells = {row.begin() + 1, row.end()}, .equal = {}, .rule = rule ? *rule : 0,
                            .what = std::string(symbols().text(row[0])), .kinds = {}, .change = is ? char{} : 'm'});
        LOGOS_TRY_VOID(rivals(to, node, row[0], true));
        if (to.nodes.size() == node + 1) {
            to.nodes.pop_back();                    // only possible, and nothing excludes it: what it lacks says why
        }
    }
    return {};
}

// By the relations of the circuit in which such a row would be.
Expected<Explanation> Machine::not_there(size_t relation, const std::vector<size_t>& inner, std::span<const std::optional<Word>> cells,
                                         const WhyLimits& limits)
{
    const Known& k = known_[relation];
    Explanation out;
    out.nodes.push_back({.kind = Reason::missing, .relation = relation, .cells = {cells.begin(), cells.end()}, .equal = {}, .what = {}, .kinds = {}});
    // What a tree says below its root, with the relations and the rules as the user knows them.
    const auto add = [&](const Explanation& e) -> Expected<void> {
        std::vector<std::optional<size_t>> now(e.nodes.size());
        now[0] = 0;
        for (size_t i = 1; i < e.nodes.size(); i++) {
            Reason r = e.nodes[i];
            if (!now[r.parent]) {
                continue;
            }
            if (is_cut(r)) {
                r.parent = *now[r.parent];
                now[i] = out.nodes.size();
                out.nodes.push_back(std::move(r));
                continue;
            }
            const Named* const n = r.relation ? named_.get(*r.relation) : nullptr;
            if ((r.relation && !n) || (r.kind == Reason::nearly && !rule_of(r.rule))) {
                continue;                       // what a question asks; a rule of ours
            }
            r.parent = *now[r.parent];
            now[i] = out.nodes.size();
            if (r.relation) {
                r.relation = n->relation;
                r.change = n->change;
            }
            if (r.kind == Reason::nearly) {
                r.rule = ours_.at(r.rule);
                LOGOS_TRY(r.what, label_of(r.rule));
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
        return {};
    };
    // Why a wish was made, below the root.
    const auto tree = [&](const Explanation& e) -> Expected<void> {
        const size_t at = out.nodes.size();
        LOGOS_TRY(Explanation of, with_rivals(in_terms(e), limits));
        for (size_t i = 0; i < of.nodes.size(); i++) {
            of.nodes[i].parent = i ? of.nodes[i].parent + at : 0;
            of.nodes[i].same += of.nodes[i].kind == Reason::again ? at : 0;
            out.nodes.push_back(std::move(of.nodes[i]));
        }
        out.looked += of.looked;
        out.whole &= of.whole;
        return {};
    };
    if (keyed(relation)) {
        // Rows that rules give and that do not win; and if none is certain, why no rule gives one.
        bool certain = false;
        LOGOS_TRY_VOID(candidates(out, relation, cells, limits, certain));
        if (!certain) {
            std::vector<std::optional<Word>> by(cells.begin(), cells.end());
            by.insert(by.begin(), std::nullopt);
            LOGOS_TRY(const auto e, program_.circuit().why_not(known_[relation + 1].base, by, limits));
            LOGOS_TRY_VOID(add(e));
            out.nodes[0].what = e.nodes[0].what;
        }
        return out;
    }
    for (const auto& [phase, wish]: k.wishes) {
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
            LOGOS_TRY_VOID(tree(e));
        }
    }
    bool rules = false;
    for (const size_t r: inner) {
        LOGOS_TRY(const auto e, program_.circuit().why_not(r, cells, limits));
        if (e.nodes[0].kind == Reason::missing) {
            rules |= e.nodes[0].what != "no rules";
            LOGOS_TRY_VOID(add(e));
        }
        else {
            // Wished, and not there: an event for the next step, or a later phase took it away.
            rules = true;
            LOGOS_TRY_VOID(tree(e));
        }
    }
    if (!rules) {
        out.nodes[0].what = "no rules";
    }
    return out;
}

// The circuit's tree without what the machine put between: versions of a relation, what is kept to see
// a change by.
Explanation Machine::in_terms(const Explanation& of, std::vector<size_t>* from) const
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
        if (nodes[i].relation && form_of_.contains(*nodes[i].relation) && !named_.contains(*nodes[i].relation)) {
            continue;                               // that it was asked is no reason
        }
        std::vector<size_t> passed;
        char change = 0;
        const Named* keyed_row = nullptr;           // a relation with a key, passed on the way to the rule that gives the row
        // Down through our own rules, to the row that each passes on. A row that is told elsewhere is told here if it is not
        // yet: where it was may be below a row that is not gone into.
        while (true) {
            i = nodes[i].kind == Reason::again ? nodes[i].same : i;
            passed.push_back(i);
            if (now[i] || nodes[i].kind != Reason::derived || rule_of(nodes[i].rule)) {
                break;
            }
            const Named* const n = named_.get(*nodes[i].relation);
            if (n && n->change && n->change != 'm') {
                change = n->change;
            }
            keyed_row = n && keyed(n->relation) ? n : keyed_row;
            if ((change == '-' && !wish_of_.contains(*nodes[i].relation)) || (n && known_[n->relation].sys != Sys::none)) {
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
        if (is_cut(r)) {
            now[i] = out.nodes.size();
            out.nodes.push_back(std::move(r));
            if (from) {
                from->push_back(i);
            }
            continue;
        }
        if (now[i]) {
            r.kind = Reason::again;
            r.same = *now[i];
        }
        else if (r.kind == Reason::derived) {
            if (const uint64_t* const rule = rule_of(nodes[i].rule)) {
                r.rule = *rule;
            }
            else {
                r.kind = Reason::given;
            }
        }
        if (r.relation) {
            const Named* const n = named_.get(*r.relation);
            if (!n) {
                continue;                           // only what our own rules ask
            }
            r.relation = n->relation;
            r.change = change ? change : n->change;
            r.relation = beside(n->relation).value_or(n->relation);
            if (const auto of = keyed_by(n->relation)) {
                r.change = keyed_row ? keyed_row->change : n->change;
                r.what = r.kind == Reason::derived ? std::string(program_.circuit().symbols().text(*r.cells[0])) : std::string();
                r.cells.erase(r.cells.begin());
            }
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
        if (from) {
            from->push_back(i);
        }
    }
    return out;
}

// ---- Traces, suppositions

// The relation of a fact, that of what is not so for `fact !r(..)`, its cells, and whether one is open. None for nil.
std::optional<Machine::Parts> Machine::parts_of(Word fact) const
{
    const auto& records = program_.circuit().records();
    const auto tag = records.field(fact, 0);
    if (!tag) {
        return {};
    }
    const std::string is(program_.circuit().symbols().text(tag->word));
    const bool denied = is.starts_with('!');
    Parts p{size_t(user_.find_rel(denied ? is.substr(1) : is)) + denied, {}, false};
    for (size_t i = 0; i < user_.rels[p.relation].attrs.size(); i++) {
        const auto f = records.field(fact, i + 1);
        p.open |= f->kind == ee::Kind::boolean;
        p.row.push_back(f->word);
    }
    return p;
}

bool Machine::is_would(size_t relation) const noexcept
{
    return suppose_ && relation == *suppose_ + 2;
}

// What the rules of the last step asked to suppose. Each is supposed after the step, and dropped; the answers come with the next one.
Expected<void> Machine::suppose_asked()
{
    const Circuit& c = program_.circuit();
    const size_t asks = *suppose_;
    struct Asked {
        std::vector<Word> facts;
        int64_t work;
    };
    std::map<Word, Asked> asked;
    const auto add = [&](std::span<const Word> row) {
        const int64_t work = flow::int_of_word(row[2]);
        Asked& a = asked.try_emplace(row[0], Asked{{}, work}).first->second;
        a.facts.push_back(row[1]);
        a.work = std::min(a.work, work);
    };
    c.rows(known_[asks].base, add);
    for (const auto& [phase, wish]: known_[asks].wishes) {
        c.rows(wish.in, add);
    }
    if (asked.empty()) {
        return {};
    }
    // Of a fact and its denial in one supposition the later one holds, and that is the same in every machine. So is the order of the suppositions: one
    // that asks something on demand leaves rules in the circuit, and with a budget they can have a part in where the next one is cut.
    const auto less = [&](Word a, Word b) { return compare(std::string(ee::Program::FACT), ee::Kind::number, a, b) < 0; };
    for (auto& [id, a]: asked) {
        std::ranges::sort(a.facts, less);
        a.facts.erase(std::ranges::unique(a.facts).begin(), a.facts.end());         // asked with two amounts of work it is two rows, and one fact
    }
    std::vector<Word> ids;
    for (const auto& [id, a]: asked) {
        ids.push_back(id);
    }
    std::ranges::sort(ids, less);
    const Limits limits = limits_;
    supposing_ = true;
    std::vector<Row> would, how;
    Expected<void> st{};
    std::optional<Diagnosis> why;
    for (const Word id: ids) {
        const Asked& a = asked.at(id);
        const size_t had = would.size();
        LOGOS_TRY_VOID(suppose());
        auto is = supposed_steps(id, a.facts, a.work, would);
        why = std::move(diagnosis_);
        st = drop();
        set_limits(limits);
        if (!is || !st) {
            if (st) {
                st = std::unexpected(std::move(is).error());
            }
            break;
        }
        if (std::string_view(*is) != "done") {
            would.resize(had);
        }
        how.push_back({id, symbols().intern(*is)});
    }
    supposing_ = false;
    diagnosis_ = std::move(why);
    LOGOS_TRY_VOID(std::move(st));
    diagnosis_.reset();
    for (Row& row: would) {
        held(asks + 2).pending.emplace(std::move(row), true);
    }
    for (Row& row: how) {
        held(asks + 3).pending.emplace(std::move(row), true);
    }
    return {};
}

uint64_t Machine::moves() const
{
    const Circuit& c = program_.circuit();
    uint64_t all = 0;
    c.changed([&](size_t inner) {
        const Named* const n = named_.get(inner);
        if (!n || known_[n->relation].base != inner) {
            return;                                 // a wish, or what a phase sees of it, or the rows of one on demand that were asked for
        }
        const size_t u = n->relation;
        if (known_[u].sys == Sys::none && !beside(u) && !name(u).starts_with("sys_")) {
            c.changes(inner, [&](auto, int64_t) { all++; });
        }
    });
    return all;
}

// The facts, the steps that follow at the same time, and what they say of it.
Expected<const char*> Machine::supposed_steps(Word id, std::span<const Word> facts, int64_t work, std::vector<Row>& would)
{
    for (const Word fact: facts) {
        const auto p = parts_of(fact);
        if (!p || p->open || (told(p->relation).starts_with("sys_") && p->relation != program_texts_ && p->relation != row_budgets_) || !change_row(p->relation, p->row, 1)) {
            return "refused";
        }
    }
    // What the circuit does for a step depends on what it was asked before, so the work is told by what came of the step. The circuit's own limits,
    // far behind, stops what would never end: a recursion puts out a row at each level at least.
    static constexpr uint64_t MAX = ~uint64_t{0};
    const Limits limits = limits_;
    work = std::min(work, MOST_WORK);
    do {
        if (work < STEP_WORK) {
            return "cost";
        }
        const uint64_t rows = uint64_t(work) * 1000, left = limits.work ? *limits.work - std::min(spent_, *limits.work) : MAX;
        work -= STEP_WORK;
        set_limits({.levels = limits.levels, .work = std::min(rows, left)});
        remember_pending(*suppose_ + 1, {id});      // a step that is refused leaves it there, for drop() to take away
        held(*suppose_ + 1).pending.emplace(Row{id}, true);
        if (auto st = step(*time_); !st) {
            if (!ok_ || !diagnosis_) {
                return std::unexpected(std::move(st).error());
            }
            const bool by_rows = diagnosis_->limit == Diagnosis::work;
            if (by_rows && rows <= left) {
                spent_ += diagnosis_->rows;
                return "cost";
            }
            if (by_rows) {
                diagnosis_->at = *limits.work;
                return make_error(ErrorCode::REFUSED, "a step's work went over {} rows, with what its rules asked to suppose", *limits.work);
            }
            return std::unexpected(std::move(st).error());
        }
        std::vector<std::pair<size_t, Row>> acts;
        actions([&](size_t relation, std::span<const Word> row) { acts.emplace_back(relation, Row(row.begin(), row.end())); });
        work -= int64_t(moves() + acts.size());
        if (work < 0) {
            return "cost";
        }
        for (const auto& [relation, row]: acts) {
            if (user_.rels[relation].hidden) {
                continue;
            }
            const std::vector<std::optional<Word>> cells(row.begin(), row.end());
            LOGOS_TRY(const Word g, fact_of(relation, cells));
            would.push_back({id, g});
        }
    } while (waiting());
    // What is handed out is from any of the steps, and what rules say is so, is so when they have ended.
    for (const auto& [phase, wish]: known_[*suppose_ + 2].wishes) {
        program_.circuit().rows(wish.in, [&](auto row) {
            if (row[0] == id) {
                would.emplace_back(row.begin(), row.end());
            }
        });
    }
    return "done";
}


// Of two values of a type: by what they say, since numbers of symbols and records are not the same in every machine.
std::strong_ordering Machine::compare(const std::string& type, ee::Kind kind, Word a, Word b) const
{
    const auto& symbols = program_.circuit().symbols();
    const auto& records = program_.circuit().records();
    struct Two {
        const std::string* type;
        ee::Kind kind;
        Word a, b;
    };
    static const std::string NONE;
    std::vector<Two> todo{{&type, kind, a, b}};
    while (!todo.empty()) {
        const Two t = todo.back();
        todo.pop_back();
        if (t.a == t.b) {
            continue;
        }
        const auto* const adt = user_.adts.get(*t.type);
        const auto* fields = adt ? nullptr : user_.records.get(*t.type);
        if ((adt && !user_.is_enum(*t.type)) || fields || *t.type == ee::Program::FACT) {
            const auto x = records.field(t.a, 0), y = records.field(t.b, 0);
            if (!x || !y) {
                return x ? std::strong_ordering::greater : y ? std::strong_ordering::less : t.a <=> t.b;
            }
            if (!fields) {
                const auto o = adt ? flow::int_of_word(x->word) <=> flow::int_of_word(y->word) : symbols.text(x->word) <=> symbols.text(y->word);
                if (o != 0) {
                    return o;
                }
                fields = adt ? user_.records.get("$" + (*adt)[size_t(flow::int_of_word(x->word))]) : user_.records.get(ee::Program::fact_type(symbols.text(x->word)));
            }
            for (size_t i = fields ? fields->size() : 0; i-- > 0;) {
                const auto f = records.field(t.a, i), g = records.field(t.b, i);
                if (f && g && f->kind == g->kind) {
                    todo.push_back({&(*fields)[i].record, f->kind, f->word, g->word});
                }
                else {
                    todo.push_back({&NONE, ee::Kind::boolean, Word(f ? f->kind : ee::Kind::number), Word(g ? g->kind : ee::Kind::number)});     // an open cell
                }
            }
            continue;
        }
        if (t.kind == ee::Kind::symbol) {
            return symbols.text(t.a) <=> symbols.text(t.b);
        }
        if (t.kind == ee::Kind::float_) {
            const auto o = flow::real_of_word(t.a) <=> flow::real_of_word(t.b);
            return o < 0 ? std::strong_ordering::less : o > 0 ? std::strong_ordering::greater : t.a <=> t.b;
        }
        return t.kind == ee::Kind::number ? flow::int_of_word(t.a) <=> flow::int_of_word(t.b) : t.a <=> t.b;
    }
    return std::strong_ordering::equal;
}

// `fact r(..)`; a cell without a value is left open. Its type is there from now on.
Expected<Word> Machine::fact_of(size_t relation, std::span<const std::optional<Word>> cells)
{
    const auto s = state_of(relation);
    const size_t of = s.value_or(relation);
    const std::string is = (s && relation == *s + 1 ? "!" : "") + name(of);
    if (std::string type = ee::Program::fact_type(is); !user_.records.contains(type)) {
        ee::Program more;
        more.records.emplace(std::move(type), ee::Program::fact_fields(user_.rels[of]));
        LOGOS_TRY_VOID(declare(more));
    }
    std::vector<Records::Field> fields{{ee::Kind::symbol, symbols().intern(is)}};
    for (size_t i = 0; i < cells.size(); i++) {
        fields.push_back(cells[i] ? Records::Field{user_.rels[of].attrs[i].kind, *cells[i]} : Records::Field{ee::Kind::boolean, 0});
    }
    return records().intern(fields);
}

// Where the rows of a relation come from, the least certain of all: of a derived one by what its rules read.
int Machine::seat(size_t relation, std::map<size_t, int>& known) const
{
    if (const auto it = known.find(relation); it != known.end()) {
        return it->second;
    }
    int at = 0;
    std::set<size_t> seen{relation};
    std::vector<size_t> todo{relation};
    while (!todo.empty()) {
        const size_t r = todo.back();
        todo.pop_back();
        const Known& k = known_[r];
        if (k.sys == Sys::dates) {
            if (seen.insert(dated_by(r)).second) {
                todo.push_back(dated_by(r));
            }
            continue;
        }
        if (k.sys != Sys::none || is_would(r)) {
            at = std::max(at, int(k.sys == Sys::now));
            continue;
        }
        if (kind(r) != RelKind::plain && kind(r) != RelKind::action) {
            at = std::max(at, k.outside && (k.written || past_rules(r)) ? 2 : k.outside || (!k.written && k.filled_by.empty()) ? 1 : 0);
            continue;
        }
        at = std::max(at, int(k.given));
        for (const size_t by: {r, keyed(r) || name(r) == OVER ? r + 1 : r}) {
            for (const uint64_t id: known_[by].filled_by) {
                for (const Kept::Read& read: kept_.at(id).reads) {
                    if (seen.insert(read.relation).second) {
                        todo.push_back(read.relation);
                    }
                }
            }
        }
    }
    known.emplace(relation, at);
    return at;
}

struct Machine::Tracing {
    WhyLimits limits;
    std::map<size_t, int> seats;
    std::map<size_t, uint64_t> depths;              // Circuit::standing's
    std::map<size_t, bool> mixed;                   // whether what is so of a relation rests on what may be of it
    std::set<Row> steps, ends;
    std::set<size_t> cut, cut_of;                   // relations of the circuit that a cut recursion left unfinished; the program's
};

// Whether there are rules that write the state, so that a row put there from outside goes past them.
bool Machine::past_rules(size_t relation) const
{
    const size_t of = state_of(relation).value_or(relation);
    return kind(relation) == RelKind::state && (!known_[of].filled_by.empty() || (open(of) && !known_[of + 1].filled_by.empty()));
}

// The open state that a row is of, which is so or may be; not one of what is not so.
std::optional<size_t> Machine::open_of(size_t relation) const noexcept
{
    return open(relation) ? std::optional(relation) : relation >= 2 && open(relation - 2) ? std::optional(relation - 2) : std::nullopt;
}

// Whether the row, or one with these cells, was in the gap when a rule of the phase read the relation: the rule went by its not being known.
bool Machine::in_gap(size_t relation, std::span<const std::optional<Word>> cells, size_t phase) const
{
    const auto s = open_of(relation);
    const Known& k = known_[s.value_or(relation)];
    std::optional<std::pair<size_t, size_t>> sides;
    if (s) {
        const auto it = k.sides.find(phase);
        sides = it == k.sides.end() ? sides : it->second;
    }
    else if (k.may) {
        sides = {k.base, *k.may};
    }
    bool certain = false, possible = false;
    if (sides) {
        const Circuit& c = program_.circuit();
        c.rows(sides->second, cells, [&](auto) { possible = true; });
        c.rows(sides->first, cells, [&](auto) { certain = true; });
    }
    return possible && !certain;
}

// Where a row was first in the last step: there before it, then wished by a phase, then what may be. What a rule reads was there
// before what it makes, so a fact that is told of where it was first never rests on itself. One on demand is in as many tables as there are
// ways to ask for it.
std::optional<size_t> Machine::first_of(size_t relation, std::span<const Word> row, std::optional<size_t> found, Tracing& t) const
{
    const Known& k = known_[relation];
    const Circuit& c = program_.circuit();
    if (!found || k.sys != Sys::none) {
        return found;
    }
    if (on_demand(relation)) {
        std::vector<size_t> in;
        for (auto it = forms_.lower_bound(Form{relation, 0, 0}); it != forms_.end() && it->first.relation == relation; ++it) {
            if (c.contains(it->second.rows, row)) {
                in.push_back(it->second.rows);
            }
        }
        return in.size() < 2 ? found : *std::ranges::min_element(in, {}, [&](size_t inner) { return c.standing(inner, row, t.depths); });
    }
    if (kind(relation) == RelKind::plain) {
        if (!k.may || !c.contains(k.base, row)) {
            return found;
        }
        // What is so is told by what is so. But where that rests on what may be of the same relation, `d(x) :- may d(y), ..`, the two
        // sides of a fact would be reasons of one another: there by the side below.
        const auto [it, fresh] = t.mixed.try_emplace(relation);
        if (fresh) {
            it->second = c.rests_on(k.base, *k.may);
        }
        return it->second && c.contains(*k.may, row) ? *k.may : k.base;
    }
    if (kind(relation) != RelKind::action && c.contains(k.base, row)) {
        return {};
    }
    for (const auto& [phase, wish]: k.wishes) {
        if (c.contains(wish.in, row)) {
            return wish.in;
        }
    }
    return found;
}

// Whether a rule put it there in the last step, though some rule found it absent: that was before, or after another took it away.
bool Machine::moved(size_t relation, std::span<const std::optional<Word>> cells) const
{
    if (known_[relation].wishes.empty() || !std::ranges::all_of(cells, [](const auto& w) { return w.has_value(); })) {
        return false;
    }
    Row row;
    for (const auto& w: cells) {
        row.push_back(*w);
    }
    return std::ranges::any_of(known_[relation].wishes, [&](const auto& w) { return program_.circuit().contains(w.second.in, row); });
}

Expected<void> Machine::trace()
{
    const Circuit& c = program_.circuit();
    const size_t asks = *trace_;
    std::map<Word, int64_t> asked;
    const auto add = [&](std::span<const Word> row) {
        int64_t& work = asked[row[0]];
        work = std::max(work, flow::int_of_word(row[1]));
    };
    c.rows(known_[asks].base, add);
    for (const auto& [phase, wish]: known_[asks].wishes) {
        c.rows(wish.in, add);
    }
    if (asked.empty()) {
        return {};
    }
    Tracing t;
    t.limits.rows = 100'000;                        // for each fact
    t.limits.order = [this](size_t relation, size_t column, Word a, Word b) {
        const auto& attrs = program_.declared().rels[relation].attrs;
        return column < attrs.size() ? compare(attrs[column].record, attrs[column].kind, a, b) : a <=> b;
    };
    t.limits.ends = [this](uint64_t rule) { return rule_of(rule) != nullptr; };
    t.limits.tells = [this](size_t relation) { return named_.contains(relation); };
    t.limits.indexes = Circuit::shared_indexes();
    c.unfinished([&](size_t inner, bool) {
        t.cut.insert(inner);
        const Named* const n = named_.get(inner);
        const Form* const f = form_of_.get(inner);
        if (n || f) {
            t.cut_of.insert(f ? f->relation : n->relation);
        }
    });
    for (const auto& [fact, work]: asked) {
        LOGOS_TRY_VOID(trace(t, fact, work));
    }
    for (Row row: t.steps) {
        held(asks + 1).pending.emplace(std::move(row), true);
    }
    for (Row row: t.ends) {
        held(asks + 2).pending.emplace(std::move(row), true);
    }
    return {};
}

// The reasons of one fact: fact by fact, each explained by one rule and the rows that this met.
Expected<void> Machine::trace(Tracing& t, Word fact, int64_t work)
{
    Circuit& c = program_.circuit();
    if (!parts_of(fact)) {
        return {};                                  // nil
    }
    const auto [of, row, open_cell] = *parts_of(fact);
    const auto end = [&](Word g, const char* kind, int seat) { t.ends.insert(Row{fact, g, symbols().intern(kind), symbols().intern(SEATS[seat])}); };
    Rooted root{.relation = of};
    if (!open_cell && on_demand(of)) {
        for (auto it = forms_.lower_bound(Form{of, 0, 0}); it != forms_.end() && it->first.relation == of && !root.there; ++it) {
            if (c.contains(it->second.rows, row)) {
                root = {true, of, it->second.rows};
            }
        }
    }
    else if (!open_cell) {
        root = root_of(of, row);
    }
    root.inner = first_of(root.relation, row, root.inner, t);
    if (!root.there) {
        end(fact, t.cut_of.contains(of) ? "cost" : "absent", seat(of, t.seats));
        return {};
    }
    // The end of a row that no rule of this step made.
    const auto given = [&](Word g, size_t relation, std::span<const Word> row) {
        const Known& k = known_[relation];
        if (const auto dates = dates_of(relation)) {
            c.rows(known_[*dates].base, std::vector<std::optional<Word>>(row.begin(), row.end()), [&](auto with) {
                const bool own = symbols().text(with.back()) == SEATS[0];
                end(g, own ? "lost" : "given", own ? 0 : past_rules(relation) ? 2 : 1);
            });
            return;
        }
        if (user_.rels[relation].said) {
            end(g, "said", 1);
        }
        else if (k.written) {
            end(g, "lost", k.outside ? 2 : 0);
        }
        else {
            end(g, "given", past_rules(relation) ? 2 : (k.sys == Sys::none || k.sys == Sys::now) && !is_would(relation) ? 1 : 0);
        }
    };
    struct Todo {
        Word fact;
        size_t relation;
        std::optional<size_t> inner;
        Row row;
    };
    if (const auto s = open_of(root.relation); s && (root.relation != *s || both_ways(*s, row))) {
        end(fact, "open", seat(*s, t.seats));
    }
    std::deque<Todo> todo{{fact, root.relation, root.inner, row}};
    std::set<Word> seen{fact};
    while (!todo.empty()) {
        const Todo at = std::move(todo.front());
        todo.pop_front();
        if (work <= 0) {
            end(at.fact, "cost", seat(at.relation, t.seats));
            continue;
        }
        work--;
        if (!at.inner) {
            given(at.fact, at.relation, at.row);
            continue;
        }
        t.limits.members = size_t(work);
        LOGOS_TRY(const Explanation found, c.why(*at.inner, at.row, t.limits));
        std::vector<size_t> from;
        const Explanation told = in_terms(found, &from);
        const Reason& self = told.nodes[0];
        if (self.kind == Reason::given) {
            given(at.fact, at.relation, at.row);
            continue;
        }
        if (self.kind != Reason::derived) {
            // Not found among so many rows; or what gave it went, and the recursion was cut before it came to the row.
            end(at.fact, self.kind == Reason::left ? "lost" : "cost", self.kind == Reason::left ? 0 : seat(at.relation, t.seats));
            continue;
        }
        bool rests = false;
        const auto rests_on = [&](Word h) {
            rests = true;
            t.steps.insert(Row{fact, at.fact, flow::word_of_int(int64_t(self.rule)), h});
        };
        const auto go = [&](size_t relation, size_t inner, std::span<const std::optional<Word>> cells, std::span<const std::optional<Word>> within) -> Expected<void> {
            LOGOS_TRY(const Word h, fact_of(relation, cells));
            rests_on(h);
            if (seen.insert(h).second) {
                Row told, inside;
                for (const auto& w: cells) {
                    told.push_back(*w);
                }
                for (const auto& w: within) {
                    inside.push_back(*w);
                }
                const auto first = first_of(relation, told, inner, t);
                Todo next{h, relation, first, first == inner ? std::move(inside) : std::move(told)};
                todo.push_back(std::move(next));
            }
            return {};
        };
        // A value of what a cut recursion had when it last came to an end; the rows below are those it has now.
        const bool old = !t.cut_of.empty() && std::ranges::any_of(kept_.at(self.rule).reads, [&](const Kept::Read& x) { return x.aside && t.cut_of.contains(x.relation); });
        const size_t phase = kept_.at(self.rule).phase;
        const auto changes = [](const Reason& r) { return r.change == '+' || r.change == '-'; };
        std::vector<std::pair<const Reason*, bool>> without;        // and whether the relation is unfinished
        for (size_t i = 1; i < told.nodes.size(); i++) {
            const Reason& r = told.nodes[i];
            if (r.kind == Reason::member) {
                work--;
            }
            else if (r.kind == Reason::cut || (r.kind == Reason::aggregate && (r.more || old))) {
                end(at.fact, "cost", r.kind == Reason::cut ? 0 : seat(at.relation, t.seats));
            }
            else if (r.kind == Reason::absent || r.change == '-') {
                const auto& in = found.nodes[from[i]].relation;
                without.emplace_back(&r, in && t.cut.contains(*in));
            }
            else if (r.relation && known_[*r.relation].sys == Sys::dates) {
                // A row with its date is that row.
                const size_t of = dated_by(*r.relation);
                const auto cells = std::span(r.cells).first(user_.rels[of].attrs.size());
                LOGOS_TRY_VOID(go(of, known_[of].base, cells, cells));
            }
            else if (r.relation) {
                const Reason& in = found.nodes[from[i]];
                if (const auto s = open_of(*r.relation); s && !changes(r) && in_gap(*r.relation, r.cells, phase)) {
                    // An open fact that was not known. If it came to be known in this step, its reasons are not those by which it was possible.
                    if (moved(*s, r.cells)) {
                        end(at.fact, "open", std::max(seat(*s, t.seats), seat(at.relation, t.seats)));
                        continue;
                    }
                    LOGOS_TRY(const Word h, fact_of(*r.relation, r.cells));
                    end(h, "open", seat(*s, t.seats));
                }
                LOGOS_TRY_VOID(go(*r.relation, *in.relation, r.cells, in.cells));
            }
        }
        // What is there by one side of an open state is not said to be absent for want of the other. A row that came in the same step, at another time
        // than the rule found it absent, would be read as a reason: that there was such a row is said of what the rule made.
        for (const auto& [r, cut]: without) {
            LOGOS_TRY(const Word h, fact_of(*r->relation, r->cells));
            if (cut) {
                // The rule was told what the relation had when its recursion last came to an end. There may be such a row by now.
                rests_on(h);
                end(h, "cost", seat(*r->relation, t.seats));
                continue;
            }
            const bool gap = !changes(*r) && in_gap(*r->relation, r->cells, phase);
            if (moved(*r->relation, r->cells)) {
                // What was moved, a rule did: what is given comes before the first phase.
                end(at.fact, gap ? "open" : "moved", gap ? std::max(seat(*r->relation, t.seats), seat(at.relation, t.seats)) : 0);
                continue;
            }
            rests_on(h);
            if (gap) {
                end(h, "open", seat(*r->relation, t.seats));
            }
            else if (!seen.contains(h)) {
                end(h, "absent", seat(*r->relation, t.seats));
            }
        }
        if (keyed(at.relation)) {
            LOGOS_TRY_VOID(trace_labels(t, at.relation, self, go));
        }
        // That there is such a rule rests on the text that it is of.
        if (const std::string_view text = ee::text_in(file_of(kept_.at(self.rule))); program_texts_ && !text.empty()) {
            std::vector<std::vector<std::optional<Word>>> texts;
            c.rows(known_[*program_texts_].base, std::vector<std::optional<Word>>{symbols().intern(text), std::nullopt},
                   [&](auto row) { texts.emplace_back(row.begin(), row.end()); });
            for (const auto& cells: texts) {
                LOGOS_TRY_VOID(go(*program_texts_, known_[*program_texts_].base, cells, cells));
            }
        }
        if (!rests) {
            rests_on(Records::NIL);                 // the rule asks for no row, or an aggregate has none
            if (kept_.at(self.rule).reads.size() == 0) {
                end(at.fact, "given", 1);           // a fact of a text
            }
        }
    }
    return {};
}

// What the row's label won by: the rows of sys_over that put it over those of others with the same key.
Expected<void> Machine::trace_labels(Tracing& t, size_t relation, const Reason& of, const Go& go)
{
    Circuit& c = program_.circuit();
    const Known& by = known_[relation + 1];
    std::vector<std::optional<Word>> same(of.cells.size() + 1);
    for (const int k: user_.rels[relation].key) {
        same[size_t(k) + 1] = of.cells[size_t(k)];
    }
    const Word label = symbols().intern(of.what);
    const size_t every = inner(EVERY_OVER), above = inner(ABOVE), over = size_t(user_.find_rel(OVER));
    std::set<Word> under;
    c.rows(by.may.value_or(by.base), same, [&](std::span<const Word> row) {
        if (c.contains(above, Row{label, row[0]})) {
            under.insert(row[0]);
        }
    });
    for (const Word other: under) {
        LOGOS_TRY(const Explanation way, c.why(every, Row{label, other}, t.limits));
        for (const Reason& r: way.nodes) {
            if (r.relation == known_[over].base) {
                LOGOS_TRY_VOID(go(over, *r.relation, r.cells, r.cells));
            }
        }
    }
    return {};
}

std::optional<int64_t> Machine::wake() const noexcept
{
    return timers_.empty() ? std::nullopt : std::optional(timers_.begin()->first);
}

bool Machine::waiting() const noexcept
{
    for (const size_t r: busy_) {
        if (kind(r) != RelKind::timer && known_[r].sys != Sys::dates && !has_[r].pending.empty()) {
            return true;
        }
    }
    return !program_.circuit().finished() || (time_ && !timers_.empty() && timers_.begin()->first <= *time_);
}

}
