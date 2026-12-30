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

#pragma once

// What a Datalog machine says, as text: deem's --steps and --mcp.

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>

#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace memoria::deem {

// A circuit's value as text, as DatalogEngine::field_text has it: a record by its type. A loop over the records open: rules make them as deep as they like.
// And one that has another twice, that one another twice, and so on has a text without an end: past `most` bytes a record is `...`.
template<class Circuit>
std::string circuit_text(Circuit& c, const ee::Program& p, const std::string& type, ee::Kind kind, circuit::Word w, bool nested = false, size_t most = ~size_t{0})
{
    struct Open {
        const std::vector<ee::Attr>* fields;
        circuit::Word record;
        size_t next, first;
        char close;
    };
    std::vector<Open> open;
    std::string s;
    const auto put = [&](const std::string& t, ee::Kind k, circuit::Word x, bool quoted) {
        const int64_t n = flow::int_of_word(x);
        const auto* const a = p.adts.find(t);
        const auto* const r = a ? nullptr : p.records.find(t);
        if (t == ee::Program::FACT && n == 0) {
            s += "nil";
        }
        else if (t == ee::Program::FACT) {
            const auto tag = c.records().field(x, 0);
            const auto* const fields = tag && tag->kind == ee::Kind::symbol ? p.records.get(ee::Program::fact_type(c.symbols().text(tag->word))) : nullptr;
            if (!fields) {
                s += "?";
                return;
            }
            s += ee::Program::fact_type(c.symbols().text(tag->word)) + "(";
            if (s.size() > most) {
                s += "...)";
                return;
            }
            open.push_back({fields, x, 1, 1, ')'});
        }
        else if (a && p.is_enum(t)) {
            s += n >= 0 && size_t(n) < a->second.size() ? "$" + a->second[size_t(n)] : std::string("?");
        }
        else if (a) {
            const auto tag = c.records().field(x, 0);
            const int64_t branch = tag ? flow::int_of_word(tag->word) : -1;
            const auto* const fields = branch >= 0 && size_t(branch) < a->second.size() ? p.records.find("$" + a->second[size_t(branch)]) : nullptr;
            if (!fields) {
                s += "?";
                return;
            }
            s += fields->first;
            if (fields->second.size() == 1) return;
            if (s.size() > most) {
                s += "(...)";
                return;
            }
            s += "(";
            open.push_back({&fields->second, x, 1, 1, ')'});
        }
        else if (r && n == 0) {
            s += "nil";
        }
        else if (r && s.size() > most) {
            s += "...";
        }
        else if (r) {
            s += "[";
            open.push_back({&r->second, x, 0, 0, ']'});
        }
        else if (k == ee::Kind::number) {
            s += std::to_string(n);
        }
        else if (k == ee::Kind::float_) {
            char f[64];
            std::snprintf(f, sizeof(f), "%.17g", flow::real_of_word(x));
            s += f;
        }
        else if (k == ee::Kind::symbol && !quoted) {
            s += c.symbols().text(x);
        }
        else if (k == ee::Kind::symbol) {
            s += '"';
            for (const char ch: c.symbols().text(x)) {
                if (ch == '"' || ch == '\\') s += '\\';
                s += ch;
            }
            s += '"';
        }
        else {
            s += std::to_string(x);
        }
    };
    put(type, kind, w, nested);
    while (!open.empty()) {
        Open& o = open.back();
        if (o.next == o.fields->size()) {
            s += o.close;
            open.pop_back();
            continue;
        }
        const size_t i = o.next++;
        if (i > o.first) s += ", ";
        const auto f = c.records().field(o.record, i);
        if (f && f->kind == ee::Kind::boolean) s += "_";                        // a cell of a fact that is left open
        else if (f) put((*o.fields)[i].record, f->kind, f->word, true);     // `o` is not used after it
        else s += "?";
    }
    return s;
}

// A program for many machines (docs/datalog-memory-design.md, 4): its rules are a type, and its facts are for each machine of it.
struct Typed {
    std::shared_ptr<const circuit::MachineType> type;
    ee::Program facts;                          // its rules are the program's facts
    std::vector<circuit::Note> notes;           // about the rules; some may be untrue once there are the facts
};
Expected<Typed> typed(const std::string& program, const std::string& file, const sql::DatalogLibrary& library);

class Teller {
public:
    static constexpr size_t MOST = 64 << 10;         // bytes of a value, about; a symbol is told whole

    explicit Teller(circuit::Machine& machine): machine_(machine) {}

    std::string value(const ee::Attr& a, circuit::Word w, bool nested) { return circuit_text(machine_, machine_.declared(), a.record, a.kind, w, nested, MOST); }
    // As a program writes it.
    std::string row(size_t relation, std::span<const circuit::Word> row);
    std::string place(uint64_t rule);
    // The cells of a node; one that is open as `_`.
    std::string cells(const circuit::Reason& r, size_t from, size_t to);
    // What `why` and `why_not` found, a line a node, down to a depth; `depth`: how far the first line is set in. `cut`: whether there is more, deeper
    // or past TREE bytes.
    std::string tree(const circuit::Explanation& e, size_t depth, size_t to_depth, bool* cut = nullptr);
    static constexpr size_t TREE = 4 << 20;
    // Why a step was refused.
    std::string diagnosis(const circuit::Diagnosis& d);

private:
    circuit::Machine& machine_;
};

// On the standard error, if `why` is not empty (StoredMachine::dropped_point()).
void tell_dropped_point(const std::string& store, const std::string& why);

}
