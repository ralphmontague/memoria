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

// Datalog on the engine's core (docs/sql-engine-design.md, 5.5): an analysed
// program's strata run in order, a recursive one semi-naively in rounds; a
// rule's body is a plan of the core's operators (index lookups into the
// relations, filters, assignments, aggregates as subqueries); relations are
// Writ batches.

#pragma once

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

struct DatalogStats {
    uint64_t iterations{};   // rounds of recursive strata
    uint64_t derived{};      // tuples inserted by rules
    uint64_t compiled{};     // rule plans compiled by the JIT (9.1)
    uint64_t steps{};        // incremental steps (8.2)
    uint64_t shapes{};       // the shapes folded (docs/datalog-reasoning-design.md, D2)
    uint64_t folded{};       // the program's rules folded into them
};

struct DatalogOptions {
    // Rules that differ only in constants become one rule and a relation of their
    // constants when there are at least so many of them; 0: never. 1 folds every
    // shape: a rule of any shape the program has can then come and go by a step
    // (rule_changes).
    size_t fold_from{16};
    // The rounds a recursion may take in a step; one that goes on longer is an error.
    size_t rounds{1'000'000};
};

// A change of an input relation (8.2, I1): +1 inserts the tuple, -1 deletes it.
struct DatalogChange {
    std::string rel;
    std::vector<Value> tuple;
    int weight{1};
};

// A change of a relation in a step: the tuple appeared (+1) or disappeared
// (-1); its strings valid until the next step.
struct DatalogDelta {
    std::string_view rel;
    std::vector<Value> tuple;
    int weight{};
};

// A Soufflé kind's type in the core: number bigint, unsigned ubigint, float
// double precision, symbol text.
SqlType type_of(ee::Kind k) noexcept;

struct Ctx;    // lib/exec/exec.hpp
struct Plan;
class ProgramQuestion;
class Rows;

class DatalogEngine {
public:
    explicit DatalogEngine(ee::Analysed program, const DatalogOptions& options = {});
    ~DatalogEngine();
    DatalogEngine(DatalogEngine&&) noexcept;
    DatalogEngine& operator=(DatalogEngine&&) noexcept;

    // The program as it runs: folded rules are one, their constants the rows of
    // relations named `$shape<n>`, the last of its relations.
    const ee::Program& program() const noexcept;

    // A tuple of the relation to start from (a .input's), before run(); its
    // values of the attributes' types (type_of), strings copied.
    Expected<void> add_tuple(std::string_view rel, std::span<const Value> t);

    // A tuple of the relation from its fields' text, as a facts file has them (a
    // record's as `[f, ...]` or nil, docs/sql-engine-design.md, 5.2.1, V7.2):
    // the values to add_tuple or step. A record is a reference into this engine's
    // record table, so another engine's tuple with records goes over as text.
    // Strings are views into `fields`.
    Expected<std::vector<Value>> parse_tuple(std::string_view rel, std::span<const std::string_view> fields);

    // .input relations from `dir` as Soufflé reads them: `<name>.facts` (or the
    // directive's filename), tab-separated (or its delimiter).
    Expected<void> load_inputs(const std::string& dir);

    Expected<void> run();
    // The same inside of an SQL statement: `ctx`'s interrupt and deadline are looked at in
    // each round and in long rules (V-a).
    Expected<void> run(Ctx& ctx);

    // An incremental step after run() (docs/datalog-recursion-design.md, section 7): the
    // changes of input relations in, every relation's changes out (and to the subscribers).
    // The first one makes the circuit, which costs a run; the others cost what they change.
    // UNSUPPORTED, with the place, for a program the circuit does not take (autoinc()).
    // After an error nothing has changed.
    // `batch(D + changes) == step(batch(D), changes)` for every relation.
    Expected<std::vector<DatalogDelta>> step(std::span<const DatalogChange> changes);
    // Rules (and facts) as changes for step: +1 adds them, -1 takes them away, with
    // the other changes of that step. A rule has a shape the program folded
    // (DatalogOptions::fold_from); it is what it says, so one that is there
    // already is not added again, and one -1 takes it away. Their strings are
    // valid until the next step is made.
    Expected<std::vector<DatalogChange>> rule_changes(std::string_view rules, int weight);
    void subscribe(std::string_view rel, std::function<void(const DatalogDelta&)> fn);

    // A relation's tuples; strings valid until the next step.
    std::vector<std::vector<Value>> tuples(std::string_view rel) const;

    // The tuples of a relation.
    size_t size(std::string_view rel) const;
    const DatalogStats& stats() const noexcept;

    // .output relations into `dir` as `<name>.csv` (or the directive's
    // filename), tab-separated, rows in the values' order; IO=stdout and
    // .printsize to `out`.
    Expected<void> write_outputs(const std::string& dir, std::ostream& out);

    // The rows of a relation as text, in the values' order.
    std::vector<std::string> lines(std::string_view rel, std::string_view delimiter = "\t") const;
    // A value of the relation's attribute as text, as parse_tuple reads it back:
    // the outputs' text, but a record's symbols quoted (`["a,b", 1]`; Q-R28).
    std::string field_text(std::string_view rel, size_t attr, const Value& v) const;

    // V-a (PK::program): the rows a view's program puts out, over its plan's inputs.
    static Expected<std::shared_ptr<const Rows>> run_program(const Plan& p, Ctx& ctx);
    // V-f: the program made for the question of the plan (docs/sql-datalog-views-design.md, 16).
    static Expected<std::shared_ptr<const ProgramQuestion>> program_question(const Plan& p,
        const std::function<Expected<std::shared_ptr<Plan>>(size_t, const std::vector<uint32_t>&)>& read);

private:
    struct Impl;
    struct Question;
    struct Answers;
    std::unique_ptr<Impl> impl_;
};

}
