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

// A Datalog rule as L4 (docs/sql-l4-design.md, L5, P6).
#include "asked.hpp"

#include <memoria/circuit/demand.hpp>

#include <algorithm>
#include <deque>
#include <format>
#include <map>

namespace memoria::sql {

using namespace ee;

namespace {

// Each atom of a body, those of its aggregates too. `whole`: whether what the literal says depends on rows that are not there.
template <typename Fn>
void each_atom(const std::vector<Literal>& body, bool whole, const Fn& fn);

template <typename Fn>
void each_atom(const Expr& e, const Fn& fn)
{
    for (const auto& a: e.args) {
        each_atom(*a, fn);
    }
    each_atom(e.body, true, fn);
}

template <typename Fn>
void each_atom(const std::vector<Literal>& body, bool whole, const Fn& fn)
{
    for (const Literal& l: body) {
        if (l.kind == LitKind::constraint) {
            each_atom(*l.cond, fn);
            continue;
        }
        fn(l.atom, whole || l.kind == LitKind::negation);
        for (const auto& a: l.atom.args) {
            each_atom(*a, fn);
        }
    }
}

template <typename Fn>
void each_atom(const Rule& r, const Fn& fn)
{
    each_atom(r.body, false, fn);
    for (const auto& a: r.head.args) {
        each_atom(*a, fn);
    }
}

// Whether the rows depend on the order in which others came.
bool by_order(const Expr& e)
{
    return (e.op == ExprOp::functor && (e.name == "autoinc" || e.name == "ord")) || (e.op == ExprOp::aggregate && !e.witnesses.empty()) ||
           std::ranges::any_of(e.args, [](const auto& a) { return by_order(*a); }) || std::ranges::any_of(e.body, [](const Literal& l) {
               return (l.cond && by_order(*l.cond)) || std::ranges::any_of(l.atom.args, [](const auto& a) { return by_order(*a); });
           });
}

bool by_order(const Rule& r)
{
    const auto one = [](const auto& a) { return by_order(*a); };
    return std::ranges::any_of(r.head.args, one) ||
           std::ranges::any_of(r.body, [&](const Literal& l) { return (l.cond && by_order(*l.cond)) || std::ranges::any_of(l.atom.args, one); });
}

Atom atom_of(const RelDecl& r)
{
    Atom a;
    a.rel = r.name;
    a.loc = r.loc;
    for (size_t c = 0; c < r.attrs.size(); c++) {
        auto x = std::make_shared<Expr>();
        x->op = ExprOp::var;
        x->loc = r.loc;
        x->name = std::format("column {}", c);
        a.args.push_back(std::move(x));
    }
    return a;
}

// `to(..) :- from(..).`
Rule copies(const RelDecl& to, const RelDecl& from)
{
    Rule r;
    r.loc = to.loc;
    r.head = atom_of(to);
    Literal l;
    l.kind = LitKind::atom;
    l.atom = atom_of(from);
    r.body.push_back(std::move(l));
    return r;
}

class Asking {
public:
    Asking(const DatalogView& v, const std::vector<uint32_t>& columns, const CanFetch& can): columns_(columns), can_(can), tables_(v.tables.size())
    {
        p_.file = v.program.file;
        for (const RelDecl& r: v.program.rels) {
            p_.add_rel(r);
        }
        p_.records = v.program.records;
        p_.adts = v.program.adts;
        for (const Rule& r: v.program.rules) {
            p_.rules.push_back(circuit::copy_of(r));
        }
        output_ = p_.rels[size_t(v.output)].name;
        apart(v);
        rules_of_.resize(p_.rels.size());
        for (size_t i = 0; i < p_.rules.size(); i++) {
            rules_of_[of(p_.rules[i].head)].push_back(i);
        }
        table_of_.assign(p_.rels.size(), -1);
        for (size_t t = 0; t < v.tables.size(); t++) {
            table_of_[size_t(p_.find_rel(v.tables[t].rel))] = int(t);
        }
    }

    std::optional<AskedProgram> make()
    {
        auto known = analyse(copy());
        if (!known) {
            return {};
        }
        stratum_ = known->stratum_of;
        const auto needed = reads_of({size_t(p_.find_rel(output_))});
        for (size_t r = 0; r < p_.rels.size(); r++) {
            if (needed[r] && !p_.rels[r].choice.empty()) {
                return {};
            }
        }
        for (const Rule& r: known->program.rules) {
            if (needed[size_t(r.head.rel_id)] && by_order(r)) {
                return {};
            }
        }

        // What a negation or an aggregate reads may have to be there whole, for the strata's sake: nothing, the tables, all.
        std::vector<size_t> tables, derived;
        for (size_t r = 0; r < p_.rels.size(); r++) {
            if (!needed[r]) {
                continue;
            }
            for (const size_t i: rules_of_[r]) {
                each_atom(p_.rules[i], [&](const Atom& a, bool whole) {
                    if (whole) {
                        (table_of_[of(a)] >= 0 ? tables : derived).push_back(of(a));
                    }
                });
            }
        }
        for (int level = 0; level < 3; level++) {
            whole_.assign(p_.rels.size(), false);
            if (level >= 1) {
                add_whole(tables);
            }
            if (level >= 2) {
                add_whole(derived);
            }
            if (!rewritten()) {
                return {};
            }
            if (auto a = analyse(std::move(out_))) {
                made_.program = std::move(*a);
                made_.whole.resize(tables_);
                for (size_t r = 0; r < p_.rels.size(); r++) {
                    if (table_of_[r] >= 0) {
                        made_.whole[size_t(table_of_[r])] = as_is_[r];
                    }
                }
                return std::move(made_);
            }
        }
        return {};
    }

private:
    const std::vector<uint32_t>& columns_;
    const CanFetch& can_;
    size_t tables_;
    Program p_;
    std::string output_;
    std::vector<std::vector<size_t>> rules_of_;     // a relation's
    std::vector<int> table_of_;                     // -1: no table
    std::vector<int> stratum_;
    std::map<std::pair<size_t, uint64_t>, bool> fetched_;

    // Of one try.
    std::vector<bool> whole_;                       // a relation: all its rows are there
    std::vector<bool> as_is_;                       // of those: the ones that the new rules read
    Program out_;
    AskedProgram made_;
    std::map<std::pair<size_t, uint64_t>, circuit::FormNames> forms_;
    std::deque<circuit::Form> open_;
    bool again_{};

    size_t of(const Atom& a) const { return size_t(p_.find_rel(a.rel)); }

    Program copy() const
    {
        Program c = p_;
        for (Rule& r: c.rules) {
            r = circuit::copy_of(std::move(r));
        }
        return c;
    }

    // A relation that is derived has rules with bodies and nothing else: its facts, and a table's rows, are relations of their own.
    void apart(const DatalogView& v)
    {
        std::vector<uint8_t> bodies(p_.rels.size()), facts(p_.rels.size());
        for (const Rule& r: p_.rules) {
            (r.body.empty() ? facts : bodies)[of(r.head)] = true;
        }
        const size_t n = p_.rels.size();
        std::map<std::string, std::string> derived;
        std::vector<Rule> more;
        for (size_t r = 0; r < n; r++) {
            const bool table = std::ranges::contains(v.tables, p_.rels[r].name, &DatalogTable::rel);
            if (table && (facts[r] || bodies[r])) {
                RelDecl d = p_.rels[r];
                d.name += " with rules";
                d.input = false;
                derived.emplace(p_.rels[r].name, d.name);
                more.push_back(copies(d, p_.rels[r]));
                p_.add_rel(std::move(d));
            }
            if (facts[r] && (bodies[r] || table)) {
                RelDecl d = p_.rels[r];
                d.name = "facts of " + d.name;
                d.input = d.output = false;
                d.choice.clear();
                more.push_back(copies(table ? p_.rels.back() : p_.rels[r], d));
                for (Rule& f: p_.rules) {
                    if (f.body.empty() && f.head.rel == p_.rels[r].name) {
                        f.head.rel = d.name;
                    }
                }
                p_.add_rel(std::move(d));
            }
        }
        if (!derived.empty()) {
            const auto rename = [&](const Atom& a, bool) {
                if (const auto to = derived.find(a.rel); to != derived.end()) {
                    const_cast<Atom&>(a).rel = to->second;
                }
            };
            for (Rule& r: p_.rules) {
                rename(r.head, false);
                each_atom(r, rename);
            }
        }
        std::ranges::move(more, std::back_inserter(p_.rules));
    }

    std::vector<bool> reads_of(const std::vector<size_t>& from) const
    {
        std::vector<bool> in(p_.rels.size());
        std::vector<size_t> todo = from;
        while (!todo.empty()) {
            const size_t r = todo.back();
            todo.pop_back();
            if (in[r]) {
                continue;
            }
            in[r] = true;
            for (const size_t i: rules_of_[r]) {
                each_atom(p_.rules[i], [&](const Atom& a, bool) { todo.push_back(of(a)); });
            }
        }
        return in;
    }

    void add_whole(const std::vector<size_t>& rels)
    {
        const auto in = reads_of(rels);
        for (size_t r = 0; r < in.size(); r++) {
            whole_[r] = whole_[r] || in[r];
        }
    }

    // False: the output is derived whole.
    bool rewritten()
    {
        const size_t output = size_t(p_.find_rel(output_));
        const size_t most = 4 * p_.rules.size() + 1000;
        while (true) {
            if (whole_[output]) {
                return false;
            }
            out_ = Program{};
            out_.file = p_.file;
            out_.records = p_.records;
            out_.adts = p_.adts;
            made_ = AskedProgram{};
            forms_.clear();
            open_.clear();
            as_is_.assign(p_.rels.size(), false);
            again_ = false;

            circuit::Form asked{output, 0, 0};
            for (const uint32_t c: columns_) {
                if (c >= 64) {
                    return false;
                }
                asked.known |= uint64_t{1} << c;
            }
            const auto names = form(asked);
            made_.question = names.asked;
            made_.answer = names.rows;
            while (!open_.empty() && !again_) {
                const circuit::Form f = open_.front();
                open_.pop_front();
                if (!derive(f) || out_.rules.size() > most) {
                    return false;
                }
            }
            if (again_) {
                continue;
            }
            // What is there whole, as the program has it.
            std::vector<size_t> whole;
            for (size_t r = 0; r < p_.rels.size(); r++) {
                if (as_is_[r]) {
                    whole.push_back(r);
                }
            }
            as_is_ = reads_of(whole);
            for (size_t r = 0; r < p_.rels.size(); r++) {
                if (!as_is_[r]) {
                    continue;
                }
                out_.add_rel(p_.rels[r]);
                out_.rels.change_last().output = false;
                for (const size_t i: rules_of_[r]) {
                    out_.rules.push_back(circuit::copy_of(p_.rules[i]));
                }
            }
            return true;
        }
    }

    // It is needed whole after all, and so is what it reads.
    void whole_instead(size_t rel)
    {
        add_whole({rel});
        again_ = true;
    }

    circuit::FormNames form(const circuit::Form& f)
    {
        const auto [at, fresh] = forms_.try_emplace({f.relation, f.known});
        if (!fresh) {
            return at->second;
        }
        const RelDecl& d = p_.rels[f.relation];
        std::vector<uint32_t> columns;
        std::string is = d.name + "[";
        RelDecl asked;
        for (size_t c = 0; c < d.attrs.size() && c < 64; c++) {
            if (f.known >> c & 1) {
                is += (columns.empty() ? "" : ", ") + d.attrs[c].name;
                columns.push_back(uint32_t(c));
                asked.attrs.push_back(d.attrs[c]);
            }
        }
        is += "]";
        const int table = table_of_[f.relation];
        if (columns.empty() || (table >= 0 && !fetched(size_t(table), f.known, columns))) {
            whole_instead(f.relation);
            return {};
        }
        RelDecl rows = d;
        rows.name = is;
        rows.input = rows.output = false;
        asked.name = "?" + is;
        asked.loc = d.loc;
        at->second = {rows.name, asked.name};
        if (table >= 0) {
            made_.fetches.push_back({rows.name, asked.name, size_t(table), columns});
        }
        out_.add_rel(std::move(rows));
        out_.add_rel(std::move(asked));
        open_.push_back(f);
        return at->second;
    }

    bool fetched(size_t table, uint64_t known, const std::vector<uint32_t>& columns)
    {
        const auto [at, fresh] = fetched_.try_emplace({table, known});
        if (fresh) {
            at->second = can_(table, columns);
        }
        return at->second;
    }

    // The rules of a form.
    bool derive(const circuit::Form& f)
    {
        if (table_of_[f.relation] >= 0) {
            const auto& names = forms_.at({f.relation, f.known});
            const RelDecl& d = p_.rels[f.relation];
            RelDecl rows = d;
            rows.name = names.rows;
            Rule r = copies(rows, d);
            Literal asked;
            asked.kind = LitKind::atom;
            asked.atom.rel = names.asked;
            asked.atom.loc = d.loc;
            asked.atom.first = true;
            for (const uint32_t c: made_.fetches[fetch_of(names.rows)].columns) {
                asked.atom.args.push_back(circuit::copy_of(r.head.args[c]));
            }
            r.body.insert(r.body.begin(), std::move(asked));
            out_.rules.push_back(std::move(r));
            if (out_.find_rel(d.name) < 0) {
                out_.add_rel(d);                // its rule reads it, once it is read whole
            }
            return true;
        }
        circuit::Demand d;
        d.relation = [&](const Atom& a) -> std::optional<size_t> {
            const size_t r = of(a);
            if (whole_[r] || (table_of_[r] < 0 && rules_only_facts(r))) {
                as_is_[r] = true;
                return std::nullopt;
            }
            return r;
        };
        d.looked_up = [&](const Atom& a) { return table_of_[of(a)] >= 0; };
        d.computed = [&](const Atom& a) { return stratum_[of(a)] != stratum_[f.relation]; };
        d.binds = [](const Atom&) { return true; };
        d.form = [&](const circuit::Form& x) -> Expected<circuit::FormNames> { return form(x); };
        for (const size_t i: rules_of_[f.relation]) {
            auto made = circuit::on_demand(p_.rules[i], 0, f, d);
            if (!made) {
                return false;
            }
            if (again_) {
                return true;
            }
            out_.rules.push_back(std::move(made->rule));
            std::ranges::move(made->asks, std::back_inserter(out_.rules));
        }
        return true;
    }

    size_t fetch_of(const std::string& rows) const
    {
        return size_t(std::ranges::find(made_.fetches, rows, &AskedProgram::Fetch::rows) - made_.fetches.begin());
    }

    bool rules_only_facts(size_t r) const
    {
        return std::ranges::all_of(rules_of_[r], [&](size_t i) { return p_.rules[i].body.empty(); });
    }
};

}

std::optional<AskedProgram> ask_program(const DatalogView& view, const std::vector<uint32_t>& columns, const CanFetch& can_fetch)
{
    return Asking(view, columns, can_fetch).make();
}

}
