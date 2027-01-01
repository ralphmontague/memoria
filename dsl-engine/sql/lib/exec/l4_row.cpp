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

// The row engine and L4 (docs/sql-l4-design.md, P2, S4): lower, plan_diff.

#include "l4_row.hpp"

#include "../analyze/internal.hpp"
#include "compile.hpp"
#include "recursion.hpp"
#include "row_planner.hpp"
#include "../core/core.hpp"

#include <cstring>
#include <format>
#include <map>
#include <ranges>
#include <span>
#include <set>
#include <unordered_map>

namespace memoria::sql {

namespace {

namespace lw = logos::writ;
namespace l4ir = ::memoria::sql::ir::l4;
using logos::idl::overloaded;
using logos::idl::Seq;

Unexpected lower_error(std::string what) { return sql_error("XX000", "L4 lower: " + what); }

void unpack_coll(BExpr& e, uint64_t v) noexcept
{
    e.coll_how = uint8_t(v);
    e.coll_set = (v >> 8) & 1;
    e.coll = uint16_t(v >> 16);
    e.coll_a = uint16_t(v >> 32);
    e.coll_b = uint16_t(v >> 48);
}

// ---- lower

class Lowerer {
public:
    explicit Lowerer(const RowEnv& env): env_(env) {}

    Expected<PlanP> rel(l4ir::Rel::Ref r)
    {
        if (!r) return lower_error("a relation of no kind");
        if (!wants_.empty() || !under_.empty()) return rel_body(r);        // a plan of its own: what is asked is this reader's
        if (auto it = rels_.find(r.id()); it != rels_.end()) return it->second;
        LOGOS_TRY(PlanP p, rel_body(r));
        rels_.emplace(r.id(), p);
        return p;
    }

    Expected<BExprP> scalar(l4ir::Scalar::Ref s)
    {
        if (!s) return lower_error("a scalar of no kind");
        if (auto it = scalars_.find(s.id()); it != scalars_.end()) return it->second;
        LOGOS_TRY(BExprP e, scalar_body(s));
        scalars_.emplace(s.id(), e);
        return e;
    }

    void each_scalar(const std::function<void(const void*, const BExprP&)>& f) const
    {
        for (const auto& [id, e]: scalars_) f(id, e);
    }
    bool lowered(const void* node) const { return scalars_.contains(node) || rels_.contains(node); }

private:
    const RowEnv& env_;
    std::unordered_map<const void*, PlanP> rels_;
    std::unordered_map<const void*, BExprP> scalars_;
    std::unordered_map<const void*, std::shared_ptr<const JsonTableSpec>> jtables_;

    // JSON_TABLE's plan, its columns lowered (once: its columns are a function each, of one plan).
    Expected<std::shared_ptr<const JsonTableSpec>> json_table(const std::shared_ptr<const JsonTableSpecT<SExpr>>& t)
    {
        if (auto it = jtables_.find(t.get()); it != jtables_.end()) return it->second;
        auto r = std::make_shared<JsonTableSpec>();
        r->root = t->root;
        r->error_on_error = t->error_on_error;
        r->names = t->names;
        for (const auto& c: t->cols) {
            BExprP x;
            if (c) { LOGOS_TRY(x, scalar(c.ref())); }
            r->cols.push_back(std::move(x));
        }
        jtables_.emplace(t.get(), r);
        return std::shared_ptr<const JsonTableSpec>(r);
    }

    // ---- V-f: `column = value` on its way down (docs/sql-datalog-views-design.md, 16), and its ranges

    std::vector<Want> wants_;           // of the relation lowered next

    // ---- relations that several places read (docs/query-core-design.md, 8)

    struct Group;
    struct Let {
        l4ir::Binding::Ref binding;
        PlanP plan;                     // for the readers that ask for nothing that an index finds
        int own{};                      // the plans made for what the others ask
        std::shared_ptr<Group> group;        // of a recursion: of its relations the one at `at`
        int at{};
    };
    // A recursion of several relations (docs/query-core-design.md, 9).
    struct Group {
        std::vector<l4ir::Binding::Ref> bindings;
        PlanP plan;                     // all rows of all of them
        std::map<std::pair<int, std::vector<uint32_t>>, PlanP> asked;           // one of them by the values of some columns; null: that takes all
        // Of a WITH RECURSIVE that is asked: what it has of no question is not read from it.
        bool sql{};
        std::vector<std::string> names;
        struct Atom {
            std::shared_ptr<const RecursionSpec> of;
            int at{};
            Round round{};
            int64_t est{-1};
        };
        std::map<const void*, Atom> atoms;          // what the atoms of the rule being lowered read, by their `Get`s
    };
    std::map<int32_t, Let> lets_;
    std::set<int32_t> few_;             // work tables of recursions that begin with the few rows that are asked for
    // Who reads the plan of which, in the order they were lowered: a plan that is given up reads nothing. Those within the plan
    // of another stay with it.
    struct Reading {
        Let* of;
        const void* reader;
        bool within{};
        bool again{};                   // in each round of a recursion
    };
    std::vector<Reading> readings_;
    bool in_step_{};                    // the rule of a recursion that is lowered runs in each round

    void several(Let& x)
    {
        const void* first = nullptr;
        x.plan->all = false;
        for (const Reading& r: readings_) {
            if (r.of != &x) continue;
            if (r.again || (first && r.reader != first)) x.plan->all = true;
            first = r.reader;
        }
    }
    void give_up(size_t from, size_t to)
    {
        for (size_t i = from; i < to; i++) {
            Reading& r = readings_[i];
            if (r.within || !r.of) continue;
            Let* const of = std::exchange(r.of, nullptr);
            several(*of);
        }
    }

    // Of a relation that is made of others, these of others: as many plans each, not as many as there are ways.
    static constexpr int MaxOwn = 16;

    Let* let_of(l4ir::Rel::Ref r)
    {
        const auto g = r.get_if<l4ir::Get::Ref>();
        if (!g || !g->work()) return nullptr;
        const auto at = lets_.find(*g->work());
        return at == lets_.end() ? nullptr : &at->second;
    }

    // The rules of a UNION ALL.
    static void rules_of(l4ir::Rel::Ref r, std::vector<l4ir::Rel::Ref>& out)
    {
        if (const auto s = r.get_if<l4ir::SetOp::Ref>(); s && SetOp(s->op()) == SetOp::union_ && s->all().value_or(0)) {
            const auto ins = s->inputs();
            for (size_t i = 0; i < ins.size(); i++) rules_of(ins[i], out);
            return;
        }
        if (const auto v = r.get_if<l4ir::Values::Ref>(); v && !v->unit() && (!v->rows() || v->rows()->size() == 0)) return;
        out.push_back(r);
    }

    // The atoms of a rule's own block that read relations of the group.
    void atoms_of(l4ir::Rel::Ref r, const Group& g, std::vector<std::pair<const void*, int>>& out)
    {
        if (const Let* const x = let_of(r); x && x->group.get() == &g) out.emplace_back(r.id(), x->at);
        else if (const auto m = r.get_if<l4ir::Map::Ref>()) atoms_of(m->input(), g, out);
        else if (const auto f = r.get_if<l4ir::Filter::Ref>()) atoms_of(f->input(), g, out);
        else if (const auto j = unplanned_join(r); j && !j->pair() && (JoinKind(j->kind()) == JoinKind::inner || JoinKind(j->kind()) == JoinKind::cross)) {
            const auto ins = j->inputs();
            for (size_t i = 0; i < ins.size(); i++) atoms_of(ins[i], g, out);
        }
    }

    // The recursion's rules, each for the new rows of one of its atoms: those before it read all rows, those after it the ones
    // that were there before the last round.
    Expected<void> recursion(Group& g)
    {
        auto p = std::make_shared<Plan>();
        p->kind = PK::recursion;
        const auto spec = std::make_shared<RecursionSpec>();
        p->recursion = spec;
        const size_t from = readings_.size();
        for (const auto& b: g.bindings) {
            spec->rels.push_back({std::string(b.name().value_or("")), types_of_rel(b.init()), {}});
            auto& choice = spec->rels.back().choice;
            bool begins = true;
            for (size_t i = 0; b.choice() && i < b.choice()->size(); i++) {
                const int c = (*b.choice())[i];
                if (begins) choice.emplace_back();
                if (c >= 0) choice.back().push_back(c);
                begins = c < 0;
            }
        }
        for (size_t to = 0; to < g.bindings.size(); to++) {
            std::vector<l4ir::Rel::Ref> rules;
            rules_of(g.bindings[to].init(), rules);
            for (const auto& r: rules) {
                LOGOS_TRY(auto x, rel(r));
                spec->rules.push_back({to, -1});
                p->inputs.push_back(std::move(x));
            }
        }
        for (size_t to = 0; to < g.bindings.size(); to++) {
            std::vector<l4ir::Rel::Ref> rules;
            if (const auto step = g.bindings[to].step()) rules_of(*step, rules);
            for (const auto& r: rules) {
                std::vector<std::pair<const void*, int>> atoms;
                atoms_of(r, g, atoms);
                if (atoms.empty()) return lower_error("a step of a recursion that reads nothing of it");
                for (size_t fresh = 0; fresh < atoms.size(); fresh++) {
                    g.atoms.clear();
                    for (size_t i = 0; i < atoms.size(); i++) g.atoms[atoms[i].first] = {spec, atoms[i].second, round_of(i, fresh)};
                    const bool step = std::exchange(in_step_, true);
                    auto x = apart([&] { return rel_body(r); });
                    in_step_ = step;
                    if (!x) return Unexpected(std::move(x).error());
                    spec->rules.push_back({to, atoms[fresh].second});
                    p->inputs.push_back(std::move(*x));
                }
            }
        }
        g.atoms.clear();
        for (size_t i = from; i < readings_.size(); i++) readings_[i].within = true;
        for (auto& x: p->inputs) x = as_a_set(x);
        g.plan = std::move(p);
        return {};
    }

    // The plans of one rule's variants differ: nothing of them is another's.
    Expected<PlanP> apart(const auto& lower)
    {
        auto plans = std::exchange(rels_, {});
        auto x = lower();
        rels_ = std::move(plans);
        return x;
    }

    static std::vector<SqlType> types_of_rel(l4ir::Rel::Ref r)
    {
        std::vector<SqlType> types;
        const auto ts = std::visit(overloaded{[](std::monostate) { return std::optional<logos::idl::SeqRef<int64_t>>{}; },
                                              [](const auto& x) { return std::optional<logos::idl::SeqRef<int64_t>>(x.types()); }}, r.idl_v_);
        for (size_t i = 0; ts && i < ts->size(); i++) types.push_back(l4::unpack((*ts)[i]));
        return types;
    }

    static std::string name_of_column(l4ir::Rel::Ref r, size_t c)
    {
        const auto ns = std::visit(overloaded{[](std::monostate) { return std::optional<std::string>{}; },
                                              [&](const auto& x) { return x.names() && c < x.names()->size() ? std::optional<std::string>((*x.names())[c]) : std::nullopt; }}, r.idl_v_);
        return ns.value_or(std::to_string(c + 1));
    }

    // In the plan for the new rows of the atom `fresh`: the atoms before it read all rows, those after it the ones that were there
    // before the last round, so that two new rows meet once.
    static Round round_of(size_t atom, size_t fresh) noexcept { return atom < fresh ? Round::all : atom == fresh ? Round::fresh : Round::before; }

    static BExprP equal(BExprP a, BExprP b)
    {
        auto e = std::make_shared<BExpr>();
        e->kind = BK::call;
        e->fn = Fn::eq;
        e->type = SqlType{TypeId::boolean};
        e->args = {std::move(a), std::move(b)};
        set_key(*e);
        return e;
    }

    // ---- a question to a recursion (docs/query-core-design.md, 9): magic sets

    // A relation of the group with the values of some columns known: in the recursion that is made for the question the relation 2n has
    // its rows, and 2n + 1 its questions.
    struct Form {
        int at{};
        std::vector<uint32_t> cols;
    };
    static constexpr size_t MaxForms = 64;
    // A round of it has few rows, or the question would not have been put: the tables are read by their indexes.
    static constexpr int64_t AskedRows = 16;

    struct Asking {
        Group& g;
        std::shared_ptr<RecursionSpec> spec;
        Plan& plan;
        std::vector<Form> forms;
    };

    static size_t form(Asking& a, int at, std::vector<uint32_t> cols)
    {
        for (size_t i = 0; i < a.forms.size(); i++) {
            if (a.forms[i].at == at && a.forms[i].cols == cols) return i;
        }
        const auto init = a.g.bindings[size_t(at)].init();
        const auto types = types_of_rel(init);
        std::string name = std::string(a.g.bindings[size_t(at)].name().value_or("")) + "[";
        std::vector<SqlType> known;
        for (const uint32_t c: cols) {
            name += (known.empty() ? "" : ", ") + (a.g.sql ? a.g.names[c] : name_of_column(init, c));
            known.push_back(types[c]);
        }
        name += "]";
        a.spec->rels.push_back({name, types, {}});
        a.spec->rels.push_back({"?" + name, std::move(known), {}});
        a.forms.push_back({at, std::move(cols)});
        return a.forms.size() - 1;
    }

    // The recursion that finds the rows of a relation by the values of `cols`; null: it would derive all of some relation.
    Expected<PlanP> asked(Group& g, int at, const std::vector<uint32_t>& cols)
    {
        const auto [known, fresh] = g.asked.try_emplace({at, cols});
        if (!fresh || std::ranges::any_of(g.bindings, [](const auto& b) { return bool(b.whole()); })) return known->second;
        auto p = std::make_shared<Plan>();
        p->kind = PK::recursion;
        Asking a{g, std::make_shared<RecursionSpec>(), *p, {}};
        p->recursion = a.spec;
        const size_t from = readings_.size();
        const bool step = std::exchange(in_step_, true);
        form(a, at, cols);
        bool all = false;
        for (size_t f = 0; f < a.forms.size() && !all; f++) {
            std::vector<l4ir::Rel::Ref> rules;
            rules_of(g.bindings[size_t(a.forms[f].at)].init(), rules);
            rules_of(*g.bindings[size_t(a.forms[f].at)].step(), rules);
            for (const auto& r: rules) {
                LOGOS_TRY(const bool made, derive(a, f, r));
                all = all || !made || a.forms.size() > MaxForms;
                if (all) break;
            }
        }
        in_step_ = step;
        g.atoms.clear();
        // What a question has found stays for the next one, and one that SQL asks gives its rows as they come.
        a.spec->streams = g.sql;
        if (g.sql && !std::ranges::all_of(p->inputs, [&](const PlanP& x) { return same_each_run(*x, a.spec.get()); })) all = true;
        if (all) {
            give_up(from, readings_.size());
            return PlanP{};
        }
        for (size_t i = from; i < readings_.size(); i++) readings_[i].within = true;
        for (auto& x: p->inputs) x = as_a_set(x);
        return known->second = std::move(p);
    }

    // A rule as a form of its head has it: the block's inputs, and the form's questions as the last one.
    struct Asked {
        struct In {
            l4ir::Rel::Ref rel;
            int lo{}, hi{};
            int atom{-1};               // of the group: the relation
            std::vector<int> needs;     // of a LATERAL: the columns that it reads
            bool lateral{};
            bool placed{};
            size_t form{};
            bool own{};                 // its rows are those of the question that the rule is for: the form's own, by the same values
        };
        std::vector<In> ins;
        std::vector<BExprP> conds, head;
        int width{}, all{};             // without the questions' columns, and with them
        std::vector<int> same;          // a column: the least one that it is equal to
        std::vector<bool> known;        // a column of what is placed

        // A column of what is placed that has the value of `c`, first one of the question; -1: none.
        int known_as(int c) const
        {
            for (int i = width; i < all; i++) {
                if (same[size_t(i)] == same[size_t(c)]) return i;
            }
            for (int i = 0; i < width; i++) {
                if (known[size_t(i)] && same[size_t(i)] == same[size_t(c)]) return i;
            }
            return -1;
        }
        BExprP known_as(const BExprP& e) const
        {
            std::vector<int> slots, map(size_t(all), 0);
            slots_of(*e, slots);
            for (const int s: slots) {
                map[size_t(s)] = known_as(s);
                if (map[size_t(s)] < 0) return {};
            }
            return steady_expr(e) ? remap(e, map) : BExprP{};
        }
        // Whether `e` has no more values than the tables have rows, and the questions. Another one may ask without an end: for x + 1, for
        // x + 2, ..
        bool bounded(const BExprP& e) const
        {
            const auto given = [&](int s) {
                return std::ranges::any_of(ins, [&](const In& in) { return in.atom < 0 && !in.lateral && s >= in.lo && s < in.hi; });
            };
            std::vector<int> slots;
            slots_of(*e, slots);
            if (std::ranges::all_of(slots, given)) return true;
            return plain_column(e) && (slots[0] >= width || std::ranges::any_of(ins, [&](const In& in) { return in.atom >= 0 && slots[0] >= in.lo && slots[0] < in.hi; }));
        }
        // The columns of an input whose values are known.
        std::map<uint32_t, BExprP> known_of(const In& in) const
        {
            std::map<uint32_t, BExprP> r;
            for (const auto& c: conds) {
                if (!by_key(*c)) continue;
                for (const size_t side: {0u, 1u}) {
                    const BExpr* const col = plain_column(c->args[side]);
                    if (!col || col->index < in.lo || col->index >= in.hi || !key_compatible(col->type, c->args[1 - side]->type)) continue;
                    if (auto x = known_as(c->args[1 - side])) r.try_emplace(uint32_t(col->index - in.lo), std::move(x));
                }
            }
            return r;
        }
    };

    // The rules of a form from one rule of its relation. False: an atom of the group has no column that is known.
    Expected<bool> derive(Asking& a, size_t f, l4ir::Rel::Ref r)
    {
        const Form of = a.forms[f];
        const std::vector<SqlType> types = types_of_rel(r);
        Asked rule;
        std::vector<std::pair<const void*, int>> atoms;
        atoms_of(r, a.g, atoms);
        const auto m = r.get_if<l4ir::Map::Ref>();
        std::optional<l4ir::Join::Ref> j;
        if (m) j = unplanned_join(m->input());
        std::vector<l4ir::Rel::Ref> ins;
        if (j && !j->pair() && (JoinKind(j->kind()) == JoinKind::inner || JoinKind(j->kind()) == JoinKind::cross)) {
            LOGOS_TRY(rule.head, list(m->scalars()));
            LOGOS_TRY(rule.conds, list(j->preds()));
            const auto is = j->inputs();
            for (size_t i = 0; i < is.size(); i++) ins.push_back(is[i]);
        }
        else {
            ins.push_back(r);
            for (size_t i = 0; i < types.size(); i++) rule.head.push_back(column_at(int(i), types[i]));
        }
        size_t found = 0;
        for (const auto& x: ins) {
            Asked::In in{x, rule.width, rule.width + int(l4::width(x)), -1, {}, is_apply(x), false, 0};
            if (const Let* const l = let_of(x); l && l->group.get() == &a.g) {
                in.atom = l->at;
                found++;
            }
            if (const auto ap = x.get_if<l4ir::Apply::Ref>()) {
                LOGOS_TRY(const auto corr, list(ap->corr()));
                for (const auto& e: corr) slots_of(*e, in.needs);
                if (ap->groups()) {
                    LOGOS_TRY(const auto vals, list(ap->vals()));
                    for (const auto& e: vals) slots_of(*e, in.needs);
                }
            }
            rule.width = in.hi;
            rule.ins.push_back(std::move(in));
        }
        if (found != atoms.size()) return false;
        rule.all = rule.width + int(of.cols.size());
        for (size_t i = 0; i < of.cols.size(); i++) {
            rule.conds.push_back(equal(rule.head[of.cols[i]], column_at(rule.width + int(i), types[of.cols[i]])));
        }
        rule.same.resize(size_t(rule.all));
        for (int i = 0; i < rule.all; i++) rule.same[size_t(i)] = i;
        for (const auto& c: rule.conds) {
            if (!by_key(*c)) continue;
            const auto &x = c->args[0], &y = c->args[1];
            if (x->kind != BK::column || y->kind != BK::column || !key_compatible(x->type, y->type)) continue;
            const int p = rule.same[size_t(x->index)], q = rule.same[size_t(y->index)];
            for (int& s: rule.same) {
                if (s == std::max(p, q)) s = std::min(p, q);
            }
        }
        rule.known.assign(size_t(rule.all), false);

        // In the order of what is known: what is not of the group first, as it makes more known.
        const auto place = [&](Asked::In& in) {
            in.placed = true;
            std::fill(rule.known.begin() + in.lo, rule.known.begin() + in.hi, true);
        };
        for (bool more = true; more;) {
            more = false;
            for (auto& in: rule.ins) {
                if (in.placed || in.atom >= 0) continue;
                if (in.lateral ? !std::ranges::all_of(in.needs, [&](int s) { return rule.known[size_t(s)]; }) : rule.known_of(in).empty()) continue;
                place(in);
                more = true;
            }
            if (more) continue;
            for (auto& in: rule.ins) {
                if (in.placed || in.atom < 0) continue;
                auto values = rule.known_of(in);
                std::erase_if(values, [&](const auto& v) { return !rule.bounded(v.second); });
                if (values.empty()) continue;
                std::vector<uint32_t> cols;
                std::vector<BExprP> question;
                bool own = true;
                for (const auto& [col, value]: values) {
                    own = own && value->kind == BK::column && value->index == rule.width + int(cols.size());
                    cols.push_back(col);
                    question.push_back(value);
                }
                in.form = form(a, in.atom, std::move(cols));
                in.own = own && in.form == f;
                // (One that asks for what was asked says nothing.)
                if (!in.own) { LOGOS_TRY_VOID(add_rule(a, f, rule, 2 * in.form + 1, question, a.spec->rels[2 * in.form + 1].types, true)); }
                place(in);
                more = true;
                break;
            }
        }
        if (std::ranges::any_of(rule.ins, [](const auto& in) { return in.atom >= 0 && !in.placed; })) return false;
        LOGOS_TRY_VOID(add_rule(a, f, rule, 2 * f, rule.head, types, false));
        return true;
    }

    // `head` over the rule's inputs, for the relation `to`. `asks`: over those that are placed alone, and of the LATERAL ones
    // those that a condition on what is placed reads, or another one of them.
    Expected<void> add_rule(Asking& a, size_t f, const Asked& rule, size_t to, const std::vector<BExprP>& head, const std::vector<SqlType>& types, bool asks)
    {
        std::vector<bool> in(rule.ins.size(), true);
        if (asks) {
            std::vector<int> read;
            for (const auto& c: rule.conds) {
                std::vector<int> slots;
                slots_of(*c, slots);
                if (std::ranges::all_of(slots, [&](int s) { return s >= rule.width || rule.known[size_t(s)]; })) read.append_range(slots);
            }
            std::ranges::fill(in, false);
            for (bool more = true; more;) {
                more = false;
                for (size_t i = 0; i < in.size(); i++) {
                    const auto& x = rule.ins[i];
                    if (in[i] || !x.placed || (x.lateral && std::ranges::none_of(read, [&](int s) { return s >= x.lo && s < x.hi; }))) continue;
                    in[i] = more = true;
                    read.append_range(x.needs);         // another LATERAL's, it may be
                }
            }
        }
        std::vector<int> map(size_t(rule.all), -1);
        std::vector<l4ir::Rel::Ref> ins;
        std::vector<const Asked::In*> atoms;
        int width = 0;
        for (size_t i = 0; i < in.size(); i++) {
            if (!in[i]) continue;
            for (int s = rule.ins[i].lo; s < rule.ins[i].hi; s++) map[size_t(s)] = width++;
            ins.push_back(rule.ins[i].rel);
            if (rule.ins[i].atom >= 0) atoms.push_back(&rule.ins[i]);
        }
        // A row of the form's own says that its question was asked.
        const auto own = std::ranges::find_if(atoms, &Asked::In::own);
        const std::vector<uint32_t> asked = a.forms[f].cols;
        for (size_t i = 0; i < asked.size(); i++) map[size_t(rule.width) + i] = own == atoms.end() ? width++ : map[size_t((*own)->lo) + asked[i]];
        std::vector<BExprP> conds;
        // (The last ones, the head's `column = the question's`, follow from the others where the question is read from a row of its own.)
        for (const auto& c: std::span(rule.conds).first(rule.conds.size() - (own == atoms.end() ? 0 : asked.size()))) {
            std::vector<int> slots;
            slots_of(*c, slots);
            if (std::ranges::all_of(slots, [&](int s) { return map[size_t(s)] >= 0; })) conds.push_back(remap(c, map));
        }
        for (size_t fresh = own == atoms.end() ? 0 : 1; fresh <= atoms.size(); fresh++) {
            a.g.atoms.clear();
            for (size_t i = 0; i < atoms.size(); i++) a.g.atoms[atoms[i]->rel.id()] = {a.spec, int(2 * atoms[i]->form), round_of(i + 1, fresh), AskedRows};
            a.g.atoms.try_emplace(nullptr);          // (a rule of it is being lowered, with no atom of it as well)
            PlanP q;
            if (own == atoms.end()) {
                q = std::make_shared<Plan>();
                q->kind = PK::relation;
                q->recursion = a.spec;
                q->cte = int(2 * f + 1);
                q->round = round_of(0, fresh);
                q->est = AskedRows;
                q->types = a.spec->rels[2 * f + 1].types;
                for (const uint32_t c: asked) q->names.push_back(a.g.sql ? a.g.names[c] : name_of_column(a.g.bindings[size_t(a.forms[f].at)].init(), c));
            }
            LOGOS_TRY(auto x, apart([&] { return block(ins, conds, {}, std::move(q), &map); }));
            auto p = std::make_shared<Plan>();
            p->kind = PK::project;
            p->in = std::move(x);
            p->types = types;
            p->names.resize(types.size());
            for (const auto& e: head) p->exprs.push_back(remap(e, map));
            a.spec->rules.push_back({to, fresh ? int(2 * atoms[fresh - 1]->form) : int(2 * f + 1)});
            a.plan.inputs.push_back(std::move(p));
        }
        return {};
    }

    Expected<PlanP> relation(Let& x, const void* reader, const std::vector<Want>& wants)
    {
        Group& g = *x.group;
        auto p = std::make_shared<Plan>();
        p->kind = PK::relation;
        p->cte = x.at;
        p->types = types_of_rel(x.binding.init());
        std::map<uint32_t, BExprP> by;
        for (const Want& w: wants) {
            if (w.equal()) by.try_emplace(w.col, w.val);
        }
        const auto bind = [&] {
            for (const auto& [col, val]: by) {
                p->bind_cols.push_back(col);
                p->exprs.push_back(val);
            }
        };
        if (!g.atoms.empty()) {
            const auto at = g.atoms.find(reader);
            if (at == g.atoms.end()) return lower_error("a recursion's relation is read elsewhere than in a rule's own block");
            p->round = at->second.round;
            p->recursion = at->second.of;
            p->cte = at->second.at;
            p->est = at->second.est;
            if (p->round != Round::fresh) bind();
            return p;
        }
        bind();
        if (!by.empty()) {
            LOGOS_TRY(auto q, asked(g, x.at, p->bind_cols));
            if (q) {
                p->recursion = q->recursion;
                p->cte = 0;
                p->asked = 1;
                p->inputs = {std::move(q)};
                return p;
            }
        }
        if (g.sql) return PlanP{};
        {
            if (!g.plan) {
                const bool step = std::exchange(in_step_, false);
                LOGOS_TRY_VOID(recursion(g));
                in_step_ = step;
            }
            p->inputs = {g.plan};
        }
        p->recursion = g.plan->recursion;
        return p;
    }

    // The rows of SQL's `WITH RECURSIVE .. UNION` that answer `wants`, by questions; null: it is not asked.
    Expected<PlanP> asked_union(l4ir::Binding::Ref b, const std::vector<std::string>& names, const std::vector<Want>& wants)
    {
        if (!env_.st) return PlanP{};
        auto g = std::make_shared<Group>();
        g->bindings = {b};
        g->sql = true;
        g->names = names;
        const auto at = lets_.emplace(b.work(), Let{b, {}, 0, g, 0}).first;
        // The step reads it once, and in its own block.
        std::vector<std::pair<const void*, int>> atoms;
        atoms_of(*b.step(), *g, atoms);
        Expected<PlanP> p{PlanP{}};
        if (!atoms.empty()) p = relation(at->second, nullptr, wants);
        lets_.erase(b.work());
        return p;
    }

    // The column of the rows of `work` that the column `c` of a step's rows is; -1: it is another value. (The binder refuses a step that
    // reads `work` on the padded side of an outer join.)
    Expected<int> passed_on(l4ir::Rel::Ref r, int c, int32_t work)
    {
        if (const auto g = r.get_if<l4ir::Get::Ref>()) return g->work() == work ? c : -1;
        if (const auto m = r.get_if<l4ir::Map::Ref>()) {
            LOGOS_TRY(const auto exprs, list(m->scalars()));
            const auto& e = exprs[size_t(c)];
            return e->kind == BK::column ? passed_on(m->input(), e->index, work) : -1;
        }
        if (const auto j = unplanned_join(r)) {
            for (const auto in: j->inputs()) {
                const int w = int(l4::width(in));
                if (c < w) return passed_on(in, c, work);
                c -= w;
            }
        }
        return -1;
    }

    Expected<PlanP> let(Let& x, const void* reader, std::vector<Want> wants)
    {
        std::erase_if(wants, [](const Want& w) { return !w.equal(); });        // a range may be most of the rows, which are computed for others too
        if (!wants.empty() && x.own < MaxOwn) {
            x.own++;
            LOGOS_TRY(auto own, rel(x.binding.init(), wants));
            if (found_by(*own, wants)) return own;
        }
        if (x.plan) {
            readings_.push_back({&x, reader, false, in_step_});
            several(x);
            return x.plan;
        }
        const size_t from = readings_.size();
        const bool step = std::exchange(in_step_, false);
        LOGOS_TRY(auto all, rel(x.binding.init()));
        in_step_ = step;
        for (size_t i = from; i < readings_.size(); i++) readings_[i].within = true;
        auto p = std::make_shared<Plan>();
        p->kind = PK::kept;
        p->types = all->types;
        p->names = all->names;
        p->program = std::string(x.binding.name().value_or(""));
        if (env_.st) p->reads = plan_rows(*env_.st, *all);
        p->inputs = {std::move(all)};
        readings_.push_back({&x, reader, false, in_step_});
        x.plan = std::move(p);
        several(x);
        return x.plan;
    }

    // `p`'s rows that `conds` are true of; by an index that the statement makes, in a frame.
    Expected<PlanP> picked(PlanP p, std::vector<BExprP> conds)
    {
        if (!env_.st || !std::ranges::any_of(conds, [](const BExprP& c) { return reads_frame(c); })) return filtered(std::move(p), conds);
        const int w = int(p->types.size());
        return plan_block(*env_.st, {Unit{{std::move(p), 0, w}, {}}}, std::move(conds), w);
    }

    Expected<PlanP> rel(l4ir::Rel::Ref r, std::vector<Want> wants)
    {
        wants_ = std::move(wants);
        auto p = rel(r);
        wants_.clear();
        return p;
    }

    // The input's column that has the values of `e`, or of which they are the same but for how they are written.
    static const BExpr* same_as(const BExprP& e)
    {
        return plain_column(e->kind == BK::call && e->fn == Fn::trim_scale ? e->args[0] : e);
    }

    // Those that are on columns of the input, given by `exprs`.
    static std::vector<Want> through(const std::vector<Want>& wants, const std::vector<BExprP>& exprs)
    {
        std::vector<Want> r;
        for (const Want& w: wants) {
            if (w.col >= exprs.size()) continue;
            if (const BExpr* c = same_as(exprs[w.col])) r.push_back(want_at(w, uint32_t(c->index), c->type));
        }
        return r;
    }

    static std::vector<Want> between(const std::vector<Want>& wants, size_t lo, size_t hi)
    {
        std::vector<Want> r;
        for (const Want& w: wants) {
            if (w.col >= lo && w.col < hi) r.push_back(want_at(w, uint32_t(w.col - lo), w.cond->args[w.side]->type));
        }
        return r;
    }

    // Those that all rows of a class answer alike, one of which stands for the others: not on a column by whose collation
    // equal texts have other bytes.
    static std::vector<Want> of_classes(std::vector<Want> wants, const std::vector<SqlType>& types)
    {
        std::erase_if(wants, [&](const Want& w) { return w.col >= types.size() || collate_nondeterministic(types[w.col].coll); });
        return wants;
    }

    // `r`'s rows that `conds` are true of, read by the values of `cols`, a frame's; null: that costs as much as all of it.
    Expected<PlanP> by_values(l4ir::Rel::Ref r, const std::vector<SqlType>& types, const std::vector<std::pair<uint32_t, SqlType>>& cols,
                              const std::vector<BExprP>& conds, std::vector<Want> more = {})
    {
        for (uint32_t i = 0; i < cols.size(); i++) more.push_back(want_of_frame(cols[i].first, types[cols[i].first], i, cols[i].second));
        LOGOS_TRY(auto p, lower_under(r, conds, std::move(more)));
        return found_by_frame(*p) ? p : PlanP{};
    }

    // ---- conditions on their way down (docs/sql-plan-conditions-design.md, P1)

    std::vector<BExprP> under_;         // of the join or the projection lowered next: what its rows are asked to be; it computes them

    static std::optional<l4ir::Join::Ref> unplanned_join(l4ir::Rel::Ref r)
    {
        auto j = r.get_if<l4ir::Join::Ref>();
        if (!j || !j->unplanned() || j->dl()) return std::nullopt;
        return *j;
    }

    static bool is_apply(l4ir::Rel::Ref r) { return bool(r.get_if<l4ir::Apply::Ref>()); }

    // `e`'s slots moved by `by`: those of a row of `width`.
    static BExprP moved(const BExprP& e, int by, int width)
    {
        std::vector<int> map(static_cast<size_t>(width));
        for (int i = 0; i < width; i++) map[size_t(i)] = i + by;
        return remap(e, map);
    }

    // The kind of an outer join with the slots [lo, mid) and [mid, hi), of whose rows `conds` are asked: one that refuses
    // the rows padded on a side makes them needless.
    static JoinKind reduced(JoinKind k, const std::vector<BExprP>& conds, int lo, int mid, int hi)
    {
        auto refused = [&](int a, int b) { return std::ranges::any_of(conds, [&](const BExprP& c) { return refuses_nulls(c, a, b); }); };
        if ((k == JoinKind::left || k == JoinKind::full) && refused(mid, hi)) k = k == JoinKind::left ? JoinKind::inner : JoinKind::right;
        if ((k == JoinKind::right || k == JoinKind::full) && refused(lo, mid)) k = k == JoinKind::right ? JoinKind::inner : JoinKind::left;
        return k == JoinKind::cross ? JoinKind::inner : k;
    }

    // Whether a condition says nothing of the rows it is computed on, by an error or otherwise: below a view it is computed
    // on rows that the view does not show.
    static bool harmless(const BExprP& e)
    {
        const auto all = [](const std::vector<BExprP>& v) { return std::ranges::all_of(v, harmless); };
        switch (e->kind) {
            case BK::constant: case BK::param: case BK::column: case BK::outer: return true;
            case BK::is_null: case BK::is_bool: case BK::is_distinct: case BK::in_list: return all(e->args) && all(e->items);
            case BK::cast: return is_integer(e->type.id) && is_integer(e->args[0]->type.id) && plain_column(e) && harmless(e->args[0]);
            case BK::call:
                switch (e->fn) {
                    case Fn::and_: case Fn::or_: case Fn::not_: case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: return all(e->args);
                    default: return false;
                }
            default: return false;
        }
    }

    // Whether `r` has more in it than tables joined and their columns: a group, a subquery for each row.
    static bool computed(l4ir::Rel::Ref r)
    {
        if (const auto m = r.get_if<l4ir::Map::Ref>()) return computed(m->input());
        if (const auto j = r.get_if<l4ir::Join::Ref>()) {
            const auto ins = j->inputs();
            for (size_t i = 0; i < ins.size(); i++) {
                if (computed(ins[i])) return true;
            }
            return false;
        }
        return !r.get_if<l4ir::Get::Ref>();
    }

    // `r`'s rows that `conds` (steady, over its columns, each reading some) are true of: computed on the way as far below as
    // they can be, and nowhere again.
    Expected<PlanP> lower_under(l4ir::Rel::Ref r, std::vector<BExprP> conds, std::vector<Want> wants)
    {
        if (conds.empty() || !env_.st) {
            LOGOS_TRY(auto p, rel(r, std::move(wants)));
            return filtered(std::move(p), conds);
        }
        if (unplanned_join(r)) {
            under_ = std::move(conds);
            return rel(r, std::move(wants));
        }
        if (const auto x = r.get_if<l4ir::LetRec::Ref>(); x && x->body()) {
            LOGOS_TRY_VOID(begin(*x));
            return lower_under(*x->body(), std::move(conds), std::move(wants));
        }
        const int w = int(l4::width(r));
        if (auto g = r.get_if<l4ir::Get::Ref>(); g && !g->dl() && !let_of(r)) {
            for (const Want& x: wants) conds.push_back(x.cond);
            LOGOS_TRY(auto p, rel(r));
            return plan_block(*env_.st, {Unit{{std::move(p), 0, w}, {}}}, std::move(conds), w);
        }
        for (const auto& c: conds) wants_of(c, 0, w, wants);
        if (auto m = r.get_if<l4ir::Map::Ref>()) {
            const auto body = m->input();
            const auto j = body.get_if<l4ir::Join::Ref>();
            if (!j || !j->dl()) {
                LOGOS_TRY(const auto exprs, list(m->scalars()));
                std::vector<BExprP> here;
                std::optional<bool> dear;
                for (auto& c: conds) {
                    std::vector<int> slots;
                    slots_of(*c, slots);
                    // Rows that are dear to compute are kept over the runs of a frame, unless an index finds them (`wants`).
                    const bool framed = reads_frame(c);
                    if (framed && !dear) dear = computed(body);
                    const bool below = !(framed && *dear) && harmless(c) && std::ranges::all_of(slots, [&](int i) { return plain_column(exprs[size_t(i)]) != nullptr; });
                    (below ? under_ : here).push_back(std::move(c));
                }
                LOGOS_TRY(auto p, rel(r, std::move(wants)));
                return picked(std::move(p), std::move(here));
            }
        }
        LOGOS_TRY(auto p, rel(r, std::move(wants)));
        return picked(std::move(p), std::move(conds));
    }

    Expected<void> begin(const l4ir::LetRec::Ref& n)
    {
        for (size_t i = 0; i < n.bindings().size(); i++) {
            const auto b = n.bindings()[i];
            if (const auto number = b.group()) {
                if (lets_.contains(b.work())) continue;
                auto g = std::make_shared<Group>();
                for (size_t j = i; j < n.bindings().size() && n.bindings()[j].group() == number; j++) {
                    lets_.try_emplace(n.bindings()[j].work(), Let{n.bindings()[j], {}, 0, g, int(j - i)});
                    g->bindings.push_back(n.bindings()[j]);
                }
                continue;
            }
            if (b.step()) return lower_error("a LetRec with a body and a step of no group");
            lets_.try_emplace(b.work(), Let{b, {}, 0, {}, 0});
        }
        return {};
    }

    // An unplanned join, its rows that `under` are true of.
    Expected<PlanP> joined(const l4ir::Join::Ref& n, std::vector<BExprP> under, const std::vector<Want>& wants)
    {
        const auto ins = n.inputs();
        const JoinKind kind = JoinKind(n.kind());
        if (!n.pair() && (kind == JoinKind::inner || kind == JoinKind::cross)) {
            LOGOS_TRY(auto cs, list(n.preds()));
            cs.append_range(std::move(under));
            std::vector<l4ir::Rel::Ref> rs;
            for (size_t i = 0; i < ins.size(); i++) rs.push_back(ins[i]);
            return block(std::move(rs), std::move(cs), wants);
        }
        if (ins.size() != 2) return lower_error("an unplanned join of two inputs, not two");
        const int lw = int(l4::width(ins[0])), width = lw + int(l4::width(ins[1]));
        LOGOS_TRY(auto cond, opt(n.pred()));
        std::vector<BExprP> on;
        if (cond) conjuncts_of(cond, on);
        std::vector<BExprP> all = under;
        for (const Want& w: wants) all.push_back(w.cond);
        const JoinKind k = reduced(kind, all, 0, lw, width);
        const bool lateral = is_apply(ins[0]) || is_apply(ins[1]);
        if (k == JoinKind::inner && !lateral) {
            on.append_range(std::move(under));
            return block({ins[0], ins[1]}, std::move(on), wants);
        }
        std::vector<Unit> units;
        for (size_t i = 0; i < 2; i++) {
            const int at = i ? lw : 0, end = i ? width : lw;
            const bool padded = k == JoinKind::full || k == (i ? JoinKind::left : JoinKind::right);     // its rows padded, or not all matched
            const bool kept = k == JoinKind::full || k == (i ? JoinKind::right : JoinKind::left);
            const auto side = ins[i];
            // A table that is padded is read by the rows of the other side, if at all: the conditions are plan_outer_join's.
            const bool table = k == JoinKind::left && padded && side.get_if<l4ir::Get::Ref>();
            // What is asked of the join holds for the rows of a side that it does not pad, and ON for those of a side that it does not keep.
            std::vector<BExprP> own;
            auto take = [&](std::vector<BExprP>& from) {
                std::erase_if(from, [&](const BExprP& c) {
                    if (!moves_to(c, at, end)) return false;
                    own.push_back(moved(c, -at, width));
                    return true;
                });
            };
            if (!is_apply(side)) {
                if (!padded) take(under);
                if (!kept && !table) take(on);
            }
            std::vector<Want> asked;
            if (!padded) asked = between(wants, size_t(at), size_t(end));
            if (!kept && !table) {
                for (const auto& c: on) wants_of(c, at, end, asked);
            }
            LOGOS_TRY(auto u, lower_under(side, std::move(own), std::move(asked)));
            units.push_back(Unit{{std::move(u), at, end}, {}});
        }
        LOGOS_TRY(auto p, plan_outer_join(*env_.st, k, units[0].plan, units[1].plan, on.empty() ? BExprP{} : binder_impl::and_all(on), 0, lw, width));
        return filtered(std::move(p), under);
    }

    // An inner join of `ins`, its conjuncts `cs` over their columns side by side.
    // `last`: one more input, lowered already. `frames`: what the LATERAL ones read, over the block that they were written for, is there in
    // this one.
    Expected<PlanP> block(std::vector<l4ir::Rel::Ref> ins, std::vector<BExprP> cs, const std::vector<Want>& wants, PlanP last = {},
                          const std::vector<int>* frames = nullptr)
    {
        for (const Want& w: wants) cs.push_back(w.cond);
        // An input that is an inner join itself, or an outer one that need not be: its inputs are this one's.
        int width = 0;
        for (const auto& x: ins) width += int(l4::width(x));
        for (size_t i = 0, at = 0; i < ins.size();) {
            const int w = int(l4::width(ins[i]));
            const auto j = unplanned_join(ins[i]);
            if (j) {
                const auto js = j->inputs();
                bool lateral = false;
                for (size_t c = 0; c < js.size(); c++) lateral |= is_apply(js[c]);
                const JoinKind kind = JoinKind(j->kind());
                const bool block = !j->pair() && (kind == JoinKind::inner || kind == JoinKind::cross);
                const int lw = int(l4::width(js[0]));
                if (!lateral && (block || reduced(kind, cs, int(at), int(at) + lw, int(at) + w) == JoinKind::inner)) {
                    std::vector<BExprP> own;
                    if (block) { LOGOS_TRY(own, list(j->preds())); }
                    else {
                        LOGOS_TRY(auto cond, opt(j->pred()));
                        if (cond) conjuncts_of(cond, own);
                    }
                    for (const auto& c: own) cs.push_back(moved(c, int(at), w));
                    std::vector<l4ir::Rel::Ref> more;
                    for (size_t c = 0; c < js.size(); c++) more.push_back(js[c]);
                    ins.erase(ins.begin() + ptrdiff_t(i));
                    ins.insert(ins.begin() + ptrdiff_t(i), more.begin(), more.end());
                    // What came with it may refuse the rows that one before it pads.
                    i = at = 0;
                    continue;
                }
            }
            at += size_t(w);
            i++;
        }
        std::vector<Unit> units;
        int at = 0;
        for (const auto& x: ins) {
            const int w = int(l4::width(x));
            if ((x.get_if<l4ir::Get::Ref>() && !let_of(x)) || x.get_if<l4ir::Apply::Ref>()) {
                const size_t from = readings_.size();
                LOGOS_TRY(auto u, rel(x));
                if (frames && is_lateral_unit(u)) {
                    u = std::make_shared<Plan>(*u);
                    for (auto& e: u->exprs) e = remap(e, *frames);
                }
                units.push_back(Unit{{std::move(u), at, at + w}, {}, {}});
                if (const auto a = x.get_if<l4ir::Apply::Ref>(); a && a->groups()) {
                    units.back().groups = [this, a = *a, from, to = readings_.size(), frames]() -> Expected<Groups> {
                        give_up(from, to);
                        Groups g;
                        LOGOS_TRY(g.rows, rel(*a.groups()));
                        LOGOS_TRY(g.vals, list(a.vals()));
                        for (auto& e: g.vals) e = frames ? remap(e, *frames) : e;
                        LOGOS_TRY(g.none, list(a.none()));
                        return g;
                    };
                }
                at += w;
                continue;
            }
            std::vector<BExprP> own;
            if (unplanned_join(x) || x.get_if<l4ir::Map::Ref>() || x.get_if<l4ir::LetRec::Ref>()) {
                const bool view = !unplanned_join(x);
                std::erase_if(cs, [&](const BExprP& c) {
                    if (!moves_to(c, at, at + w) || (view && !harmless(c))) return false;
                    own.push_back(moved(c, -at, width));
                    return true;
                });
            }
            std::vector<Want> asked;
            for (const auto& c: cs) wants_of(c, at, at + w, asked);
            LOGOS_TRY(auto u, lower_under(x, own, asked));
            std::function<Expected<PlanP>(const std::vector<std::pair<uint32_t, SqlType>>&)> by;
            // Run in a frame of the join's, it cannot read the one around.
            if (!reads_frame(*u)) {
                std::erase_if(asked, [&](const Want& a) { return reads_frame(a.cond); });
                by = [this, x, types = u->types, own, asked](const std::vector<std::pair<uint32_t, SqlType>>& cols) { return by_values(x, types, cols, own, asked); };
            }
            units.push_back(Unit{{std::move(u), at, at + w}, std::move(by), {}});
            at += w;
        }
        if (last) {
            const int w = int(last->types.size());
            units.push_back(Unit{{std::move(last), at, at + w}, {}, {}});
            at += w;
        }
        return plan_block(*env_.st, std::move(units), std::move(cs), at);
    }

    // ---- P6: Datalog's rules

    // `e` with each frame value (BK::outer) `to(index)`.
    static BExprP map_outer(const BExprP& e, const std::function<BExprP(const BExpr&)>& to)
    {
        if (!e) return e;
        if (e->kind == BK::outer) return to(*e);
        auto c = std::make_shared<BExpr>(*e);
        for (size_t i = 0; i < row_args(*c); i++) c->args[i] = map_outer(c->args[i], to);
        c->lhs = map_outer(c->lhs, to);
        for (auto& a: c->items) a = map_outer(a, to);
        c->else_ = map_outer(c->else_, to);
        set_key(*c);
        return c;
    }

    // An Apply's frame values in `e` as the values `corr` (over the block's row).
    static BExprP subst(const BExprP& e, const std::vector<BExprP>& corr)
    {
        return map_outer(e, [&](const BExpr& o) { return corr.at(size_t(o.index)); });
    }

    // A frame value of an aggregate's body as the input row's column `frame[index]`.
    static BExprP reframe(const BExprP& e, const std::vector<int>* frame)
    {
        if (!frame) return e;
        return map_outer(e, [&](const BExpr& o) {
            auto c = std::make_shared<BExpr>(o);
            c->index = frame->at(size_t(o.index));
            set_key(*c);
            return c;
        });
    }

    Expected<std::vector<std::pair<uint32_t, BExprP>>> keyed(const l4ir::Get::Ref& g, const std::vector<BExprP>& corr,
                                                             const std::vector<int>* frame)
    {
        std::vector<std::pair<uint32_t, BExprP>> r;
        LOGOS_TRY(auto ks, list(g.keys()));
        const auto bc = g.bind_cols();
        if (ks.size() != (bc ? bc->size() : 0)) return lower_error("a Datalog relation's keys unpaired with its columns");
        for (size_t i = 0; i < ks.size(); i++) r.emplace_back(uint32_t((*bc)[i]), reframe(subst(ks[i], corr), frame));
        return r;
    }

    Expected<Relation*> dl_rel(const l4ir::Get::Ref& g)
    {
        if (!g.dl()) return lower_error("a Datalog literal of no relation");
        return object(env_.relations, *g.dl(), "Datalog relation");
    }

    // A rule's body (an aggregate's: `frame`, its frame values the input row's columns),
    // planned by the row engine's planner.
    Expected<DlPlanned> dl_block(const l4ir::Join::Ref& j, bool in_aggregate, const std::vector<BExprP>& after, const std::vector<int>* frame)
    {
        DlBlock b;
        const auto ins = j.inputs();
        const auto lits = j.lits();
        int at = 0;
        for (size_t i = 0; i < ins.size(); i++) {
            DlUnit u;
            u.lit = lits ? int((*lits)[i]) : -1;
            const size_t w = l4::width(ins[i]);
            u.lo = at;
            u.hi = at + int(w);
            at = u.hi;
            LOGOS_TRY_VOID(ins[i].visit(overloaded{
                [&](const l4ir::Get::Ref& g) -> Expected<void> {
                    u.kind = DlUnit::Kind::atom;
                    LOGOS_TRY(u.rel, dl_rel(g));
                    LOGOS_TRY(u.fixed, keyed(g, {}, frame));
                    return {};
                },
                [&](const l4ir::Apply::Ref& a) -> Expected<void> {
                    if (a.input()) return lower_error("a Datalog literal's Apply with an input");
                    LOGOS_TRY(auto corr, list(a.corr()));
                    const auto inner = a.inner();
                    if (auto g = inner.get_if<l4ir::Get::Ref>()) {
                        u.kind = a.kind() == 5 ? DlUnit::Kind::negation : DlUnit::Kind::atom;
                        LOGOS_TRY(u.rel, dl_rel(*g));
                        LOGOS_TRY(u.fixed, keyed(*g, corr, frame));
                        return {};
                    }
                    if (auto m = inner.get_if<l4ir::Map::Ref>()) {
                        u.kind = DlUnit::Kind::extend;
                        LOGOS_TRY(auto xs, list(m->scalars()));
                        if (xs.size() != 1) return lower_error("a Datalog assignment of other than one value");
                        u.exprs.push_back(reframe(subst(xs[0], corr), frame));
                        return {};
                    }
                    if (auto f = inner.get_if<l4ir::FlatMap::Ref>()) {
                        u.kind = DlUnit::Kind::range;
                        LOGOS_TRY(auto xs, list(f->range()));
                        for (const auto& x: xs) u.exprs.push_back(reframe(subst(x, corr), frame));
                        return {};
                    }
                    if (auto g = inner.get_if<l4ir::Reduce::Ref>()) {
                        u.kind = DlUnit::Kind::apply;
                        for (const auto& c: corr) u.corr.push_back(reframe(c, frame));
                        const l4ir::Reduce::Ref red = *g;
                        u.sub = [this, red](const std::vector<int>& fr) { return dl_aggregate(red, fr); };
                        return {};
                    }
                    return lower_error("a Datalog literal's Apply of another kind");
                },
                [&](const auto&) -> Expected<void> { return lower_error("a Datalog literal of another kind"); }}));
            const auto ts = std::visit(overloaded{[](std::monostate) { return std::optional<logos::idl::SeqRef<int64_t>>{}; },
                                                  [](const auto& x) { return std::optional<logos::idl::SeqRef<int64_t>>(x.types()); }},
                                       ins[i].idl_v_);
            if (ts) {
                for (size_t k = 0; k < ts->size(); k++) u.types.push_back(l4::unpack((*ts)[k]));
            }
            b.units.push_back(std::move(u));
        }
        b.width = at;
        LOGOS_TRY(auto ps, list(j.preds()));
        for (const auto& e: ps) b.preds.push_back(reframe(e, frame));
        std::vector<BExprP> aft;
        for (const auto& e: after) aft.push_back(reframe(e, frame));
        return plan_dl_block(b, env_.delta_lit, in_aggregate, aft);
    }

    // An aggregate of a body: its plan per row of the input, the frame's values its columns.
    Expected<PlanP> dl_aggregate(const l4ir::Reduce::Ref& red, const std::vector<int>& frame)
    {
        const auto body = red.input();   // get_if points into it
        auto j = body.get_if<l4ir::Join::Ref>();
        if (!j || !j->dl()) return lower_error("a Datalog aggregate not over a Datalog body");
        const auto as = red.aggs();
        if (!as || as->size() != 1) return lower_error("a Datalog aggregate of other than one function");
        LOGOS_TRY(AggSpec spec, agg((*as)[0]));
        std::vector<BExprP> after;
        if (spec.arg) after.push_back(spec.arg);
        if (spec.arg2) after.push_back(spec.arg2);
        after.insert(after.end(), spec.witnesses.begin(), spec.witnesses.end());
        LOGOS_TRY(auto d, dl_block(*j, true, after, &frame));
        if (spec.arg) spec.arg = remap(reframe(spec.arg, &frame), d.col);
        if (spec.arg2) spec.arg2 = remap(reframe(spec.arg2, &frame), d.col);
        for (auto& w: spec.witnesses) w = remap(reframe(w, &frame), d.col);
        auto p = std::make_shared<Plan>();
        common(*p, red);
        p->kind = PK::aggregate;
        p->in = std::move(d.plan);
        p->aggs.push_back(std::move(spec));
        return p;
    }

    template <class T> Expected<T> object(const std::vector<T>& v, uint32_t i, const char* what)
    {
        if (i >= v.size()) return lower_error(std::format("{} {} of an environment of {}", what, i, v.size()));
        return v[i];
    }

    Expected<std::vector<BExprP>> list(logos::idl::SeqRef<l4ir::Scalar> xs)
    {
        std::vector<BExprP> r;
        r.reserve(xs.size());
        for (size_t i = 0; i < xs.size(); i++) {
            LOGOS_TRY(auto e, scalar(xs[i]));
            r.push_back(std::move(e));
        }
        return r;
    }

    Expected<std::vector<BExprP>> list(std::optional<logos::idl::SeqRef<l4ir::Scalar>> xs)
    {
        if (!xs) return std::vector<BExprP>{};
        return list(*xs);
    }

    Expected<BExprP> opt(std::optional<l4ir::Scalar::Ref> x)
    {
        if (!x) return BExprP{};
        return scalar(*x);
    }

    static std::vector<bool> bools(std::optional<std::span<const uint8_t>> b)
    {
        if (!b) return {};
        return std::vector<bool>(b->begin(), b->end());
    }

    template <class N> void common(Plan& p, const N& n)
    {
        const auto ts = n.types();
        p.types.reserve(ts.size());
        for (size_t i = 0; i < ts.size(); i++) p.types.push_back(l4::unpack(ts[i]));
        if (auto ns = n.names()) {
            p.names.reserve(ns->size());
            for (size_t i = 0; i < ns->size(); i++) p.names.emplace_back((*ns)[i]);
        }
        if (auto os = n.origins()) {
            for (size_t i = 0; i < os->size(); i++) {
                const uint64_t v = uint64_t((*os)[i]);
                p.origins.push_back(ColumnOrigin{uint32_t(v >> 16), int16_t(uint16_t(v))});
            }
        }
        p.coll_explicit = bools(n.cexp());
        if (auto u = n.used()) p.cols_used = std::make_shared<std::vector<uint8_t>>(u->begin(), u->end());
    }

    Expected<AggSpec> agg(l4ir::Agg::Ref a)
    {
        if (!a) return lower_error("an aggregate of no kind");
        AggSpec s;
        s.fn = AggFn(a.func());
        s.type = l4::unpack(a.ty());
        s.distinct = a.distinct().value_or(0);
        LOGOS_TRY(s.arg, opt(a.arg()));
        LOGOS_TRY(s.arg2, opt(a.arg2()));
        LOGOS_TRY(s.order, list(a.order()));
        s.desc = bools(a.desc());
        s.nulls_first = bools(a.nulls_first());
        LOGOS_TRY(s.filter, opt(a.filter()));
        s.json_flags = a.json_flags().value_or(0);
        LOGOS_TRY(s.raw, opt(a.raw()));
        LOGOS_TRY(s.raw2, opt(a.raw2()));
        LOGOS_TRY(s.witnesses, list(a.witnesses()));
        LOGOS_TRY(s.direct, list(a.direct()));
        return s;
    }

    Expected<PlanP> rel_body(l4ir::Rel::Ref r)
    {
        const auto wants = std::exchange(wants_, {});
        auto under = std::exchange(under_, {});
        auto p = std::make_shared<Plan>();
        Plan& q = *p;   // an unplanned join's plan is the planner's: `p` then another node
        auto in = [&](l4ir::Rel::Ref x) -> Expected<PlanP> { return rel(x); };
        LOGOS_TRY_VOID(r.visit(overloaded{
            [&](const l4ir::Values::Ref& n) -> Expected<void> {
                common(q, n);
                if (n.unit()) {
                    q.kind = PK::one;
                    return {};
                }
                q.kind = PK::values;
                if (!n.rows()) return lower_error("Values without rows");
                const auto rows = *n.rows();
                q.rows.reserve(rows.size());
                for (size_t i = 0; i < rows.size(); i++) {
                    LOGOS_TRY(auto row, list(rows[i].items()));
                    q.rows.push_back(std::move(row));
                }
                return {};
            },
            [&](const l4ir::Get::Ref& n) -> Expected<void> {
                common(q, n);
                if (n.dl()) return lower_error("a Datalog relation outside a Datalog body");
                if (auto t = n.table()) {
                    q.kind = PK::scan;
                    LOGOS_TRY(q.table, object(env_.tables, *t, "table"));
                }
                else if (auto x = n.ext()) {
                    q.kind = PK::external;
                    LOGOS_TRY(q.ext, object(env_.externals, *x, "external relation"));
                }
                else if (Let* const x = let_of(r)) {
                    if (x->group) {
                        LOGOS_TRY(p, relation(*x, r.id(), wants));
                        for (size_t i = 0; n.names() && i < n.names()->size(); i++) p->names.emplace_back((*n.names())[i]);
                        p->names.resize(p->types.size());
                        return {};
                    }
                    LOGOS_TRY(p, let(*x, r.id(), wants));
                    return {};
                }
                else if (auto w = n.work()) {
                    q.kind = PK::worktable;
                    q.cte = *w;
                    if (few_.contains(*w)) q.est = AskedRows;
                }
                else {
                    return lower_error("a Get of no source");
                }
                q.pattern = n.pattern().value_or(-1);
                if (auto b = n.bind_cols()) {
                    for (size_t i = 0; i < b->size(); i++) q.bind_cols.push_back(uint32_t((*b)[i]));
                }
                LOGOS_TRY(q.exprs, list(n.keys()));
                q.index = n.index().value_or(0);
                LOGOS_TRY(q.lo, opt(n.lo()));
                LOGOS_TRY(q.hi, opt(n.hi()));
                q.lo_strict = n.strict().value_or(0) & 1;
                q.hi_strict = (n.strict().value_or(0) >> 1) & 1;
                LOGOS_TRY(q.in_items, list(n.in_items()));
                if (auto g = n.gin()) { LOGOS_TRY(q.gin, object(env_.gins, *g, "GIN read")); }
                if (auto pr = n.part()) { LOGOS_TRY(q.part, object(env_.parts, *pr, "partitioned read")); }
                if (!wants.empty() && env_.st && q.kind == PK::scan && !q.index && !q.part) {
                    std::vector<BExprP> cs;
                    for (const Want& w: wants) cs.push_back(w.cond);
                    LOGOS_TRY(auto by, plan_block(*env_.st, {Unit{{p, 0, int(q.types.size())}, {}}}, std::move(cs), int(q.types.size())));
                    const Plan& read = by->kind == PK::filter ? *by->in : *by;
                    if (read.kind == PK::scan && (read.index || read.part || read.keyed)) p = std::move(by);
                }
                return {};
            },
            [&](const l4ir::Filter::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::filter;
                LOGOS_TRY(q.pred, scalar(n.pred()));
                auto asked = wants;
                wants_of(q.pred, 0, int(q.types.size()), asked);
                LOGOS_TRY(q.in, rel(n.input(), std::move(asked)));
                return {};
            },
            [&](const l4ir::Map::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::project;
                const auto body = n.input();   // get_if points into it
                if (auto j = body.get_if<l4ir::Join::Ref>(); j && j->dl()) {
                    // P6: a Datalog rule, its head over its body.
                    LOGOS_TRY(auto head, list(n.scalars()));
                    LOGOS_TRY(auto d, dl_block(*j, false, head, nullptr));
                    q.in = std::move(d.plan);
                    for (const auto& e: head) q.exprs.push_back(remap(e, d.col));
                    return {};
                }
                LOGOS_TRY(q.exprs, list(n.scalars()));
                if (under.empty()) {
                    LOGOS_TRY(q.in, rel(n.input(), through(wants, q.exprs)));
                    return {};
                }
                for (auto& c: under) c = over_columns(c, q.exprs);      // (lower_under's: all of plain columns)
                LOGOS_TRY(q.in, lower_under(n.input(), std::move(under), through(wants, q.exprs)));
                return {};
            },
            [&](const l4ir::Join::Ref& n) -> Expected<void> {
                const auto ins = n.inputs();
                if (n.dl()) return lower_error("a Datalog body not under its head or an aggregate");
                if (n.unplanned()) {
                    // P3: the planner's.
                    if (!env_.st) return lower_error("an unplanned join without a store to plan it by");
                    LOGOS_TRY(p, joined(n, std::move(under), wants));
                    return {};
                }
                common(q, n);
                if (ins.size() != 2) return lower_error(std::format("a planned join of {} inputs", ins.size()));
                q.kind = n.bind() ? PK::bind_join : PK::join;
                q.join = JoinKind(n.kind());
                LOGOS_TRY(q.in, in(ins[0]));
                LOGOS_TRY(q.in2, in(ins[1]));
                LOGOS_TRY(q.pred, opt(n.pred()));
                LOGOS_TRY(q.exprs, list(n.lkeys()));
                LOGOS_TRY(q.exprs2, list(n.rkeys()));
                return {};
            },
            [&](const l4ir::Reduce::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::aggregate;
                LOGOS_TRY(q.exprs, list(n.keys()));
                LOGOS_TRY(q.in, rel(n.input(), through(of_classes(wants, q.types), q.exprs)));
                if (auto as = n.aggs()) {
                    q.aggs.reserve(as->size());
                    for (size_t i = 0; i < as->size(); i++) {
                        LOGOS_TRY(auto a, agg((*as)[i]));
                        q.aggs.push_back(std::move(a));
                    }
                }
                q.count_rows = n.count_rows().value_or(0) || counts_rows(q);
                return {};
            },
            [&](const l4ir::Distinct::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::distinct;
                LOGOS_TRY(q.exprs, list(n.keys()));
                q.ndistinct = int(n.on().value_or(0));
                // Under ON what is asked of its columns only: another condition would change which row of a class comes first.
                auto w = of_classes(wants, q.types);
                const auto asks_key = [&](const Want& x) {
                    return std::ranges::any_of(q.exprs, [&](const BExprP& e) { return e->kind == BK::column && e->index == int(x.col); });
                };
                if (q.ndistinct) w.clear();
                else if (!q.exprs.empty()) std::erase_if(w, [&](const Want& x) { return !asks_key(x); });
                LOGOS_TRY(q.in, rel(n.input(), std::move(w)));
                if (q.exprs.empty()) q.in = as_a_set(q.in);
                return {};
            },
            [&](const l4ir::TopK::Ref& n) -> Expected<void> {
                common(q, n);
                LOGOS_TRY(q.in, rel(n.input(), n.limit() || n.offset() ? std::vector<Want>{} : wants));
                LOGOS_TRY(q.exprs, list(n.keys()));
                q.desc = bools(n.desc());
                q.nulls_first = bools(n.nulls_first());
                LOGOS_TRY(q.limit, opt(n.limit()));
                LOGOS_TRY(q.offset, opt(n.offset()));
                q.with_ties = n.ties().value_or(0);
                if (n.presorted() || (!q.limit && !q.offset)) {
                    q.kind = n.presorted() ? PK::limit : PK::sort;
                    if (q.kind == PK::limit && q.limit && q.in->kind == PK::sort) q.in->order = order_read(*env_.st, *q.in);
                    return {};
                }
                // ORDER BY then LIMIT: a sort under the limit, its keys WITH TIES'.
                auto s = std::make_shared<Plan>();
                s->kind = PK::sort;
                s->types = q.types;
                s->names = q.names;
                s->in = std::move(q.in);
                s->exprs = q.exprs;
                s->desc = std::move(q.desc);
                s->nulls_first = std::move(q.nulls_first);
                if (q.limit) s->order = order_read(*env_.st, *s);
                q.in = std::move(s);
                q.kind = PK::limit;
                if (!q.with_ties) q.exprs.clear();
                return {};
            },
            [&](const l4ir::Window::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::window;
                LOGOS_TRY(q.in, in(n.input()));
                const auto sp = n.specs();
                q.wins.reserve(sp.size());
                for (size_t i = 0; i < sp.size(); i++) {
                    auto f = sp[i];
                    if (!f) return lower_error("a window function of no kind");
                    WinSpec w;
                    w.fn = WinFn(f.func());
                    w.type = l4::unpack(f.ty());
                    LOGOS_TRY(w.args, list(f.args()));
                    if (auto a = f.agg()) { LOGOS_TRY(w.agg, agg(*a)); }
                    LOGOS_TRY(w.partition, list(f.partition()));
                    LOGOS_TRY(w.order, list(f.order()));
                    w.desc = bools(f.desc());
                    w.nulls_first = bools(f.nulls_first());
                    w.mode = FrameMode(f.mode().value_or(0));
                    w.start.kind = BoundKind(f.start().value_or(0));
                    LOGOS_TRY(w.start.n, opt(f.start_n()));
                    w.end.kind = BoundKind(f.end().value_or(uint8_t(BoundKind::current)));
                    LOGOS_TRY(w.end.n, opt(f.end_n()));
                    w.exclude = char(f.exclude().value_or(0));
                    q.wins.push_back(std::move(w));
                }
                return {};
            },
            [&](const l4ir::FlatMap::Ref& n) -> Expected<void> {
                common(q, n);
                LOGOS_TRY(q.in, in(n.input()));
                if (auto ss = n.srfs()) {
                    q.kind = PK::project_set;
                    q.srfs.reserve(ss->size());
                    for (size_t i = 0; i < ss->size(); i++) {
                        auto f = (*ss)[i];
                        if (!f) return lower_error("a set-returning function of no kind");
                        SrfCall c;
                        c.kind = SrfCall::Kind(f.kind());
                        c.type = l4::unpack(f.ty());
                        LOGOS_TRY(c.args, list(f.args()));
                        c.tsrf = f.tsrf().value_or(0);
                        c.jsrf = JsonSrf(f.jsrf().value_or(0));
                        c.jrec = f.jrec().value_or(0);
                        c.shape = f.shape().value_or(-1);
                        c.bshape = f.bshape().value_or(-1);
                        c.col = f.col().value_or(-1);
                        if (auto j = f.jtable()) {
                            LOGOS_TRY(auto spec, object(env_.jtables, *j, "JSON_TABLE"));
                            LOGOS_TRY(c.jtable, json_table(spec));
                        }
                        if (auto u = f.ufn()) { LOGOS_TRY(c.ufn, object(env_.functions, *u, "function")); }
                        q.srfs.push_back(std::move(c));
                    }
                    // Rows of actors: of the one that is asked for (docs/reeve-actors-design.md, 8).
                    if (q.srfs[0].kind == SrfCall::Kind::json_record && (q.srfs[0].jrec & 32)) {
                        const auto w = std::ranges::find_if(wants, [](const Want& x) { return x.col == 0 && x.equal() && x.val->type.id == TypeId::uuid; });
                        if (w != wants.end()) for (auto& c: q.srfs) c.args.push_back(w->val);
                    }
                    return {};
                }
                q.kind = PK::range;
                LOGOS_TRY(q.exprs, list(n.range()));
                q.series = n.series().value_or(0);
                q.unnest = n.unnest().value_or(0);
                return {};
            },
            [&](const l4ir::SetOp::Ref& n) -> Expected<void> {
                common(q, n);
                const auto ins = n.inputs();
                if (ins.size() != 2) return lower_error(std::format("a set operation of {} inputs", ins.size()));
                q.kind = PK::setop;
                q.setop = SetOp(n.op());
                q.all = n.all().value_or(0);
                const auto asked = of_classes(wants, q.types);
                LOGOS_TRY(q.in, rel(ins[0], asked));
                LOGOS_TRY(q.in2, rel(ins[1], asked));
                if (!q.all) {
                    q.in = as_a_set(q.in);
                    q.in2 = as_a_set(q.in2);
                }
                return {};
            },
            [&](const l4ir::LetRec::Ref& n) -> Expected<void> {
                common(q, n);
                const auto bs = n.bindings();
                if (const auto body = n.body()) {
                    LOGOS_TRY_VOID(begin(n));
                    LOGOS_TRY(p, rel(*body, wants));
                    return {};
                }
                if (bs.size() != 1 || !bs[0].step()) return lower_error("a LetRec of more than one binding, or of no step, without a body");
                auto b = bs[0];
                q.kind = PK::recursive;
                q.cte = b.work();
                q.all = b.merge() == 1;
                const auto asked = q.all ? wants : of_classes(wants, q.types);
                if (!q.all) {
                    LOGOS_TRY(auto found, asked_union(b, q.names, asked));
                    if (found) {
                        found->names = q.names;
                        p = std::move(found);
                        return {};
                    }
                }
                // A column that the step passes on has the value of the first row that the row came from.
                std::vector<Want> first;
                for (const Want& w: asked) {
                    LOGOS_TRY(const int of, passed_on(*b.step(), int(w.col), b.work()));
                    if (of == int(w.col)) first.push_back(w);
                }
                const bool few = std::ranges::any_of(first, &Want::equal);
                LOGOS_TRY(q.in, rel(b.init(), std::move(first)));
                if (few) {
                    few_.insert(b.work());
                    LOGOS_TRY(q.in2, apart([&] { return in(*b.step()); }));         // not the plan for all rows, which there may be as well
                    few_.erase(b.work());
                }
                else {
                    LOGOS_TRY(q.in2, in(*b.step()));
                }
                if (!q.all) {
                    q.in = as_a_set(q.in);
                    q.in2 = as_a_set(q.in2);
                }
                return {};
            },
            [&](const l4ir::Program::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::program;
                q.program = std::string(n.text());
                for (size_t i = 0; i < n.inputs().size(); i++) {
                    LOGOS_TRY(auto x, in(n.inputs()[i]));
                    q.inputs.push_back(std::move(x));
                }
                return {};
            },
            [&](const l4ir::Apply::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::lateral;
                if (auto x = n.input()) { LOGOS_TRY(q.in, in(*x)); }
                LOGOS_TRY(q.in2, in(n.inner()));
                q.join = JoinKind(n.kind());
                LOGOS_TRY(q.exprs, list(n.corr()));
                LOGOS_TRY(q.pred, opt(n.pred()));
                return {};
            }}));
        return p;
    }

    template <class N> void common(BExpr& e, const N& n, bool index = true)
    {
        e.type = l4::unpack(n.ty());
        e.fn = Fn(n.func().value_or(0));
        if (index) e.index = n.index().value_or(0);
        e.negated = n.neg().value_or(0);
        e.flag = n.flag().value_or(0);
        unpack_coll(e, n.coll().value_or(0));
        const uint64_t cp = n.cpos().value_or(0);
        e.coll_pos = uint32_t(cp);
        e.coll_pos2 = uint32_t(cp >> 32);
        if (auto k = n.key()) e.key = *k;
        if (auto k = n.name()) e.name = *k;
    }

    Expected<BExprP> scalar_body(l4ir::Scalar::Ref s)
    {
        auto p = std::make_shared<BExpr>();
        BExpr& e = *p;
        LOGOS_TRY_VOID(s.visit(overloaded{
            [&](const l4ir::Col::Ref& n) -> Expected<void> {
                common(e, n, false);
                e.kind = BK::column;
                e.index = int(n.i());
                return {};
            },
            [&](const l4ir::Outer::Ref& n) -> Expected<void> {
                common(e, n, false);
                if (n.depth().value_or(1) != 1) return lower_error("an outer column of depth > 1 (decorrelation's, not M5's)");
                e.kind = BK::outer;
                e.index = int(n.i());
                return {};
            },
            [&](const l4ir::Lit::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::constant;
                LOGOS_TRY(e.val, object(env_.values, n.v(), "value"));
                return {};
            },
            [&](const l4ir::Param::Ref& n) -> Expected<void> {
                common(e, n, false);
                e.kind = BK::param;
                e.index = int(n.n());
                return {};
            },
            [&](const l4ir::Call::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = n.dl() ? BK::dl : BK::call;
                if (auto d = n.dl()) e.dl = DlFn(*d);
                LOGOS_TRY(e.args, list(n.args()));
                if (auto u = n.ufn()) { LOGOS_TRY(e.ufn, object(env_.functions, *u, "function")); }
                if (auto v = n.v()) { LOGOS_TRY(e.val, object(env_.values, *v, "value")); }
                LOGOS_TRY(e.items, list(n.items()));
                return {};
            },
            [&](const l4ir::Case::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::case_;
                LOGOS_TRY(e.args, list(n.args()));
                LOGOS_TRY(e.else_, opt(n.otherwise()));
                return {};
            },
            [&](const l4ir::Cast::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::cast;
                LOGOS_TRY(auto a, scalar(n.arg()));
                e.args.push_back(std::move(a));
                return {};
            },
            [&](const l4ir::Test::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::is_null, BK::is_null, BK::is_bool, BK::is_distinct, BK::in_list, BK::like, BK::any_array};
                if (n.op() < 1 || n.op() > 6) return lower_error(std::format("a Test of op {}", n.op()));
                e.kind = kinds[n.op()];
                LOGOS_TRY(e.args, list(n.args()));
                return {};
            },
            [&](const l4ir::Sub::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::exists, BK::exists, BK::scalar_sub, BK::in_sub, BK::array_sub};
                if (n.op() < 1 || n.op() > 4) return lower_error(std::format("a Sub of op {}", n.op()));
                e.kind = kinds[n.op()];
                LOGOS_TRY(e.sub, rel(n.rel()));
                LOGOS_TRY(e.args, list(n.corr()));
                LOGOS_TRY(e.lhs, opt(n.lhs()));
                LOGOS_TRY(e.items, list(n.items()));
                return {};
            },
            [&](const l4ir::Slot::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::agg, BK::agg, BK::window, BK::srf};
                if (n.of() < 1 || n.of() > 3) return lower_error(std::format("a Slot of {}", n.of()));
                e.kind = kinds[n.of()];
                return {};
            },
            [&](const l4ir::JsonExpr::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::json_expr;
                LOGOS_TRY(e.args, list(n.args()));
                LOGOS_TRY(e.lhs, opt(n.lhs()));
                LOGOS_TRY(e.else_, opt(n.otherwise()));
                LOGOS_TRY(e.jspec, object(env_.jspecs, n.spec(), "JSON specification"));
                return {};
            }}));
        return p;
    }
};

// ---- plan_diff

class Differ {
public:
    std::string plan(const Plan* a, const Plan* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (!seen_.insert({a, b}).second) return {};
#define D(f)                                                                                                                       \
    if (!(a->f == b->f)) return at + "." #f;
        D(kind)
        D(types)
        for (size_t i = 0; i < a->types.size(); i++) {
            if (a->types[i].coll != b->types[i].coll) return std::format("{}.types[{}].coll", at, i);
        }
        D(names)
        if (a->origins.size() != b->origins.size()) return at + ".origins";
        for (size_t i = 0; i < a->origins.size(); i++) {
            if (a->origins[i].table_oid != b->origins[i].table_oid || a->origins[i].column != b->origins[i].column) {
                return std::format("{}.origins[{}]", at, i);
            }
        }
        D(coll_explicit)
        D(table)
        if (bool(a->cols_used) != bool(b->cols_used) || (a->cols_used && *a->cols_used != *b->cols_used)) return at + ".cols_used";
        D(series)
        D(unnest)
        D(desc)
        D(nulls_first)
        D(join)
        D(setop)
        D(all)
        D(with_ties)
        D(ndistinct)
        D(cte)
        D(rel)
        D(round)
        D(asked)
        if (bool(a->recursion) != bool(b->recursion)) return at + ".recursion";
        D(mode)
        D(key_cols)
        D(take)
        D(equal)
        D(ext)
        D(pattern)
        D(bind_cols)
        D(index)
        D(lo_strict)
        D(hi_strict)
        if (bool(a->order) != bool(b->order) || (a->order && (a->order->ctr != b->order->ctr || a->order->backward != b->order->backward || a->order->eq != b->order->eq))) {
            return at + ".order";
        }
        if (auto d = gin(a->gin.get(), b->gin.get(), at + ".gin"); !d.empty()) return d;
        if (auto d = part(a->part.get(), b->part.get(), at + ".part"); !d.empty()) return d;
        D(jit)
        D(count_rows)
        D(once)
        D(keep_build)
        D(first)
        D(found)
        D(program)
        D(reads)
#undef D
        auto x = [&](const BExprP& ea, const BExprP& eb, const char* f) { return expr(ea.get(), eb.get(), at + "." + f); };
        auto xs = [&](const std::vector<BExprP>& ea, const std::vector<BExprP>& eb, const std::string& f) { return exprs(ea, eb, at + "." + f); };
        std::string d;
        if (!(d = x(a->pred, b->pred, "pred")).empty()) return d;
        if (bool(a->keyed) != bool(b->keyed)) return at + ".keyed";
        if (a->keyed) {
            if (!(d = xs(a->keyed->keys, b->keyed->keys, "keyed.keys")).empty()) return d;
            if (!(d = xs(a->keyed->vals, b->keyed->vals, "keyed.vals")).empty()) return d;
        }
        if (a->inputs.size() != b->inputs.size()) return at + ".inputs";
        for (size_t i = 0; i < a->inputs.size(); i++) {
            if (!(d = plan(a->inputs[i].get(), b->inputs[i].get(), std::format("{}.inputs[{}]", at, i))).empty()) return d;
        }
        if (!(d = xs(a->exprs, b->exprs, "exprs")).empty()) return d;
        if (!(d = xs(a->exprs2, b->exprs2, "exprs2")).empty()) return d;
        if (a->rows.size() != b->rows.size()) return at + ".rows";
        for (size_t i = 0; i < a->rows.size(); i++) {
            if (!(d = xs(a->rows[i], b->rows[i], std::format("rows[{}]", i))).empty()) return d;
        }
        if (!(d = x(a->limit, b->limit, "limit")).empty()) return d;
        if (!(d = x(a->offset, b->offset, "offset")).empty()) return d;
        if (!(d = x(a->lo, b->lo, "lo")).empty()) return d;
        if (!(d = x(a->hi, b->hi, "hi")).empty()) return d;
        if (!(d = xs(a->in_items, b->in_items, "in_items")).empty()) return d;
        if (a->aggs.size() != b->aggs.size()) return at + ".aggs";
        for (size_t i = 0; i < a->aggs.size(); i++) {
            if (!(d = agg(a->aggs[i], b->aggs[i], std::format("{}.aggs[{}]", at, i))).empty()) return d;
        }
        if (a->wins.size() != b->wins.size()) return at + ".wins";
        for (size_t i = 0; i < a->wins.size(); i++) {
            const WinSpec &wa = a->wins[i], &wb = b->wins[i];
            const std::string w = std::format("{}.wins[{}]", at, i);
            if (wa.fn != wb.fn || !same_type(wa.type, wb.type) || wa.desc != wb.desc || wa.nulls_first != wb.nulls_first ||
                wa.mode != wb.mode || wa.start.kind != wb.start.kind || wa.end.kind != wb.end.kind || wa.exclude != wb.exclude) {
                return w;
            }
            if (!(d = exprs(wa.args, wb.args, w + ".args")).empty()) return d;
            if (!(d = agg(wa.agg, wb.agg, w + ".agg")).empty()) return d;
            if (!(d = exprs(wa.partition, wb.partition, w + ".partition")).empty()) return d;
            if (!(d = exprs(wa.order, wb.order, w + ".order")).empty()) return d;
            if (!(d = expr(wa.start.n.get(), wb.start.n.get(), w + ".start")).empty()) return d;
            if (!(d = expr(wa.end.n.get(), wb.end.n.get(), w + ".end")).empty()) return d;
        }
        if (a->srfs.size() != b->srfs.size()) return at + ".srfs";
        for (size_t i = 0; i < a->srfs.size(); i++) {
            const SrfCall &sa = a->srfs[i], &sb = b->srfs[i];
            const std::string s = std::format("{}.srfs[{}]", at, i);
            if (sa.kind != sb.kind || sa.tsrf != sb.tsrf || sa.jsrf != sb.jsrf || sa.jrec != sb.jrec || sa.shape != sb.shape ||
                sa.bshape != sb.bshape || sa.col != sb.col || !sa.jtable != !sb.jtable || sa.ufn != sb.ufn || !same_type(sa.type, sb.type)) {
                return s;
            }
            if (!(d = exprs(sa.args, sb.args, s + ".args")).empty()) return d;
            if (sa.jtable) {
                const JsonTableSpec &ja = *sa.jtable, &jb = *sb.jtable;
                if (ja.root != jb.root || ja.error_on_error != jb.error_on_error || ja.names != jb.names) return s + ".jtable";
                if (!(d = exprs(ja.cols, jb.cols, s + ".jtable.cols")).empty()) return d;
            }
        }
        if (!(d = plan(a->in.get(), b->in.get(), at + ".in")).empty()) return d;
        return plan(a->in2.get(), b->in2.get(), at + ".in2");
    }

private:
    std::set<std::pair<const void*, const void*>> seen_;

    // The planner's reads, made again when a join is planned again: by their contents.
    std::string gin(const GinRead* a, const GinRead* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (a->ctr != b->ctr || a->opclass != b->opclass || a->strategy != b->strategy || a->col != b->col || a->index != b->index) return at;
        return expr(a->query.get(), b->query.get(), at + ".query");
    }

    std::string index_read(const IndexRead& a, const IndexRead& b, const std::string& at)
    {
        if (a.ctr != b.ctr || a.cols != b.cols || a.lo_strict != b.lo_strict || a.hi_strict != b.hi_strict || a.est != b.est) return at;
        std::string d;
        if (!(d = exprs(a.vals, b.vals, at + ".vals")).empty()) return d;
        if (!(d = expr(a.lo.get(), b.lo.get(), at + ".lo")).empty()) return d;
        if (!(d = expr(a.hi.get(), b.hi.get(), at + ".hi")).empty()) return d;
        return exprs(a.in_items, b.in_items, at + ".in_items");
    }

    std::string bounds(const std::vector<ColumnBound>& a, const std::vector<ColumnBound>& b, const std::string& at)
    {
        if (a.size() != b.size()) return at;
        for (size_t i = 0; i < a.size(); i++) {
            const std::string bi = std::format("{}[{}]", at, i);
            if (a[i].col != b[i].col || a[i].op != b[i].op) return bi;
            if (auto d = expr(a[i].val.get(), b[i].val.get(), bi + ".val"); !d.empty()) return d;
            if (auto d = exprs(a[i].items, b[i].items, bi + ".items"); !d.empty()) return d;
        }
        return {};
    }

    std::string part(const PartRead* a, const PartRead* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (a->tree != b->tree || a->node != b->node || a->first != b->first || a->est != b->est || a->joined != b->joined ||
            a->ix_joined != b->ix_joined || a->indexed != b->indexed || a->leaves.size() != b->leaves.size() || a->eqs.size() != b->eqs.size()) {
            return at;
        }
        for (size_t i = 0; i < a->leaves.size(); i++) {
            const std::string li = std::format("{}.leaves[{}]", at, i);
            if (a->leaves[i].tag != b->leaves[i].tag || a->leaves[i].table != b->leaves[i].table) return li;
            if (auto d = index_read(a->leaves[i].ix, b->leaves[i].ix, li + ".ix"); !d.empty()) return d;
        }
        for (size_t i = 0; i < a->eqs.size(); i++) {
            if (a->eqs[i].first != b->eqs[i].first) return std::format("{}.eqs[{}]", at, i);
            if (auto d = expr(a->eqs[i].second.get(), b->eqs[i].second.get(), std::format("{}.eqs[{}]", at, i)); !d.empty()) return d;
        }
        return bounds(a->ranges, b->ranges, at + ".ranges");
    }

    static bool same_type(const SqlType& a, const SqlType& b) { return a == b && a.coll == b.coll; }

    static bool same_value(const Value& a, const Value& b)
    {
        return a.type == b.type && a.null == b.null && a.s.data() == b.s.data() && a.s.size() == b.s.size() &&
               std::memcmp(&a.n, &b.n, sizeof(a.n)) == 0;
    }

    std::string exprs(const std::vector<BExprP>& a, const std::vector<BExprP>& b, const std::string& at)
    {
        if (a.size() != b.size()) return std::format("{}: {} and {} expressions", at, a.size(), b.size());
        for (size_t i = 0; i < a.size(); i++) {
            if (auto d = expr(a[i].get(), b[i].get(), std::format("{}[{}]", at, i)); !d.empty()) return d;
        }
        return {};
    }

    std::string agg(const AggSpec& a, const AggSpec& b, const std::string& at)
    {
        if (a.fn != b.fn || a.distinct != b.distinct || a.desc != b.desc || a.nulls_first != b.nulls_first || !same_type(a.type, b.type) ||
            a.json_flags != b.json_flags) {
            return at;
        }
        std::string d;
        if (!(d = expr(a.arg.get(), b.arg.get(), at + ".arg")).empty()) return d;
        if (!(d = expr(a.arg2.get(), b.arg2.get(), at + ".arg2")).empty()) return d;
        if (!(d = exprs(a.order, b.order, at + ".order")).empty()) return d;
        if (!(d = expr(a.filter.get(), b.filter.get(), at + ".filter")).empty()) return d;
        if (!(d = expr(a.raw.get(), b.raw.get(), at + ".raw")).empty()) return d;
        if (!(d = expr(a.raw2.get(), b.raw2.get(), at + ".raw2")).empty()) return d;
        if (!(d = exprs(a.witnesses, b.witnesses, at + ".witnesses")).empty()) return d;
        return exprs(a.direct, b.direct, at + ".direct");
    }

    std::string expr(const BExpr* a, const BExpr* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (!seen_.insert({a, b}).second) return {};
#define D(f)                                                                                                                       \
    if (!(a->f == b->f)) return at + "." #f;
        D(kind)
        D(index)
        D(fn)
        D(dl)
        D(negated)
        D(flag)
        D(coll_how)
        D(coll_set)
        D(coll)
        D(coll_a)
        D(coll_b)
        D(coll_pos)
        D(coll_pos2)
        D(key)
        D(name)
        D(jspec)
        D(ufn)
#undef D
        if (!same_type(a->type, b->type)) return at + ".type";
        if (!same_value(a->val, b->val)) return at + ".val";
        std::string d;
        if (!(d = exprs(a->args, b->args, at + ".args")).empty()) return d;
        if (!(d = expr(a->else_.get(), b->else_.get(), at + ".else_")).empty()) return d;
        if (!(d = expr(a->lhs.get(), b->lhs.get(), at + ".lhs")).empty()) return d;
        if (!(d = exprs(a->items, b->items, at + ".items")).empty()) return d;
        return plan(a->sub.get(), b->sub.get(), at + ".sub");
    }
};

}   // namespace

struct Lowering::Impl {
    Lowerer l;
};

Lowering::Lowering(const RowEnv& env): impl_(new Impl{Lowerer(env)}) {}
Lowering::~Lowering() = default;
Expected<BExprP> Lowering::scalar(l4ir::Scalar::Ref s) { return impl_->l.scalar(s); }
Expected<PlanP> Lowering::rel(l4ir::Rel::Ref r) { return impl_->l.rel(r); }
bool Lowering::lowered(const void* node) const { return impl_->l.lowered(node); }
void Lowering::each_scalar(const std::function<void(const void*, const BExprP&)>& f) const { impl_->l.each_scalar(f); }

Expected<PlanP> lower(const lw::WritCtr& doc, const RowEnv& env)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r || !*r) return lower_error("the document's root is no Result");
    if (r->keys() || r->limit() || r->offset() || r->locking()) return lower_error("a Result's envelope (P4)");
    Lowerer l(env);
    return l.rel(r->body());
}

std::string plan_diff(const Plan& a, const Plan& b)
{
    Differ d;
    return d.plan(&a, &b, "plan");
}

}   // namespace memoria::sql
