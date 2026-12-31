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

#include "product.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <numeric>
#include <optional>

namespace memoria::circuit {

namespace {

using ee::Expr;
using ee::LitKind;
using ee::Literal;

}

Program::Program(const Options& options): circuit_({}, options) {}

Program Program::on(const Program& base)
{
    Program p(ee::Program::on(base.program_), Circuit::on(base.circuit_));
    const auto on = [](auto& mine, const auto& its) { mine = std::remove_cvref_t<decltype(its)>::on(its); };
    on(p.relations_, base.relations_);
    on(p.rules_, base.rules_);
    on(p.products_, base.products_);
    on(p.files_, base.files_);
    on(p.file_ids_, base.file_ids_);
    on(p.suspects_, base.suspects_);
    p.told_ = base.told_;
    return p;
}

Expected<void> Program::declare(const ee::Program& more)
{
    // All is asked before anything is changed.
    std::set<std::string_view> names;
    for (const auto& r: more.rels) {
        if (program_.find_rel(r.name) >= 0 || !names.insert(r.name).second) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: relation '{}' is declared already", more.file_of(r.loc), r.loc.line,
                              r.loc.column, r.name);
        }
        if (!r.choice.empty()) {
            return make_error(ErrorCode::UNSUPPORTED, "{}:{}:{}: relation '{}' has a choice-domain, which the circuit does not have",
                              more.file_of(r.loc), r.loc.line, r.loc.column, r.name);
        }
        for (const auto& a: r.attrs) {
            if (a.kind == ee::Kind::boolean) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: attribute {} has no type", more.file_of(r.loc), r.loc.line,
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
    for (const auto& [name, fields]: more.records) {
        program_.records.emplace(name, fields);
    }
    for (const auto& [name, branches]: more.adts) {
        program_.adts.emplace(name, branches);
    }
    for (const auto& r: more.rels) {
        circuit::Relation is{r.name, {}, r.best};
        for (const auto& a: r.attrs) {
            is.kinds.push_back(a.kind);
        }
        circuit_.add_relation(std::move(is));
        program_.add_rel(r);
        relations_.emplace_back();
    }
    return {};
}

ee::Few<Program::Read, 2> Program::reads_of(const ee::Rule& rule)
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
    std::vector<Read> out;
    for (const auto& [r, how]: reads) {
        Read read;
        read.relation = uint32_t(r);
        read.how = how;
        out.push_back(read);
    }
    return ee::Few<Read, 2>(out);
}

std::string Program::place(uint32_t file, ee::Loc loc) const
{
    return std::format("{}:{}:{}", files_[file], loc.line, loc.column);
}

// The shortest way from the rule's body back to its head that has a negation or an aggregate on it:
// each relation, and a rule by which it reads the next.
std::string Program::circle(const Known& rule) const
{
    struct From {
        std::pair<size_t, bool> before;
        const Known* by;
        How how;
    };
    // A relation, and whether such a reading led to it.
    std::map<std::pair<size_t, bool>, From> from;
    std::vector<std::pair<size_t, bool>> todo;
    const std::pair<size_t, bool> start{rule.head, false}, end{rule.head, true};
    // Which of the ways that are as short is told rests on what the rules say, and not on their numbers, which another machine with these rules may
    // have given otherwise.
    const auto read_by = [&](std::vector<const Known*> rules, std::pair<size_t, bool> at) {
        std::vector<From> all;
        for (const Known* const k: rules) {
            for (const auto& [read, how]: k->reads) {
                all.push_back({{read, at.second || how != How::plain}, k, how});
            }
        }
        const auto said = [&](const From& x) { return std::tuple(std::string_view(program_.rels[x.before.first].name), x.before.second, x.how, std::string_view(files_[x.by->file]), x.by->loc.line, x.by->loc.column); };
        std::ranges::sort(all, {}, said);
        for (const From& x: all) {
            if (x.before != start && from.emplace(x.before, From{at, x.by, x.how}).second) {
                todo.push_back(x.before);
            }
        }
    };
    read_by({&rule}, start);
    for (size_t i = 0; i < todo.size() && !from.contains(end); i++) {
        const auto at = todo[i];
        std::vector<const Known*> by;
        for (const uint64_t id: relations_[at.first].filled_by) {
            by.push_back(&rules_.at(id));
        }
        if (at.first == rule.head) {
            by.push_back(&rule);
        }
        read_by(std::move(by), at);
    }
    const auto name = [&](size_t relation) {
        const std::string is = names_ ? names_(relation) : "";
        return is.empty() ? program_.rels[relation].name : is;
    };
    std::string edges;
    std::vector<size_t> on;
    bool negated = false, aggregated = false;
    if (from.contains(end)) {
        for (auto at = end; at != start; at = from.at(at).before) {
            const From& f = from.at(at);
            on.push_back(at.first);
            negated = negated || f.how == How::negated;
            aggregated = aggregated || f.how == How::aggregated;
            if (f.by->loc.line == 0 && name(at.first) == name(f.before.first)) {
                // Rules of the machine's own, between relations of ours that stand for one of the user's: a negation there is of the rivals.
                if (f.how != How::negated) {
                    continue;
                }
                const std::string key = std::format("\n  '{}' has a key: whether a row of it stays rests on every other one with that key", name(at.first));
                edges = edges.contains(key) ? edges : key + edges;
                continue;
            }
            std::string edge = std::format("\n  {} reads {}{}{}", name(f.before.first), name(at.first),
                                           f.how == How::negated ? ", negated" : f.how == How::aggregated ? " in an aggregate" : "",
                                           f.by->loc.line ? std::format(" ({})", place(f.by->file, f.by->loc)) : "");
            if (!edges.contains(edge)) {                // of several rounds once
                edges = std::move(edge) + edges;
            }
        }
    }
    return std::format("{}: the rule closes a circle through {}:{}{}", place(rule.file, rule.loc), negated ? "a negation" : "an aggregate", edges,
                       negated && !aggregated && advice_ ? advice_(on) : "");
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
            out.push_back({Note::unread, std::format("{}: no rule reads '{}', and it is no output", place(rule.file, rule.loc), d.name), relation});
        }
        return;
    }
    if (d.input || circuit_.size(relation) > 0) {
        return;
    }
    std::string near;
    // All names are looked at, and there may be such a note for each rule.
    for (const auto& n: program_.rels.size() <= MANY ? ee::near_names(program_, d.name) : std::vector<std::string>()) {
        const auto id = size_t(program_.find_rel(n));
        if (program_.rels[id].input || !relations_[id].filled_by.empty() || circuit_.size(id) > 0) {
            near += std::format("{}'{}'", near.empty() ? "; did you mean " : " or ", n);
        }
    }
    out.push_back({Note::unfilled, std::format("{}: nothing fills '{}': no rule, no fact, and it is no input{}{}",
                                               place(rule.file, rule.loc), d.name, near, near.empty() ? "" : "?"), relation});
}

void Program::renumber()
{
    renumbered_ = circuit_.renumbered();
    struct Moved {
        uint64_t to;
        Known is;
        std::optional<std::vector<Note>> notes;
    };
    std::vector<Moved> moved;
    for (const auto& [from, to]: renumbered_) {
        auto is = rules_.extract(from);
        if (!is) {
            continue;                                   // the one that comes
        }
        relations_.change(is->head).filled_by.erase(from);
        for (const auto& [r, how]: is->reads) {
            relations_.change(r).read_by.erase(from);
        }
        moved.push_back({to, std::move(*is), products_.extract(from)});
    }
    for (auto& m: moved) {
        relations_.change(m.is.head).filled_by.insert(m.to);
        for (const auto& [r, how]: m.is.reads) {
            relations_.change(r).read_by.insert(m.to);
        }
        if (m.notes) {
            products_.emplace(m.to, std::move(*m.notes));
        }
        rules_.emplace(m.to, std::move(m.is));
    }
}

Expected<std::vector<Note>> Program::add(ee::Rule rule, const std::string& file)
{
    LOGOS_TRY_VOID(ee::check_rule(program_, rule, file));
    if (file_ids_.emplace(file, uint32_t(files_.size()))) {
        files_.push_back(file);
    }
    Known known{file_ids_.at(file), rule.loc, uint32_t(rule.head.rel_id), 1, reads_of(rule)};
    const auto change = circuit_.change_rule(rule, 1);
    if (!change) {
        if (!circuit_.circle().empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}", circle(known));
        }
        return make_error(error_code(change.error()), "{}:{}", file, change.error().message());
    }
    last_ = *change;
    renumber();
    std::vector<Note> out;
    if (change->times > 1) {
        Known& there = rules_.change(change->rule);
        there.times = change->times;
        out.push_back({Note::repeated, std::format("{}: the rule is there already ({})", place(known.file, known.loc),
                                                   place(there.file, there.loc))});
        return out;
    }
    if (told_) {
        if (const auto p = product(program_, rule); !p.empty()) {
            out.push_back({Note::product, std::format("{}: {}", place(known.file, known.loc), p)});
            products_.insert_or_assign(change->rule, out);
        }
    }
    relations_.change(known.head).filled_by.insert(change->rule);
    for (const auto& [r, how]: known.reads) {
        relations_.change(r).read_by.insert(change->rule);
    }
    suspect(known.head);
    for (const auto& [r, how]: known.reads) {
        suspect(r);
        if (told_ && relations_[r].filled_by.empty()) {
            note(r, false, known, out);
        }
    }
    if (told_ && relations_[known.head].read_by.empty()) {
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
    last_ = *change;
    if (change->times > 0) {
        rules_.change(change->rule).times = change->times;
        renumber();
        return {};
    }
    const Known known = std::move(*rules_.extract(change->rule));
    products_.erase(change->rule);
    relations_.change(known.head).filled_by.erase(change->rule);
    for (const auto& [r, how]: known.reads) {
        relations_.change(r).read_by.erase(change->rule);
        suspect(r);
    }
    suspect(known.head);
    renumber();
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
