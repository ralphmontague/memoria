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

// The Datalog parser's builder (docs/sql-engine-design.md, 6.7): the reader of
// the parse's tree (grammars/datalog.peg) makes the IR through it, with names.

#include <memoria/sql/datalog.hpp>

#include <memoria/ee/ir.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

// A body in disjunctive normal form: each element a conjunction, a rule of its own.
// One of the alternatives of a body, `;` multiplied out, and its text.
struct Alternative {
    std::vector<ee::Literal> body;
    std::string text;
};
using Dnf = std::vector<Alternative>;

struct IoTarget {
    std::string name;
    ee::Loc loc;
    std::vector<std::pair<std::string, std::string>> params;
};

enum class ConstForm { integer, unsigned_, float_, string };

std::string unquote(std::string_view s);

// Deep copies: analysis writes into expressions, and a rule split from a
// disjunction must not share them with its siblings.
ee::ExprPtr clone(const ee::ExprPtr& e);
ee::Literal clone(const ee::Literal& l);
ee::Atom clone(const ee::Atom& a);

Dnf dnf_and(const Dnf& a, const Dnf& b);

inline ee::Literal positive(ee::Atom a) { ee::Literal l; l.kind = ee::LitKind::atom; l.atom = std::move(a); return l; }
inline ee::Literal negation(ee::Atom a) { ee::Literal l; l.kind = ee::LitKind::negation; l.atom = std::move(a); return l; }
inline ee::Literal constraint(ee::ExprPtr c) { ee::Literal l; l.kind = ee::LitKind::constraint; l.cond = std::move(c); return l; }

// A program's text as the parser gets it: its macros expanded, and the dots that a directive's
// name could be read from (`crm.company`) replaced by NameDot. A piece's bytes come from the
// source from `from` on; those of an expanded macro all from the place of its name.
struct ProgramText {
    static constexpr char NameDot = '\x01';

    std::string text;
    struct Piece {
        size_t at{};
        size_t from{};
        bool macro{};
    };
    std::vector<Piece> pieces;   // none: the text is the source

    // The place in the source of a byte of the text.
    size_t origin(size_t off) const noexcept;
};

// A text that is read, and where it stands in its file.
struct ProgramSource {
    ProgramSource(std::string_view source, const ProgramText& text, ee::Loc begins = {1, 1, 0});

    std::string_view source;
    const ProgramText* text;
    ee::Loc begins;
    std::vector<size_t> line_starts;
};

// What the text of a program leaves to others (docs/query-core-design.md, 2): relations that it neither declares nor derives.
// Places are in the text that the parser reads.
struct OpenProgram {
    struct Arg {
        std::string column;          // as it is named; empty: by its place
        enum class Is: uint8_t { value, any, null } is{};
        size_t at{};                 // from after the `(` or the comma to the next one
        size_t end{};
    };
    struct Atom {
        std::string rel;
        size_t at{};                 // its name
        size_t end{};
        std::vector<Arg> args;
        bool counted{};              // in a count, a sum or a mean: how many rows there are matters
        bool head{};
        ee::Loc loc;
    };
    std::vector<Atom> atoms;
    std::vector<std::pair<std::string, ee::Loc>> outputs;      // of `.output`, where the relation is not declared
    ProgramText text;
};

// The column of this name, or else of the name in small letters, as SQL reads it; `n`: none.
size_t column_of(std::string_view name, size_t n, const std::function<std::string_view(size_t)>& column);

// The arguments of an atom that name their columns, in the places of these. What is wrong; none: nothing.
std::optional<DatalogError> place_args(ee::Atom& a, std::span<const ee::Attr> columns, bool head);
// The same in all rules, for the relations that `columns` knows.
using ColumnsOf = std::function<const std::vector<ee::Attr>*(std::string_view relation)>;
std::optional<DatalogError> place_names(std::vector<ee::Rule>& rules, const ColumnsOf& columns);

class DatalogState {
public:
    // The source as written, and the text the tree was read from.
    DatalogState(std::string_view source, const ProgramText& text, std::string file);

    // The place in the source of a byte offset of the text.
    size_t origin(size_t offset) const noexcept { return now_->text->origin(offset); }
    // Its line and column there.
    ee::Loc loc(size_t offset) const noexcept;
    // What is written there; nothing if the length is not known.
    std::string source(size_t off, size_t length) const;
    // The text whose places those are: the program's, or one of a definition that is elsewhere.
    const ProgramSource* reading() const noexcept { return now_; }
    void read(const ProgramSource* s) noexcept { now_ = s; }

    struct Qualifier {
        std::string_view name;
        ee::Loc loc;
        std::vector<std::vector<std::string>> keys;   // choice-domain's
        bool comma{};                                 // it stands after one
    };
    bool add_decl(std::string_view name, ee::Loc loc, std::vector<ee::Attr> attrs, const std::vector<Qualifier>& qualifiers);
    bool add_type(std::string_view name, ee::Loc loc, const std::vector<std::string>& parts);
    // `.type R = [a: T, ...]` (V7.2).
    bool add_record_type(std::string_view name, ee::Loc loc, std::vector<ee::Attr> fields);
    // `.type A = B {a: T, ...} | ...` (V7.3).
    bool add_adt(std::string_view name, ee::Loc loc, std::vector<std::pair<std::string, std::vector<ee::Attr>>> branches);
    bool add_io(std::string_view directive, std::vector<IoTarget>& targets);
    bool add_clause(std::vector<ee::Atom> heads, Dnf body);

    // `loc`: the name's or the operator's place (none: the first argument's).
    ee::ExprPtr functor(std::string_view name, ee::Loc loc, std::vector<ee::ExprPtr> args);
    ee::ExprPtr variable(std::string_view name, ee::Loc loc);
    ee::ExprPtr constant(std::string_view text, ConstForm form, ee::Loc loc);
    ee::ExprPtr negate(ee::Loc minus, ee::ExprPtr e);
    ee::ExprPtr aggregate(std::string_view fn, ee::Loc loc, ee::ExprPtr target, std::vector<ee::Literal> body,
                          std::vector<ee::ExprPtr> by = {});
    // `[e, ...]`; nil.
    ee::ExprPtr record(ee::Loc loc, std::vector<ee::ExprPtr> fields);
    ee::ExprPtr nil(ee::Loc loc);
    // `$B(e, ...)`, `$B`.
    ee::ExprPtr constructor(std::string_view branch, ee::Loc loc, std::vector<ee::ExprPtr> args);
    // `fact r(e, ...)`, `fact !r(e, ...)`.
    ee::ExprPtr fact(std::string_view relation, bool denied, ee::Loc loc, std::vector<ee::ExprPtr> args);

    // Resolves the declarations' types and the directives' relations; the
    // program, or the first error.
    std::optional<DatalogError> finish();

    // An error the reader finds (finish() reports the first).
    void add_error(ee::Loc loc, std::string what, std::string code = "42601", std::string hint = {})
    {
        if (loc.text) what += inside;
        errors_.push_back({loc, std::move(what), std::move(code), std::move(hint), loc.text ? program.file_of(loc) : std::string()});
    }
    bool wrong() const noexcept { return !errors_.empty(); }
    std::string inside;              // of an error in another text: the instance that it is in

    // A relation that a component's instance was given, to be looked at when all are declared.
    struct Given {
        ee::Loc at;
        std::string component;
        std::string name;            // the component's for it
        std::vector<ee::Attr> attrs;
        std::string rel;
    };
    std::vector<Given> given;

    ee::Program program;
    bool sql_types{};      // a view's program: a type may be one of SQL's (datalog_domain_kind)
    const ee::Program* known{};      // what was declared before this text
    OpenProgram* open{};             // what the program lacks is collected
    // Whether the text that is read is the program's own, not the library's.
    bool own() const noexcept { return now_ == &source_; }

private:
    ProgramSource source_;
    const ProgramSource* now_;
    // A type's parts: base names or other types.
    std::map<std::string, std::pair<std::vector<std::string>, ee::Loc>, std::less<>> types_;
    std::map<std::string, std::pair<std::vector<ee::Attr>, ee::Loc>, std::less<>> records_;
    std::vector<std::pair<std::string, ee::Loc>> eqrels_;
    std::map<std::string, std::pair<std::vector<std::pair<std::string, std::vector<ee::Attr>>>, ee::Loc>, std::less<>> adts_;
    // The records of the rules as pack and unpack functors (V7.2).
    void lower_records();
    struct Io {
        std::string directive;
        std::string name;
        std::vector<std::pair<std::string, std::string>> params;
        ee::Loc loc;
    };
    std::vector<Io> ios_;
    void new_type(std::string_view name, ee::Loc at);
    std::vector<DatalogError> errors_;
};

}
