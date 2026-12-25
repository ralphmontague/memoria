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

#include <memoria/circuit/program.hpp>

#include <memoria/ee/analysis.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <numeric>
#include <optional>

namespace memoria::circuit {

namespace {

using ee::Expr;
using ee::ExprOp;
using ee::ExprPtr;
using ee::LitKind;
using ee::Literal;

void variables(const std::vector<Literal>& body, std::set<int>& out);

void variables(const Expr& e, std::set<int>& out)
{
    if (e.op == ExprOp::var) {
        out.insert(e.var);
    }
    for (const auto& a: e.args) {
        variables(*a, out);
    }
    variables(e.body, out);
}

void variables(const std::vector<Literal>& body, std::set<int>& out)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            variables(*l.cond, out);
        }
        else {
            for (const auto& a: l.atom.args) {
                variables(*a, out);
            }
        }
    }
}

std::string text_of(const ee::Atom& a)
{
    std::string s = a.rel + "(";
    for (size_t i = 0; i < a.args.size(); i++) {
        const Expr& e = *a.args[i];
        s += i ? ", " : "";
        s += e.op == ExprOp::var        ? e.name
             : e.op == ExprOp::unnamed  ? "_"
             : e.op == ExprOp::constant ? (e.kind == ee::Kind::symbol ? "\"" + e.text + "\"" : e.text)
                                        : "..";
    }
    return s + ")";
}

// Two atoms of a body that nothing joins, not even by way of others: each match of the one meets
// each of the other. An atom without variables is a condition, and multiplies nothing.
std::optional<std::pair<const ee::Atom*, const ee::Atom*>> product(const ee::Rule& rule)
{
    std::vector<int> group(size_t(rule.vars));
    std::iota(group.begin(), group.end(), 0);
    const std::function<int(int)> find = [&](int v) { return group[size_t(v)] == v ? v : group[size_t(v)] = find(group[size_t(v)]); };
    for (const auto& l: rule.body) {
        std::set<int> vars;
        variables(std::vector<Literal>{l}, vars);
        for (const int v: vars) {
            group[size_t(find(v))] = find(*vars.begin());
        }
    }
    const ee::Atom* first = nullptr;
    int of_first = 0;
    for (const auto& l: rule.body) {
        std::set<int> vars;
        if (l.kind == LitKind::atom) {
            variables(std::vector<Literal>{l}, vars);
        }
        if (vars.empty()) {
            continue;
        }
        const int g = find(*vars.begin());
        if (!first) {
            first = &l.atom;
            of_first = g;
        }
        else if (g != of_first) {
            return std::pair{first, &l.atom};
        }
    }
    return {};
}

}

Program::Program(const Options& options): circuit_({}, options) {}

Expected<void> Program::declare(const ee::Program& more)
{
    // All is asked before anything is changed.
    std::set<std::string_view> names;
    for (const auto& r: more.rels) {
        if (program_.find_rel(r.name) >= 0 || !names.insert(r.name).second) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: relation '{}' is declared already", more.file, r.loc.line,
                              r.loc.column, r.name);
        }
        if (!r.choice.empty()) {
            return make_error(ErrorCode::UNSUPPORTED, "{}:{}:{}: relation '{}' has a choice-domain, which the circuit does not have",
                              more.file, r.loc.line, r.loc.column, r.name);
        }
        for (const auto& a: r.attrs) {
            if (a.kind == ee::Kind::boolean) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: attribute {} has no type", more.file, r.loc.line,
                                  r.loc.column, a.name);
            }
        }
    }
    for (const auto& [name, fields]: more.records) {
        if (program_.records.contains(name)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: type '{}' is declared already", more.file, name);
        }
    }
    for (const auto& [name, branches]: more.adts) {
        if (program_.adts.contains(name)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: type '{}' is declared already", more.file, name);
        }
    }
    program_.records.insert(more.records.begin(), more.records.end());
    program_.adts.insert(more.adts.begin(), more.adts.end());
    for (const auto& r: more.rels) {
        circuit::Relation is{r.name, {}};
        for (const auto& a: r.attrs) {
            is.kinds.push_back(a.kind);
        }
        circuit_.add_relation(std::move(is));
        program_.add_rel(r);
        relations_.emplace_back();
    }
    return {};
}

std::vector<std::pair<size_t, Program::How>> Program::reads_of(const ee::Rule& rule)
{
    std::map<size_t, How> reads;
    const std::function<void(const std::vector<Literal>&, bool)> body = [&](const std::vector<Literal>& literals, bool inside) {
        const std::function<void(const Expr&)> expr = [&](const Expr& e) {
            for (const auto& a: e.args) {
                expr(*a);
            }
            body(e.body, true);
        };
        for (const auto& l: literals) {
            if (l.kind == LitKind::constraint) {
                expr(*l.cond);
                continue;
            }
            How& how = reads.emplace(size_t(l.atom.rel_id), How::plain).first->second;
            how = std::max(how, l.kind == LitKind::negation ? How::negated : inside ? How::aggregated : How::plain);
            for (const auto& a: l.atom.args) {
                expr(*a);
            }
        }
    };
    body(rule.body, false);
    return {reads.begin(), reads.end()};
}

std::string Program::place(uint32_t file, ee::Loc loc) const
{
    return std::format("{}:{}:{}", files_[file], loc.line, loc.column);
}

// Each relation of the circle the circuit has just refused, with a rule by which it reads the next.
std::pair<ErrorCode, std::string> Program::circle(const Known& rule) const
{
    const auto c = circuit_.circle();
    std::string edges;
    How worst = How::plain;
    for (size_t i = 0; i < c.size(); i++) {
        const size_t head = c[i], read = c[(i + 1) % c.size()];
        const auto how = [&](const Known& k) -> std::optional<How> {
            for (const auto& [r, h]: k.reads) {
                if (k.head == head && r == read) {
                    return h;
                }
            }
            return {};
        };
        const Known* by = how(rule) ? &rule : nullptr;
        if (!by) {
            // By the shorter of the two lists.
            const auto &fills = relations_[head].filled_by, &reads = relations_[read].read_by;
            for (const uint64_t id: fills.size() < reads.size() ? fills : reads) {
                const Known& k = rules_.at(id);
                if (how(k) && (!by || *how(k) < *how(*by))) {
                    by = &k;
                }
            }
        }
        const How h = by ? *how(*by) : How::plain;
        worst = std::max(worst, h);
        edges += std::format("\n  {} reads {}{} ({})", program_.rels[head].name, program_.rels[read].name,
                             h == How::negated ? ", negated" : h == How::aggregated ? " in an aggregate" : "",
                             by ? place(by->file, by->loc) : std::string("?"));
    }
    return {worst == How::plain ? ErrorCode::UNSUPPORTED : ErrorCode::INVALID_ARGUMENT,
            std::format("{}: the rule closes a circle{}:{}", place(rule.file, rule.loc),
                       worst == How::negated      ? " through a negation"
                       : worst == How::aggregated ? " through an aggregate"
                                                  : ", a recursion, which the circuit does not have yet",
                       edges)};
}

void Program::suspect(size_t relation)
{
    const Relation_& r = relations_[relation];
    if (r.filled_by.empty() != r.read_by.empty()) {
        suspects_.insert(relation);
    }
    else {
        suspects_.erase(relation);
    }
}

// The relation's note, if it deserves one, at a rule that fills or reads it.
void Program::note(size_t relation, bool filled, const Known& rule, std::vector<Note>& out) const
{
    const auto& d = program_.rels[relation];
    if (filled) {
        if (!d.output && !d.printsize) {
            out.push_back({Note::unread, std::format("{}: no rule reads '{}', and it is no output", place(rule.file, rule.loc), d.name)});
        }
        return;
    }
    if (d.input || circuit_.size(relation) > 0) {
        return;
    }
    std::string near;
    for (const auto& n: ee::near_names(program_, d.name)) {
        const auto id = size_t(program_.find_rel(n));
        if (program_.rels[id].input || !relations_[id].filled_by.empty() || circuit_.size(id) > 0) {
            near += std::format("{}'{}'", near.empty() ? "; did you mean " : " or ", n);
        }
    }
    out.push_back({Note::unfilled, std::format("{}: nothing fills '{}': no rule, no fact, and it is no input{}{}",
                                               place(rule.file, rule.loc), d.name, near, near.empty() ? "" : "?")});
}

Expected<std::vector<Note>> Program::add(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY_VOID(ee::check_rule(program_, rule, file));
    const auto [f, fresh_file] = file_ids_.emplace(file, uint32_t(files_.size()));
    if (fresh_file) {
        files_.push_back(file);
    }
    Known known{f->second, rule.loc, 1, size_t(rule.head.rel_id), reads_of(rule)};
    const auto change = circuit_.change_rule(rule, 1);
    if (!change) {
        if (!circuit_.circle().empty()) {
            const auto [code, text] = circle(known);
            return make_error(code, "{}", text);
        }
        return make_error(error_code(change.error()), "{}:{}", file, change.error().message());
    }
    std::vector<Note> out;
    if (change->times > 1) {
        Known& there = rules_.at(change->rule);
        there.times = change->times;
        out.push_back({Note::repeated, std::format("{}: the rule is there already ({})", place(known.file, known.loc),
                                                   place(there.file, there.loc))});
        return out;
    }
    if (const auto p = product(rule)) {
        out.push_back({Note::product, std::format("{}: nothing joins {} with {}: each match of the one meets each of the other",
                                                  place(known.file, known.loc), text_of(*p->first), text_of(*p->second))});
        products_[change->rule] = out;
    }
    relations_[known.head].filled_by.insert(change->rule);
    for (const auto& [r, how]: known.reads) {
        relations_[r].read_by.insert(change->rule);
    }
    suspect(known.head);
    for (const auto& [r, how]: known.reads) {
        suspect(r);
        if (relations_[r].filled_by.empty()) {
            note(r, false, known, out);
        }
    }
    if (relations_[known.head].read_by.empty()) {
        note(known.head, true, known, out);
    }
    rules_.emplace(change->rule, std::move(known));
    return out;
}

Expected<void> Program::remove(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY_VOID(ee::check_rule(program_, rule, file));
    const auto change = circuit_.change_rule(rule, -1);
    if (!change) {
        return make_error(error_code(change.error()), "{}:{}", file, change.error().message());
    }
    const auto it = rules_.find(change->rule);
    it->second.times = change->times;
    if (change->times > 0) {
        return {};
    }
    const Known known = std::move(it->second);
    rules_.erase(it);
    products_.erase(change->rule);
    relations_[known.head].filled_by.erase(change->rule);
    for (const auto& [r, how]: known.reads) {
        relations_[r].read_by.erase(change->rule);
        suspect(r);
    }
    suspect(known.head);
    return {};
}

Expected<std::vector<Note>> Program::check(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY(auto notes, add(rule, file));
    LOGOS_TRY_VOID(remove(std::move(rule), file));
    return notes;
}

std::vector<Note> Program::notes() const
{
    std::vector<Note> out;
    for (const size_t r: suspects_) {
        const bool filled = !relations_[r].filled_by.empty();
        note(r, filled, rules_.at(*(filled ? relations_[r].filled_by : relations_[r].read_by).begin()), out);
    }
    for (const auto& [rule, notes]: products_) {
        out.insert(out.end(), notes.begin(), notes.end());
    }
    return out;
}

}
