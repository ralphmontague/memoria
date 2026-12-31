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

#include "tell.hpp"

#include <memoria/sql/datalog.hpp>

#include <cctype>
#include <sstream>
#include <vector>

namespace memoria::deem {

Expected<Typed> typed(const std::string& program, const std::string& file, const sql::DatalogLibrary& library)
{
    LOGOS_TRY(auto p, sql::parse_datalog(program, file, nullptr, &library));
    auto m = std::make_unique<circuit::Machine>();
    LOGOS_TRY_VOID(m->declare(p));
    Typed t;
    t.facts.file = p.file;
    t.facts.texts = p.texts;
    for (auto& r: p.rules) {
        if (r.body.empty()) {
            t.facts.rules.push_back(std::move(r));
            continue;
        }
        LOGOS_TRY(auto notes, m->add(r, p.file_of(r.loc)));
        t.notes.insert(t.notes.end(), std::make_move_iterator(notes.begin()), std::make_move_iterator(notes.end()));
    }
    LOGOS_TRY(t.type, circuit::MachineType::make(std::move(m)));
    return t;
}

std::string Teller::row(size_t rel, std::span<const circuit::Word> row)
{
    const auto& d = machine_.declared().rels[rel];
    std::string s = d.name + "(";
    for (size_t i = 0; i < row.size(); i++) {
        s += (i ? ", " : "") + circuit_text(machine_, machine_.declared(), d.attrs[i].record, d.attrs[i].kind, row[i], true, MOST);
    }
    return s + ")";
}

std::string Teller::place(uint64_t rule)
{
    return machine_.place_of(rule).value_or("a rule that is gone");
}

std::string Teller::cells(const circuit::Reason& r, size_t from, size_t to)
{
    std::string s;
    for (size_t i = from; i < to; i++) {
        const auto* a = r.relation ? &machine_.declared().rels[*r.relation].attrs[i] : nullptr;
        std::string open = "_";
        for (const auto& [x, y]: r.equal) {
            if (x == i || y == i) open = "_" + std::to_string(x);      // equal ones have one name
        }
        s += (i > from ? ", " : "") + (r.cells[i] ? circuit_text(machine_, machine_.declared(), a ? a->record : "", a ? a->kind : r.kinds[i], *r.cells[i], true, MOST) : open);
    }
    return s;
}

std::string Teller::tree(const circuit::Explanation& e, size_t depth, size_t to_depth, bool* cut)
{
    using circuit::Reason;
    std::ostringstream out;
    std::vector<std::vector<size_t>> kids(e.nodes.size());
    for (size_t i = 1; i < e.nodes.size(); i++) kids[e.nodes[i].parent].push_back(i);
    std::vector<bool> told(e.nodes.size());
    const auto tell = [&](auto& self, size_t i, size_t depth) -> void {
        // A row met more than once is told in full where the text has it first.
        const char change = e.nodes[i].change;
        if (e.nodes[i].kind == Reason::again) i = e.nodes[i].same;
        const Reason& r = e.nodes[i];
        const bool above = told[i] && r.kind == Reason::derived;
        told[i] = true;
        std::string s;
        if (r.relation) s = std::string(ee::sign_text(change)) + machine_.declared().rels[*r.relation].name + "(" + cells(r, 0, r.cells.size()) + ")";
        if (!r.what.empty() && !r.kinds.empty() && r.kind != Reason::fails) {
            const size_t group = r.cells.size() - 1 - r.witnesses, by = r.what == "pick";
            s = r.what + " = " + cells(r, group, r.cells.size()) + (group > by ? " for " + cells(r, 0, group - by) : "") + (by ? ", by " + cells(r, group - 1, group) : "");
        }
        const std::string label = r.what.empty() ? "" : "'" + r.what + "', ";       // of a rule for a relation with a key
        switch (r.kind) {
            case Reason::given: s += change == '-' ? "" : "  given"; break;
            case Reason::derived: s += above ? "  as above" : "  by " + label + place(r.rule) + (r.more ? ", more rows exclude it than these" : ""); break;
            case Reason::again: break;
            case Reason::absent: s = "no " + s; break;
            case Reason::aggregate: s += r.more ? ", of more than these:" : ""; break;
            case Reason::member: s = "of " + (r.cells.empty() ? "a match" : cells(r, 0, r.cells.size())); break;
            case Reason::deeper: s += "  not looked at further"; break;
            case Reason::left: s += "  no rule gives it any more: its recursion has not ended yet, and it may go"; break;
            case Reason::missing: {
                s = "no " + s;
                if (r.what == "no rules") s += "  no rule gives one";
                if (r.what == "unfinished") s += "  its recursion has not ended yet";
                if (e.unfit) s += "  rules with other heads: " + std::to_string(e.unfit);
                if (r.more) s += "  more rules than these";
                break;
            }
            case Reason::nearly: s = "by " + label + place(r.rule) + (r.more ? "  lacks more than one condition, the first:" : "  lacks one condition:"); break;
            case Reason::holds: break;
            case Reason::lacks: s = "MISSING  " + (r.relation ? s : "that " + s); break;
            case Reason::against: s = "IN THE WAY  " + s + (r.what.empty() ? "" : ", which is " + r.what); break;
            case Reason::fails: {
                const auto at = [&](size_t c) { return cells(r, c, c + 1); };
                s = "FALSE  " + (r.what == "=" && r.cells.size() == 2 ? at(0) + " = " + at(1)
                                 : r.cells.size() == 2 && !std::isalpha(uint8_t(r.what[0])) ? at(0) + " " + r.what + " " + at(1)
                                 : r.what + "(" + cells(r, 0, r.cells.size()) + ")");
                break;
            }
            case Reason::near: s = "there is " + s; break;
            case Reason::candidate: s += "  by " + label + place(r.rule) + ", does not win:"; break;
            case Reason::rival: s = (r.more ? "IN THE WAY  " : "wins over ") + s + "  by " + place(r.rule) + ": " + r.what; break;
            case Reason::cut: s = std::string(r.more ? "IN THE WAY  " : "") + "'" + machine_.declared().rels[*r.relation].name + "' is not finished"; break;
        }
        out << std::string(2 * depth, ' ') << s << "\n";
        if (above || kids[i].empty()) return;
        if (depth == to_depth || size_t(out.tellp()) > TREE) {
            if (cut) *cut = true;
            return;
        }
        for (const size_t k: kids[i]) self(self, k, depth + 1);
    };
    tell(tell, 0, depth);
    return out.str();
}

std::string Teller::diagnosis(const circuit::Diagnosis& d)
{
    std::ostringstream out;
    const auto& rels = machine_.declared().rels;
    const auto rows = [](uint64_t n) { return std::to_string(n) + (n == 1 ? " row" : " rows"); };
    for (const auto& g: d.relations) {
        const std::string is = (g.change == '?' ? "?" : std::string(ee::sign_text(g.change))) + rels[g.relation].name;
        if (g.before == g.rows) out << "  it was at " << is << ", of " << rows(g.rows) << "\n";
        else out << "  " << is << " had " << rows(g.before) << ", and " << g.rows << " when it was stopped\n";
    }
    if (d.level) out << "  the recursion was at level " << *d.level << "\n";
    for (const auto& g: d.grows) {
        const auto& a = rels[g.relation].attrs[g.column];
        const bool record = !a.record.empty() && !machine_.declared().is_enum(a.record);
        out << "  " << rels[g.relation].name << "." << a.name
            << (record ? " is a new record at each level\n" : a.kind == ee::Kind::symbol ? " gets longer with each level\n" : g.less ? " gets less with each level\n" : " gets greater with each level\n");
    }
    if (d.level && d.grows.empty() && !d.way.nodes.empty()) out << "  no value grows on the way: it may end, with more rows\n";
    for (const uint64_t r: d.rules) {
        out << "  by " << place(r);
        if (machine_.place_of(r)) {
            const auto told = machine_.rule(r);
            out << "  " << (told ? told->text : std::string(told.error().message()));
        }
        out << "\n";
    }
    if (!d.way.nodes.empty()) {
        out << "  one of its last rows:\n";
        out << tree(d.way, 2, 5);
    }
    return out.str();
}

void tell_dropped_point(const std::string& store, const std::string& why)
{
    if (!why.empty()) {
        std::fprintf(stderr, "deem: the open of %s left its last commit: %s. If that commit had ended, it is lost\n", store.c_str(), why.c_str());
    }
}

}
