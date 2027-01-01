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

// Reeve (docs/reeve-design.md): a module's text as a tree. The language's own parser is
// written by hand (parse.cpp); a piece of SQL or Datalog in the text is found by the
// language's own lexical rules, its captures (`$name`, `${..}`) taken out, and the rest
// given to that language's parser (4.1).

#include <memoria/core/error.hpp>
#include <memoria/sql/datalog.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::reeve {

using Pos = uint32_t;   // a byte of the module's text

struct Expr;
struct Stmt;
struct Fn;
using ExprP = std::unique_ptr<Expr>;
using Stmts = std::vector<std::unique_ptr<Stmt>>;

// A type as written: a name (int, relation, a schema's, m.Order), [T], T?.
struct Type {
    std::string name;                 // empty: none given
    std::unique_ptr<Type> elem;       // [T]: name empty
    bool opt{};
    Pos pos{};
    bool fact{};                      // of an action's argument: a fact of the rules', here the text of one
    bool given() const noexcept { return elem || !name.empty(); }
};
std::string type_text(const Type& t);

// A variable's declaration. `boxed`: a function value (`fn`) made inside its scope uses it,
// so it lives in a cell that both hold.
struct Var {
    std::string name;
    Pos pos{};
    const Fn* fn{};                   // the function whose frame it is of
    int slot{-1};
    bool boxed{};
    bool constant{};                  // a parameter of a `for`, a pattern's: may still be assigned; a const may not
    bool assigned{};                  // changed somewhere after it was made
};

// A piece of SQL: text between captures. Statements of `sql { a; b }` are a piece each.
struct Capture {
    ExprP expr;
    Pos at{};                         // its `$`
    uint32_t part{};                  // stands after parts[part]
    bool relation{};                  // where SQL wants a relation, not a value (the SQL parser's word)
    bool target{};                    // a table that the statement writes to or makes: no query stands there
};
struct SqlPiece {
    std::vector<std::string> parts;   // captures.size() + 1 of them
    std::vector<Pos> starts;          // each part's first byte in the module's text
    std::vector<Capture> captures;
    Pos begin{}, end{};
    bool query{};                     // SELECT, VALUES, TABLE, WITH .. SELECT, SHOW: a relation
    bool returning{};                 // a statement that writes, with rows
    std::string word;                 // "INSERT", "CREATE TABLE", ...
};

enum class EK : uint8_t {
    null_, bool_, int_, num, str, name, field, index, slice, call, method, neg, not_, bin, and_, or_, is_null,
    as_, doc, array, comp, fn, sql, sql_block, ask, call_actor
};

enum class BinOp : uint8_t { add, sub, mul, div, mod, cat, eq, ne, lt, le, gt, ge };
const char* op_text(BinOp op) noexcept;

// What a name means (the checker's).
enum class NameKind : uint8_t { unknown, var, fn, rules, constant, builtin, sqlfn, module, service, actor, schema, self };

struct DocItem {
    std::string key;                  // empty: `..value`
    ExprP value;
    Pos pos{};
};

struct Expr {
    EK k{};
    Pos pos{};
    // null_, bool_ (b), int_ (i), num (text), name (text), field (a, text, b: `?`), index (a[b]),
    // slice (a[b..c]), call (a, args), method (a.text(args)), neg/not_ (a), bin (op, a, c),
    // and_/or_ (a, c), as_ (a, type), doc (items), array (items), comp (a for vars in c if d),
    // str (parts and args between them), fn, sql, sql_block, ask (a: method), call_actor (a: method)
    bool b{};
    int64_t i{};
    std::string text;
    BinOp op{};
    ExprP a, c, d;
    std::vector<ExprP> args;
    std::vector<std::string> parts;
    std::vector<DocItem> items;
    Type type;
    std::unique_ptr<Fn> fn;
    std::vector<SqlPiece> sql;        // sql: one; sql_block: its statements
    std::vector<std::unique_ptr<Var>> vars;   // comp's
    // The checker's.
    NameKind is{};
    Var* var{};
    int index{-1};                    // fn, rules, constant, schema, actor: its number in the module; builtin: its code
};

enum class PK : uint8_t { bind, any, literal, doc, array };
struct Pattern {
    PK k{};
    Pos pos{};
    std::unique_ptr<Var> var;         // bind; doc's and array's `..rest` (null: none)
    ExprP literal;
    std::vector<std::pair<std::string, std::unique_ptr<Pattern>>> fields;   // doc; array: names empty
    bool rest{};                      // `..`
};
struct Arm {
    std::unique_ptr<Pattern> pat;
    ExprP guard;
    Stmts body;
};

enum class SK_ : uint8_t {
    let, assign, expr, if_, while_, for_, match, return_, break_, continue_, try_, transaction, send, do_, cancel, stub, block
};
struct Stmt {
    SK_ k{};
    Pos pos{};
    std::vector<std::unique_ptr<Var>> vars;   // let: one; for: one or two; catch: one or none
    ExprP target;                     // assign: a name, or name.field of a draft
    ExprP e;                          // the value, the condition, the sequence
    ExprP to;                         // for i in e..to
    bool range{};
    Stmts body, else_;                // if, while, for, try (else_: catch's)
    bool has_catch{};
    std::vector<Arm> arms;
    std::string name;                 // do, cancel: the action; stub: the service
    std::vector<ExprP> args;          // do, cancel (null: `_`)
    std::vector<std::unique_ptr<Fn>> fns;   // stub's
    int index{-1};
};

struct Param {
    std::string name;
    Type type;
    Pos pos{};
};

enum class FnKind : uint8_t { fn, task, lambda, test, on, action, constant };
struct Fn {
    FnKind kind{};
    std::string name;                 // "" of a lambda; a test's title
    bool pub{};
    Pos pos{};
    std::vector<Param> params;
    std::vector<std::unique_ptr<Var>> vars;   // the parameters' variables
    Type ret;
    Stmts body;
    ExprP value;                      // a constant's
    // The checker's.
    int slots{};
    std::vector<Var*> outer;          // a lambda's: the cells it takes
    const Fn* parent{};
    // an action's
    bool once{};
    int retry{};
    std::string within;
    std::string event, outcome;       // on: the event, "failed" | "unknown"
    int actor{-1};
};

struct SchemaField {
    std::string name;
    Type type;
    Pos pos{};
};
struct Schema {
    std::string name;
    bool pub{};
    Pos pos{};
    std::vector<SchemaField> fields;
    bool open{};                      // `..`: other fields are allowed
};

// A set of rules: Datalog's text between its captures.
struct RulesPiece {
    std::vector<std::string> parts;
    std::vector<Pos> starts;
    std::vector<Capture> captures;
    Pos begin{}, end{};
};
struct Rules {
    std::string name;                 // "" of an actor's own
    bool pub{};
    Pos pos{};
    std::vector<Param> params;
    std::vector<std::unique_ptr<Var>> vars;   // the parameters that are values
    RulesPiece text;
    int slots{};
};

struct Rel {
    enum Kind : uint8_t { event, state, timer } kind{};
    std::string name;
    bool pub{};
    Pos pos{};
    std::vector<Param> cols;
    bool open{}, dated{}, said{};     // as Datalog has them: ee::RelDecl
    // The rows that are known not to be so, of the open state before it: `not_hot` of `hot`. Handlers have it as a state of its own.
    bool denies{};
    bool is_event(std::string_view n) const noexcept { return kind == event && name == n; }
};
struct Actor {
    std::string name;
    bool pub{};
    Pos pos{};
    std::vector<Rel> rels;
    std::vector<std::unique_ptr<Fn>> handlers;
    std::vector<int> fns;             // its functions and actions in Module::fns
    std::vector<Rules> rules;
};

struct Use {
    std::string name;                 // the module's or the service's
    std::string as;
    bool service{};
    Pos pos{};
};

// An item of a module for who asks about the program (11.6), an actor's own among them
// ("stock.taken", "stock.on failed").
struct Item {
    std::string kind, name;
    bool pub{};
    Pos begin{}, end{};
    int params{-1};                   // -1: it takes none by its kind
    std::string arguments, result;    // as written
};
// A place that names a function, a set of rules, a constant or a schema.
struct Reference {
    Pos pos{};
    std::string module;               // another module's; empty: this one's, or SQL's
    std::string name;
    std::string kind;                 // fn, task, rules, const, schema, action, sql, service (`module` the service's name); another module's function: fn
    int args{-1};                     // of a call
    const Expr* argument{};           // a service's: its document
    bool alone{};                     // likewise: a statement of its own, and nobody takes what it gives
    std::vector<std::string> by;      // likewise: the methods that gave the object whose `name` is, `s.snapshot(..).users(..).name(..)`
};

using LibraryTexts = std::map<std::string, std::string, std::less<>>;

struct Module {
    std::string name;
    Pos name_pos{};
    std::vector<Use> uses;
    std::vector<std::unique_ptr<Fn>> consts;
    std::vector<Schema> schemas;
    std::vector<std::unique_ptr<Fn>> fns;
    std::vector<Rules> rules;
    std::vector<Actor> actors;
    std::vector<std::unique_ptr<Fn>> tests;
    // The checker's: functions of SQL's called by name (4.1's `lower(x)`): the definition looks
    // whether there are such.
    std::vector<std::pair<std::string, Pos>> sql_functions;
    // The same of relations that its rules name and neither have nor derive: tables and views, or else the error that there is none.
    struct RuleTable {
        std::string schema, name;
        Pos at{};
        std::string what, hint;
        std::string program;      // one rule that reads the same columns of it
    };
    std::vector<RuleTable> rule_tables;
    // A piece of code (parse_piece): its statements' number in `fns`, whether they are a task's
    // by what they do.
    int piece{-1};
    bool tasks{};
    // For the program's relations (11.6): the parser's items; the checker's references,
    // statements of SQL, and the texts that `table("..")` and `sql_text("..")` are given.
    std::vector<Item> items;
    std::vector<Reference> references;
    std::vector<const SqlPiece*> statements;
    std::vector<std::pair<Pos, std::string>> texts;
    // The checker's: the texts of Deem's library that its rules bring in by `.use`, by their names. They are kept with the module.
    std::shared_ptr<const LibraryTexts> library;
};

// The functions the language has of its own.
enum class BI : uint8_t {
    now, interval, len, coalesce, rows, row, value, exists, count, keep, table, sql_text, fail, assert_, error_of, draft, sum, min, max,
    log, keys, has, get, random, reject, reply, next_id, pass, stream
};
struct Builtin {
    std::string_view name;
    BI is;
    int8_t least, most;     // arguments; most -1: any number
};
std::span<const Builtin> builtins() noexcept;

struct Diag {
    Pos pos{};
    std::string what;
    std::string hint;
};

struct Parsed {
    std::shared_ptr<const Module> module;   // null: errors
    std::vector<Diag> errors;               // in the order of their places
};

// A module's text parsed and its names checked. Several errors come at once: the parser
// goes on after a `;` or a `}`. `library`: where `.use` of its rules looks, the server's or what was kept with the module.
Parsed parse_module(std::string_view text, const DatalogLibrary* library = nullptr);
// A piece of code (docs/reeve-design.md, 11.2): statements with declarations among them, its value
// the last one's. `modules`: those of the database, known in it without `use`. `kind`: `test` may
// do all, `fn` and `task` what these may.
Parsed parse_piece(std::string_view text, const std::vector<std::string>& modules, FnKind kind);
// A module's text with the items of `piece` in it: each in the place of the one of its name, or
// at the end (11.5). Errors: of the piece.
std::string with_items(std::string_view text, std::string_view piece, std::vector<Diag>& errors);
inline constexpr std::string_view PieceName = "(code)";
// 4.3: `f(sql select a from t, 3)` is one argument, whose FROM goes on.
inline constexpr std::string_view CommaHint = "a comma after a query is SQL's: beside other arguments a query stands in braces, `f(sql { .. }, x)`";

// The checker (check.cpp): names, places, numbers of arguments; the pieces of SQL and Datalog
// given to their parsers.
void check_module(Module& m, std::string_view text, std::vector<Diag>& errors, const DatalogLibrary* library = nullptr);

// A piece of SQL as one text, a capture a parameter `$n` (or, where a relation is wanted, a name);
// `place` gives the module's byte of a byte of it.
struct SqlText {
    std::string text;
    struct Run { uint32_t at; Pos from; bool capture; };
    std::vector<Run> runs;
    Pos place(size_t at) const noexcept;
    int capture_at(size_t at) const noexcept;   // the capture that begins there, -1: none
};
inline constexpr std::string_view RelationName = "reeve_relation";   // stands for a captured relation
SqlText sql_text_of(const SqlPiece& p);

// The rules' text checked by Datalog's parser (rules.cpp).
// `used`: gets the library's texts that they bring in.
void check_rules(const Rules& r, Module& m, const Actor* a, std::vector<Diag>& errors, const DatalogLibrary* library, LibraryTexts& used);

std::pair<uint32_t, uint32_t> line_column(std::string_view text, Pos at) noexcept;

// The name of `all` nearest to `name`, empty if none is near.
std::string nearest(std::string_view name, const std::vector<std::string>& all);

}
