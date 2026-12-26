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

// What a Datalog machine says, as text: mdatalog's --steps and --mcp.

#include <memoria/circuit/machine.hpp>

#include <cstdio>
#include <span>
#include <string>

namespace memoria::mdatalog {

// A circuit's value as text, as DatalogEngine::field_text has it: a record by its type.
template<class Circuit>
std::string circuit_text(Circuit& c, const ee::Program& p, const std::string& type, ee::Kind kind, circuit::Word w, bool nested = false)
{
    auto fields = [&](const std::string& record, size_t from) {
        const auto& fs = p.records.at(record);
        std::string s;
        for (size_t i = from; i < fs.size(); i++) {
            const auto f = c.records().field(w, i);
            s += (i > from ? ", " : "") + (f ? circuit_text(c, p, fs[i].record, f->kind, f->word, true) : "?");
        }
        return s;
    };
    const int64_t n = flow::int_of_word(w);
    if (const auto a = p.adts.find(type); a != p.adts.end()) {
        if (p.is_enum(type)) return "$" + a->second.at(size_t(n));
        const auto tag = c.records().field(w, 0);
        const std::string b = "$" + a->second.at(size_t(flow::int_of_word(tag->word)));
        return p.records.at(b).size() == 1 ? b : b + "(" + fields(b, 1) + ")";
    }
    if (p.records.contains(type)) return n == 0 ? "nil" : "[" + fields(type, 0) + "]";
    switch (kind) {
        case ee::Kind::number: return std::to_string(n);
        case ee::Kind::float_: {
            char s[64];
            std::snprintf(s, sizeof(s), "%.17g", flow::real_of_word(w));
            return s;
        }
        case ee::Kind::symbol: {
            const auto t = c.symbols().text(w);
            if (!nested) return std::string(t);
            std::string s = "\"";
            for (const char ch: t) {
                if (ch == '"' || ch == '\\') s += '\\';
                s += ch;
            }
            return s + '"';
        }
        default: return std::to_string(w);
    }
}

class Teller {
public:
    explicit Teller(circuit::Machine& machine): machine_(machine) {}

    std::string value(const ee::Attr& a, circuit::Word w, bool nested) { return circuit_text(machine_, machine_.declared(), a.record, a.kind, w, nested); }
    // As a program writes it.
    std::string row(size_t relation, std::span<const circuit::Word> row);
    std::string place(uint64_t rule);
    // The cells of a node; one that is open as `_`.
    std::string cells(const circuit::Reason& r, size_t from, size_t to);
    // What `why` and `why_not` found, a line a node, down to a depth; `depth`: how far the first line is set in.
    std::string tree(const circuit::Explanation& e, size_t depth, size_t to_depth);
    // Why a step was refused.
    std::string diagnosis(const circuit::Diagnosis& d);

private:
    circuit::Machine& machine_;
};

}
