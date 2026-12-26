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

// The engine's program in a circuit (docs/datalog-recursion-design.md, section 7): it counts the
// steps, and its values go over to the engine's and back.

#pragma once

#include "../front/dl_state.hpp"
#include "../types/rows.hpp"

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/ir.hpp>
#include <memoria/sql/value.hpp>

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql {

class Steps {
public:
    // A circuit with the program's rules, but not its facts written as rules with constants: they
    // are the relations' own (Relation::FACT). `program` and `dl` outlive it.
    static Expected<std::unique_ptr<Steps>> make(const ee::Program& program, DlState& dl, size_t rounds);

    // A fact for the next step. After an error, of this or of a step, the circuit is of no use.
    Expected<void> change(int rel, RowRef row, int weight);
    Expected<void> step();

    // Texts are valid until the next step.
    void changes(int rel, const std::function<void(RowRef, int64_t)>& fn);
    void rows(int rel, const std::function<void(RowRef)>& fn);

private:
    using Fields = std::vector<ee::Attr>;
    // By the fields its type has and its number on the side it comes from.
    template<class To>
    using Seen = std::map<std::pair<const Fields*, int64_t>, To>;

    const ee::Program& program_;
    DlState& dl_;
    circuit::Circuit circuit_;
    Seen<int64_t> in_, out_;            // records taken over since the last step
    std::vector<circuit::Word> words_;
    std::vector<Value> values_;

    Steps(const ee::Program& program, DlState& dl, std::vector<circuit::Relation> relations, size_t rounds);

    circuit::Records::Field word_of(const Value& v);
    Value value_of(circuit::Records::Field f);
    circuit::Word in(const std::string& type, const Value& v);
    Value out(const std::string& type, circuit::Records::Field f);
    RowRef row_of(int rel, std::span<const circuit::Word> words);

    template<class Get>
    const Fields* fields_of(const std::string& type, int64_t ref, Get&& get) const;
    template<class From, class To, class Get, class Plain, class Make>
    To over(const std::string& type, const From& v, Seen<int64_t>& seen, Get&& get, Plain&& plain, Make&& make);
};

}
