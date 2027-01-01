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

// The core IR (docs/sql-engine-design.md, 5 and 5.2): relations, facts and rules.
// A front end (Datalog, SQL) produces it with names; analyse() resolves the
// names, types the expressions and orders the strata.

#include <memoria/ee/over.hpp>
#include <memoria/ee/values.hpp>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace memoria::ee {

struct Loc {
    uint32_t line{};
    uint32_t column{};
    uint32_t text{};           // whose: 0 the program's own, n the nth of Program::texts
};

// The same, for whoever has the file elsewhere.
struct Place {
    uint32_t line{};
    uint32_t column{};

    Place() = default;
    Place(Loc l) noexcept: line(l.line), column(l.column) {}
    operator Loc() const noexcept { return {line, column, 0}; }
};

struct Attr {
    std::string name;
    Kind kind{Kind::number};
    std::string type_name;   // as declared ("number", a .type's name)
    std::string record;      // the record type it is (its name), or empty (V7.2)
    std::string domain;      // a type of whoever has the program, whose values are words of the kind ("date"); empty: none
};

// What a relation is to steps (docs/datalog-events-design.md). All but `plain` need a machine that
// makes them (memoria/circuit/machine.hpp).
enum class RelKind: uint8_t {
    plain,      // derived by rules, or an input
    event,      // its rows are there for one step
    state,      // its rows stay; rules may wish them in or out
    timer,      // an event of the time its first column names
    action,     // its rows are handed out at the step's end
};

struct RelDecl {
    std::string name;
    std::vector<Attr> attrs;
    bool input{};
    bool output{};
    bool printsize{};
    std::map<std::string, std::string> input_params;
    std::map<std::string, std::string> output_params;
    Loc loc;
    Loc io;                    // its last .input, .output or .printsize
    // choice-domain's keys (V7.5): a tuple whose values of a key's attributes
    // another tuple has already is not added (the first one stays).
    std::vector<std::vector<int>> choice;
    RelKind is{RelKind::plain};
    bool demand{};             // its rows are derived when they are asked for (docs/datalog-why-design.md, 6); a run derives all
    bool single{};             // one row at a time: to join it with nothing multiplies nothing
    bool open{};               // a state of which not all is known: a row is there, or known not to be, or neither (docs/deem-sides-design.md, 3)
    bool said{};               // an event's rows come from somebody who cannot say why, a model or a service (docs/deem-traces-design.md, 2)
    bool dated{};              // a state whose rows are kept with when they came and who wrote them: "dated r" after it (docs/deem-traces-design.md, 4)
    bool circular{};           // it may be on a circle through a negation: what the rules leave undecided is in its gap (docs/deem-circles-design.md)
    int8_t best{};             // of the rows that are equal but in the last column the one with the least of it is kept, -1, or the greatest, 1 (docs/deem-circles-design.md, 3)
    bool hidden{};             // whoever runs the machine has it for itself: what is told of the steps leaves it out
    std::vector<int> key;      // two rows that are equal in these columns exclude each other (docs/deem-exceptions-design.md)
};

struct Literal;
struct Expr;
using ExprPtr = std::shared_ptr<Expr>;

enum class ExprOp: uint8_t {
    var,        // name; var: its index after analysis
    unnamed,    // _
    constant,   // text: its literal text; kind: number, unsigned, float or symbol
    functor,    // name ("+", "cat", "<", "match", ...); args
    aggregate,  // name ("count", "sum", "min", "max", "mean", "pick"); args: [target], of a pick what it is drawn by too; body
    record,     // [args...], or nil (name "nil"): the reader's; lowered to pack/unpack
                // functors before analysis (docs/sql-engine-design.md, 5.2.1, V7.2)
};

struct Expr {
    ExprOp op{};
    Loc loc;
    std::string name;
    std::string text;
    std::string domain{};           // of `@rf`, what is read of a fact: SQL's type of the column, as Attr::domain; whoever looks at SQL's types reads it
    std::vector<ExprPtr> args;
    std::vector<Literal> body;      // an aggregate's
    bool literal_float{};           // a constant written as a float
    bool literal_unsigned{};        // a constant written with a `u`
    bool literal_string{};

    // After analysis.
    Kind kind{Kind::number};
    int var{-1};
    Word value{};                   // a constant's
    std::vector<int> locals;        // an aggregate's own variables
    std::vector<int> witnesses;     // of min, max, pick: locals the head reads
};

struct Atom {
    // `+` or `-`: in a head a wish that the row be there, or not; in a body, that it came or went.
    // `m` or `g`, in a body: `may` and `gap`, the row is possible, and possible and not certain (docs/deem-sides-design.md);
    // `^`, which a machine writes for them: it is among those that are there or may be.
    // `!`, written `+!`: that it is known not to be so, wished or come; `n`, in a head: the same, from outside; `m` in a head: it is possible.
    char change{};
    std::string rel;
    std::vector<ExprPtr> args;
    std::vector<std::string> names{};    // the columns that the arguments are of, where they are named; the reader of a text puts them in their places
    Loc loc;
    int rel_id{-1};
    bool first{};              // to be met before the rule's other conditions: what a question asks
    bool last{};               // a negation: to be met after them
    bool at_once{};            // of a negation: no such row is there now, whether the relation is finished or not
    char side{};               // which rows of a relation with two sides a machine reads: `u`, those of `must`, or `m`, those of `may`
};

// The relation that a dated state has beside it: its columns, the time of the step in which the row came, and who wrote it.
inline constexpr std::string_view DATED = "dated ";
inline bool is_dates(std::string_view relation) noexcept { return relation.starts_with(DATED); }
RelDecl dates_of(const RelDecl& state);
// Whether the second says what the first did: names, types, and what the relation is to steps.
bool same_declaration(const RelDecl& a, const RelDecl& b);

// As it is written before the relation's name.
constexpr std::string_view sign_text(char change) noexcept
{
    switch (change) {
        case '+': return "+";
        case '-': return "-";
        case '!': return "+!";
        case 'n': return "!";
        case '^':
        case 'm': return "may ";
        case 'g': return "gap ";
        default: return "";
    }
}

enum class LitKind: uint8_t {
    atom,
    negation,
    constraint,   // cond: an expression of kind boolean
};

struct Literal {
    LitKind kind{};
    Atom atom;
    ExprPtr cond;
};

struct Rule {
    Atom head;
    std::vector<Literal> body;
    Loc loc;
    std::string phase;         // empty: the first
    std::string text;          // as written, where the reader knows it; not of a fact
    std::string label;         // by which `.over` says what wins, if its head has a key
    // After analysis.
    int vars{};
    std::vector<std::string> var_names;
};

// The library's text `time` is the file `library/time.dl` in places. What only looks senseless in it is not told: its author meant it.
constexpr std::string_view LIBRARY_FILES = "library/";
// The text that a program has as a row of `sys_program`, `late`, is the file `{late}`, and what it takes from the library `{late}/library/time.dl`.
constexpr std::string_view text_in(std::string_view file) noexcept
{
    if (!file.starts_with('{')) {
        return {};
    }
    const size_t library = file.ends_with('}') ? file.size() - 1 : file.rfind("}/library/");
    return library == file.npos ? std::string_view() : file.substr(1, library - 1);
}
constexpr bool of_library(std::string_view file) noexcept
{
    const size_t of = file.starts_with('{') && !file.ends_with('}') ? file.rfind("}/library/") : file.npos;
    return file.substr(of == file.npos ? 0 : of + 2).starts_with(LIBRARY_FILES);
}

inline std::string instance_there(const std::string& name) { return "there is an instance '" + name + "' already"; }

struct Program {
    std::string file;
    // Of a text that sys_program has: the instances that it makes and that were declared before, for it is read once more when it goes.
    std::vector<std::pair<std::string, Loc>> again;
    std::vector<std::string> texts;    // the files of definitions that were not in the program's own text
    const std::string& file_of(Loc at) const noexcept { return at.text ? texts[at.text - 1] : file; }
    OverVector<RelDecl> rels;
    std::vector<Rule> rules;   // a fact is a rule without a body
    std::vector<std::string> phases;   // in their order; none: one without a name
    Loc phased;                        // where the last of them is named first
    // `.budget r n`: the levels a recursion with r may take in a step.
    struct Budget {
        std::string rel;
        uint64_t levels{};
        Loc loc;
    };
    std::vector<Budget> budgets;
    // The record types (V7.2): their fields, each a number (a record's reference,
    // 0 nil) when it is a record itself.
    OverMap<std::string, std::vector<Attr>, std::less<>> records;
    // The ADTs (V7.3): their branches' names, a branch's tag its index (in the
    // names' order, as Soufflé's). A branch `B` is the record type `$B`: its tag,
    // then its fields; an ADT of branches without fields (an enumeration) is its
    // tag itself.
    OverMap<std::string, std::vector<std::string>, std::less<>> adts;
    // A fact as a value (docs/deem-traces-design.md, 1): the type `fact`, and for each relation `r` that some text makes one of, the record type `fact r`:
    // the relation's name, then the columns. `fact !r` is of a row known not to be so, and its name is `!r`. A machine has these types for the facts that it met.
    static constexpr std::string_view FACT = "fact";
    // A name for `unsigned` that is there without a declaration: a place in a tree (memoria/ee/path.hpp).
    static constexpr std::string_view PATH = "path";
    // The same for `number`: a moment, as `now` has them. A program with SQL's types has it as timestamptz.
    static constexpr std::string_view INSTANT = "instant";
    static std::string fact_type(std::string_view name) { return std::string(FACT) + " " + std::string(name); }
    static std::vector<Attr> fact_fields(const RelDecl& r)
    {
        std::vector<Attr> fields{{"$relation", Kind::symbol, "symbol", ""}};
        fields.insert(fields.end(), r.attrs.begin(), r.attrs.end());
        return fields;
    }
    static constexpr bool is_fact_type(std::string_view record) noexcept { return record.starts_with("fact "); }
    // Other names of types (`.type Id = number`): what an attribute of one is.
    OverMap<std::string, Attr, std::less<>> types;
    // The components defined, as written, for a text that comes later; and the texts of the library that are used, by their names
    // (docs/deem-components-design.md, 4).
    struct Component {
        std::string text;
        std::string file;
        Loc loc;                       // where it begins there
    };
    OverMap<std::string, Component, std::less<>> components;
    OverMap<std::string, std::string, std::less<>> uses;
    bool is_enum(std::string_view adt) const noexcept {
        const auto* const is = adts.get(adt);
        if (!is) return false;
        for (const auto& b: *is) {
            const auto* const fields = records.get("$" + b);
            if (fields && fields->size() > 1) return false;
        }
        return true;
    }

    // One that declares what `base` does, which outlives it, and may declare more. Rules, phases and budgets are not of it.
    static Program on(const Program& base) {
        Program p;
        p.file = base.file;
        p.rels = OverVector<RelDecl>::on(base.rels);
        p.records = decltype(p.records)::on(base.records);
        p.adts = decltype(p.adts)::on(base.adts);
        p.types = decltype(p.types)::on(base.types);
        p.components = decltype(p.components)::on(base.components);
        p.uses = decltype(p.uses)::on(base.uses);
        p.by_name = decltype(p.by_name)::on(base.by_name);
        return p;
    }

    // One more declaration, found by its name without a look at the others while all are added so.
    void add_rel(RelDecl d) {
        by_name.emplace(d.name, int(rels.size()));
        rels.push_back(std::move(d));
    }
    OverMap<std::string, int, std::less<>> by_name;

    int find_rel(std::string_view name) const noexcept {
        if (by_name.size() == rels.size()) {
            const int* const at = by_name.get(name);
            return at ? *at : -1;
        }
        for (size_t i = 0; i < rels.size(); i++) {
            if (rels[i].name == name) {
                return int(i);
            }
        }
        return -1;
    }
};

}
