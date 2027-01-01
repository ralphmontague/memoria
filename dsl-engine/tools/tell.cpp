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

circuit::Telling Teller::words()
{
    return {.declared = machine_.declared(),
            .value = [this](std::optional<size_t> relation, size_t column, ee::Kind kind, circuit::Word w) {
                return circuit_text(machine_, machine_.declared(), relation ? machine_.declared().rels[*relation].attrs[column].record : "", kind, w, true, MOST);
            },
            .rule = [this](uint64_t rule) { return place(rule); }};
}
std::string Teller::cells(const circuit::Reason& r, size_t from, size_t to) { return words().cells(r, from, to); }
std::string Teller::tree(const circuit::Explanation& e, size_t depth, size_t to_depth, bool* cut) { return words().tree(e, depth, to_depth, cut); }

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
