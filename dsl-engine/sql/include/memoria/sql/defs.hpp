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

// M4 B6a (docs/sql-binder-writ-design.md): a parsed statement as its users name it, its
// kind and its handle, apart from the AST (ast::SK and ast::StmtP are these until B6e
// deletes ast.hpp).

// M4 B6e1 (docs/sql-binder-writ-design.md): the definitions a statement's reader returns by
// value (stmt_ref.hpp): a column's, a check's, a partition key's and bound's, a foreign
// key's, a sequence's and a database's options, a role's option, a privilege, a cursor's
// options, FETCH's direction, LIKE, a function's definition, arguments and name, a
// trigger's, a policy's. Their expressions are handles (ExprH) keeping the item's
// document. ast.hpp includes it after ExprH (standalone once B6e3 has moved the readers
// out); `ast::` names them too until B6e4.

#pragma once

#include <memoria/sql/kinds.hpp>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql::ast {
struct Expr;   // lib/ir/ast.hpp's: the writer's input
struct Stmt;
}   // namespace memoria::sql::ast

namespace memoria::sql {

// A sequence's options as written (docs/sql-sequences-design.md, SQ1): CREATE
// SEQUENCE's and ALTER SEQUENCE's, each in the order given; PostgreSQL's
// DefElem list. `name` lower-cased: as, increment, minvalue, maxvalue, start,
// cache, cycle, owned_by, restart; sequence_name (an identity's, SQ3).
struct SeqOpt {
    std::string name;
    bool no{};                       // NO MINVALUE | MAXVALUE | CYCLE
    bool has_value{};                // a number given (RESTART without one: none)
    std::string value;               // its text, signed ("-5", "1.5")
    TypeName type;                   // AS's
    std::vector<std::string> names;  // OWNED BY's; SEQUENCE NAME's (SQ3: an identity's), its schema first when given
    Pos pos{};
};

// A CREATE DATABASE option (docs/msqld-databases-design.md, D3), gram.y's
// createdb_opt_item: `name` lower-cased ("connection_limit" for CONNECTION
// LIMIT); its value's kind: 's' a string, 'n' a number, 'w' a word, 'd'
// DEFAULT, 'b' TRUE | FALSE ("true", "false"), 0 none.
struct DbOpt {
    std::string name;
    std::string value;
    char kind{};
    Pos pos{};
};

struct ColumnDef {
    std::string name;
    TypeName type;
    bool options_only{};   // P1b: a partition's column options (no type: the parent's)
    bool not_null{};
    std::string nn_name;   // CONSTRAINT name NOT NULL: its name (empty: the default)
    bool primary{};
    bool unique{};
    ExprH default_;
    // SQ3: GENERATED ALWAYS ('a') | BY DEFAULT ('d') AS IDENTITY, its sequence's options.
    char identity{};
    std::vector<SeqOpt> identity_opts;
    // G4: GENERATED ALWAYS AS (expr) STORED ('s') | VIRTUAL ('v', PostgreSQL 18's default).
    ExprH generated;
    char gen_kind{};
};

// G7: a role's option (CREATE / ALTER ROLE's, GRANT role WITH's): its word lower
// case ("superuser", "password", "connection", "valid", "in", "role", "user",
// "admin", "sysid", "inherit", ...; GRANT's "admin", "inherit", "set"), its value
// (a string's, a number's; GRANT's "option", "true", "false" or a word), `null`
// PASSWORD NULL's, the roles of IN ROLE, ROLE, ADMIN.
// G7b: a privilege of GRANT and REVOKE: its word ("select", ...; "all"), its columns.
struct PrivSpec {
    std::string word;
    std::vector<std::string> cols;
    Pos pos{};
};

struct RoleOpt {
    std::string word;
    std::string value;
    bool null{};
    std::vector<std::string> roles;
    Pos pos{};
};

// DECLARE's options (docs/sql-session-messages-design.md, S3).
struct CursorDef {
    bool binary{};
    bool hold{};          // WITH HOLD
    int8_t scroll{};      // 1 SCROLL, -1 NO SCROLL, 0 neither
};

// FETCH's or MOVE's direction: `dir` one of next, prior, first, last, absolute,
// relative, forward, backward; `count` its count (forward's and backward's,
// absolute's and relative's position); `all` FORWARD ALL / BACKWARD ALL.
struct FetchDef {
    std::string dir{"forward"};
    int64_t count{1};
    bool all{};
    bool move{};
};

// A CHECK constraint: its name (empty: chosen by the table, PostgreSQL's).
// CREATE TABLE's LIKE source (F79): its columns go before columns[at].
struct TableLike {
    std::string schema, name;
    size_t at{};
    Pos pos{};                 // the source's name
    uint32_t including{};      // LikeDefaults | LikeConstraints | LikeIndexes | LikeIdentity
    std::string bad_option;    // a word not of PostgreSQL's options
    Pos bad_pos{};             // its position
};

struct CheckDef {
    std::string name;
    ExprH expr;
    bool not_valid{};   // P1c1: a partition's SQL's NOT VALID (PostgreSQL's CREATE TABLE ignores it)
};

// P1b (docs/sql-fts-extensions-design.md): PARTITION BY's key, a column or an
// expression, its COLLATE and operator class as written.
struct PartKeyDef {
    std::string col;          // empty: `expr`
    ExprH expr;
    std::string collation;    // COLLATE's (qualified as written: "schema.name")
    std::string opclass;
    Pos pos{};
};

struct PartSpecDef {
    std::string strategy;     // as written, lowered (range, list, hash; another: 42P17 at bind)
    Pos pos{};
    std::vector<PartKeyDef> keys;
};

// A partition's FOR VALUES: 'l' IN (values), 'r' FROM (lower) TO (upper),
// 'h' WITH (MODULUS m, REMAINDER r), 'd' DEFAULT.
struct PartBoundDef {
    char kind{};
    Pos pos{};
    std::vector<ExprH> values, lower, upper;
    // (name, (value, its position)) as written; the value -2: signed, -3: no
    // integer constant (hash_text[i] its text), the position then the value's.
    std::vector<std::pair<std::string, std::pair<int64_t, Pos>>> hash;
    std::vector<std::string> hash_text;
};

// FK1 (docs/sql-foreign-keys-design.md): a foreign key as written.
struct FkDef {
    std::string name;                     // empty: the default (<table>_<cols>_fkey)
    std::vector<std::string> cols;        // the referencing columns (a column's REFERENCES: it)
    std::string schema, table;            // the referenced table
    std::vector<std::string> parent_cols; // empty: its primary key
    char match{'s'};                      // 's' SIMPLE, 'f' FULL, 'p' PARTIAL
    // PostgreSQL's confdeltype and confupdtype: 'a' NO ACTION, 'r' RESTRICT,
    // 'c' CASCADE, 'n' SET NULL, 'd' SET DEFAULT.
    char on_delete{'a'}, on_update{'a'};
    std::vector<std::string> delete_set_cols;   // ON DELETE SET NULL | SET DEFAULT (cols)
    bool update_set_cols{};                     // ON UPDATE SET ... (cols): refused
    bool deferrable{}, deferred{};
    bool not_deferrable{};                      // NOT DEFERRABLE written
    bool not_valid{};                           // ALTER TABLE ADD ... NOT VALID
    bool not_enforced{};                        // NOT ENFORCED (PostgreSQL 18): never checked
    // ALTER CONSTRAINT: the attributes given (the others kept).
    bool alter_deferrability{}, alter_enforceability{};
    Pos pos{};
};

// A function's argument (docs/sql-functions-design.md): its mode ('i' IN, 'o'
// OUT, 'b' INOUT, 'v' VARIADIC), name (empty: none), type, DEFAULT.
struct FnArgDef {
    char mode{'i'};
    bool mode_given{};         // IN, OUT, INOUT, VARIADIC written
    std::string name;
    TypeName type;
    std::string type_schema;   // a schema-qualified type's (a table's row type)
    ExprH def;
    std::string def_text;      // the DEFAULT as written
    Pos pos{};
    Pos type_pos{};
};

// CREATE FUNCTION | PROCEDURE's definition; ALTER FUNCTION's options.
struct FnDef {
    char kind{'f'};                       // 'f' function, 'p' procedure
    std::vector<FnArgDef> args;
    bool has_returns{};
    bool setof{};
    bool returns_table{};                 // RETURNS TABLE (cols): `table` its columns
    TypeName ret;
    std::string ret_schema;               // a schema-qualified result type's
    std::vector<FnArgDef> table;
    std::string language;                 // lower case; empty: not given
    std::vector<std::string> as;          // AS 'body' | AS 'file', 'symbol'
    Pos body_pos{};                       // the AS string's position
    ExprH return_expr;                    // RETURN expr (an SQL-standard body)
    std::string return_text;
    std::vector<std::shared_ptr<ast::Stmt>> atomic;   // BEGIN ATOMIC ... END
    bool has_atomic{};
    char volatility{};                    // 'i', 's', 'v'; 0: not given
    std::optional<bool> strict, definer, leakproof;
    std::string parallel;                 // "safe", "restricted", "unsafe"; empty: not given
    std::optional<double> cost, rows;
    // SET name = value | FROM CURRENT (value "\x01current"); RESET name | ALL (value nullopt)
    std::vector<std::pair<std::string, std::optional<std::string>>> set;
    bool window{};
    std::string support;
    std::string atomic_text;              // BEGIN ATOMIC's statements as written
    Pos return_pos{}, atomic_pos{};       // RETURN's expression's, BEGIN ATOMIC's statements' start
    std::set<std::string> seen;           // the options' kinds given (lowering's)
    std::map<std::string, Pos> opt_pos;   // each option kind's first place (its errors')
    Pos ret_pos{};                        // RETURNS' type's
    bool redundant{};                     // an option given twice (42601 conflicting or redundant options)
    Pos redundant_pos{};
    Pos pos{};
};

struct TriggerDef {
    std::string name;
    char timing{'b'};                     // 'b' BEFORE, 'a' AFTER, 'i' INSTEAD OF
    uint8_t events{};                     // TrigInsert | ...
    std::vector<std::string> update_cols; // UPDATE OF
    bool row{};                           // FOR EACH ROW (else STATEMENT)
    ExprH when;                           // WHEN (cond)
    std::string when_text;                // its text as written
    std::string fn_schema, fn_name;       // EXECUTE FUNCTION's
    std::vector<std::string> args;        // its arguments as strings
    bool constraint{};                    // CONSTRAINT TRIGGER (refused)
    bool referencing{};                   // REFERENCING (refused)
    struct Ref {
        bool old{};                       // OLD (else NEW)
        bool table{};                     // TABLE (else ROW)
        std::string name;
    };
    std::vector<Ref> refs;                // REFERENCING's items
    bool from{};                          // FROM table (refused)
    bool attrs{};                         // DEFERRABLE etc. given
    Pos pos{}, when_pos{}, referencing_pos{};
};

// G16: CREATE / ALTER POLICY's parts (as written; an ALTER's absent ones unchanged).
struct PolicyDef {
    std::string name;
    std::optional<bool> permissive;       // AS PERMISSIVE | RESTRICTIVE
    char cmd{'*'};                        // FOR: '*' ALL, 'r' SELECT, 'a' INSERT, 'w' UPDATE, 'd' DELETE (pg_policy's polcmd)
    std::optional<std::vector<std::string>> roles;   // TO's (role_spec's form)
    ExprH using_, check;                  // USING (...), WITH CHECK (...)
    std::string using_text, check_text;   // their texts as written
    Pos using_pos{}, check_pos{}, as_pos{};
    std::string as_word;                  // AS's word as written
};

// A function named by DROP or ALTER: its name, and its arguments' types when given.
struct FnRef {
    std::string schema, name;
    bool has_args{};
    std::vector<FnArgDef> args;
    Pos pos{};
};


// ---- M4 B6e3b: the values of a query's parts the readers return (WindowRef::def,
// ExprRef::json, RangeRef::jtable, RangeRef::col_defs), the writer's input's parts too.

struct OrderItem {
    ExprH expr;
    bool desc{};
    int nulls{};   // 0 default, 1 first, 2 last
};

// A window frame's bound: UNBOUNDED PRECEDING, n PRECEDING, CURRENT ROW, n
// FOLLOWING, UNBOUNDED FOLLOWING.

struct FrameBound {
    BoundKind kind{BoundKind::current};
    ExprH n;
    uint32_t pos{};   // H-R6: the bound's (gram.y's frame_bound location, its errors')
};

// OVER (PARTITION BY ... ORDER BY ... frame).
struct WindowDef {
    std::vector<ExprH> partition;
    std::vector<OrderItem> order;
    FrameMode mode{FrameMode::none};
    FrameBound start{BoundKind::unbounded_preceding, nullptr};
    FrameBound end{BoundKind::current, nullptr};
    // G8: EXCLUDE: 0 NO OTHERS, 'c' CURRENT ROW, 'g' GROUP, 't' TIES.
    char exclude{};
    bool between{};   // H-R6: BETWEEN start AND end (gram.y's checks differ)
    // G8: a named window's: OVER (ref ...) copies it, OVER ref (bare) is it.
    std::string ref;
    bool bare{};
    Pos pos{};   // PostgreSQL's location: OVER's '(', a bare name's, a WINDOW entry's name
};

struct JsonFormat {
    bool json{};
    std::string encoding;   // lower case; empty: none
    Pos pos{};
    Pos enc_pos{};          // the encoding's name's
};

// A SQL/JSON constructor's or IS JSON's clauses (EK::json_ctor, EK::is_json).
struct JsonClause {
    std::string form;
    std::vector<JsonFormat> formats;    // a format per argument (Expr::args; a key's none)
    JsonFormat format;                  // JSON()'s, JSON_SERIALIZE's, JSON_ARRAY(query)'s
    int8_t absent{-1};                  // -1 not given, 0 NULL ON NULL, 1 ABSENT ON NULL
    int8_t unique{-1};                  // -1 not given, 0 WITHOUT, 1 WITH UNIQUE [KEYS]
    bool returning{};
    TypeName ret;
    Pos ret_pos{};
    JsonFormat ret_format;
    // J4.2, json_exists, json_value, json_query: args[0] the context item, args[1] the
    // path, then PASSING's values (`names` theirs), then the behaviors' DEFAULTs.
    std::vector<std::string> names;
    int8_t wrapper{-1};   // -1 not given, 0 WITHOUT, 1 WITH [UNCONDITIONAL], 2 WITH CONDITIONAL
    int8_t quotes{-1};    // -1 not given, 0 KEEP, 1 OMIT
    struct Behavior {
        std::string kind;   // empty: not given; error, null, true, false, unknown, empty_array, empty_object, default
        int def = -1;       // DEFAULT's expression: its index in Expr::args
        Pos pos{};
    };
    Behavior on_empty, on_error;
    // JSON_TABLE's column (J4.3): its name, for the messages; args[0] and PASSING's
    // values none (the row's item, the table's).
    std::string column;
};

// JSON_TABLE (J4.3): its columns, a tree by NESTED PATH.
struct JsonTableCol {
    enum class K: uint8_t { ordinality, value, exists, nested } kind{};
    std::string name;    // the column's; NESTED's: its path's name (empty: none)
    Pos pos{};           // the name's
    // value, exists: JSON_VALUE (FORMAT JSON's, a wrapper's or quotes' JSON_QUERY),
    // JSON_EXISTS of the row's item (args[0] none) by the column's path. B2c4c2: a
    // writer's input (its holes no L2 operand; L2Writer::json_table_cols writes it), its
    // operands L2 nodes.
    std::shared_ptr<const ast::Expr> fn;
    // B2c4d: the call as L2 reads it (an L2 range's: its holes null operands); fn none.
    ExprH call;
    std::string path;    // NESTED's
    Pos path_pos{};
    std::vector<JsonTableCol> cols;   // NESTED's
};

struct JsonTable {
    ExprH context;
    JsonFormat format;
    ExprH path;                 // a string literal (gram.y checks it)
    std::string path_name;
    Pos name_pos{};
    std::vector<std::string> names;    // PASSING's
    std::vector<ExprH> passing;
    std::vector<JsonFormat> formats;   // PASSING's
    JsonClause::Behavior on_error;
    std::vector<JsonTableCol> cols;
};

// PB1 (docs/sql-pgboss-design.md): a column definition list's column, AS t (c type, ...).
struct RangeColDef {
    std::string name;
    TypeName type;
};

}   // namespace memoria::sql
