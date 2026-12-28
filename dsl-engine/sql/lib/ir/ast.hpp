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

// M4 B6e3b (docs/sql-binder-writ-design.md): the SQL AST, the writer's input (L2Writer,
// l2_write.hpp): the parse's nodes (docs/sql-engine-design.md, 6 and 6.1: close to
// PostgreSQL's parse tree in shape) and the makers' (a statement or a query copied or
// rewritten, then written). Nothing reads it but the writer: the readers
// (memoria/sql/query_ref.hpp, dml_ref.hpp, stmt_ref.hpp) read L2. The bridges below make
// the AST of what a reader reads, for a maker.

#pragma once

#include <memoria/sql/stmt_ref.hpp>   // the readers (the bridges read them)

namespace memoria::sql::ast {

struct Query;
struct TableRef;
using ExprP = std::shared_ptr<Expr>;   // a maker's node; the AST holds it as an ExprH (M4 B2c1)
// M4 B3e: a query and a FROM item held are immutable (a maker makes a new tree: copy and
// share); a maker's own, while it makes it, is a QueryM, a TableRefM.
using QueryP = std::shared_ptr<const Query>;
using TableRefP = std::shared_ptr<const TableRef>;
using QueryM = std::shared_ptr<Query>;
using TableRefM = std::shared_ptr<TableRef>;

struct Expr {
    EK kind{};
    Pos pos{};
    Pos op_pos{};          // a cast's own place (its ::, CAST's), PostgreSQL's errors' of the cast (G3c)
    Lit lit{};
    std::string text;      // literal's text (a string without quotes), the column's name
    std::string qual;      // a column's qualifier
    std::string op;        // an operator or a function's name, lower case
    std::vector<ExprH> args;
    ExprH else_;
    QueryP query;
    TypeName type;
    int param{};
    bool distinct{};
    bool star{};
    bool negated{};
    bool symmetric{};
    bool spec{};   // B2c4c2: an assignment's subscript (subscript_spec's): args {lo[, hi]}, no base
    bool parens{};       // written in parentheses: (a[i])[j] is two subscripts, not a[i][j] (G12)
    // A call written in SQL's own syntax: EXTRACT(f FROM x), SUBSTRING(s FROM a FOR b),
    // POSITION(a IN s), OVERLAY(...), TRIM(...), x AT TIME ZONE z, COLLATION FOR (x)
    // (M3 Q7: printed so, as ruleutils' COERCE_SQL_SYNTAX).
    bool sql_syntax{};
    std::shared_ptr<WindowDef> over;   // a window function's
    ExprH filter;      // an aggregate's FILTER (WHERE ...)
    std::shared_ptr<JsonClause> json;  // EK::json_ctor's, EK::is_json's
    std::vector<OrderItem> agg_order;  // an aggregate's ORDER BY
    bool within_group{};               // G18: agg_order written as WITHIN GROUP (ORDER BY ...)
    // A call's arguments' names (name => x), "" a positional one; empty when none
    // is named. `variadic`: the index of the VARIADIC argument, -1 none.
    std::vector<std::string> arg_names;
    std::vector<Pos> arg_name_pos;   // where each named argument's name is
    int variadic = -1;
    uint64_t fn_rid{};   // S9: a stored call's user function by its RID (0: by its name)
    uint64_t of{};       // S10: a stored field's type by its RID (0: none)
    // S6c (docs/sql-stored-expressions-design.md): a stored expression's root: its text as
    // written (its errors placed in it, when it still binds to what the expression does).
    std::shared_ptr<const std::string> src;
};

struct SelectItem {
    ExprH expr;           // null for a star
    std::string alias;
    bool star{};
    std::string star_qual;   // a relation's name or alias; schema.table for a qualified one
    Pos pos{};               // a star's (its errors')
};

// A Datalog program in FROM (docs/sql-datalog-views-design.md, V-a), as L2's ProgramRange.
struct Program {
    struct Input {
        QueryP query;        // a .table's
        std::string words;   // a byte a column: - nothing said of NULL, v a value, n left out
    };
    std::string text;
    std::vector<Input> inputs;
    std::vector<std::string> cols;   // the output's
    std::string kinds;               // a letter a column: datalog_letter
    Pos text_at{};
    uint8_t quote{};
};

struct TableRef {
    using K = RangeKind;   // B6e3b: kinds.hpp's
    K kind{};
    Pos pos{};
    Pos name_end{};      // the end of the (qualified) name in the statement's text
    std::string schema;  // the name's schema (empty: by the search path)
    std::string name;
    std::string alias;
    std::vector<std::string> col_aliases;
    QueryP query;
    JoinKind join{};
    TableRefP left, right;
    ExprH on;
    std::vector<std::string> using_cols;
    bool natural{};
    bool lateral{};   // a LATERAL subquery: it sees the FROM's items before it
    std::vector<ExprH> args;   // a function's (name): LATERAL as PostgreSQL's
    std::vector<std::string> arg_names;   // as Expr's
    std::vector<Pos> arg_name_pos;
    int variadic = -1;
    uint64_t fn_rid{};
    bool ordinality{};   // a function's WITH ORDINALITY: a bigint column "ordinality" after its own
    bool only{};         // P1b: FROM ONLY name (a partitioned table's: no rows)
    std::shared_ptr<JsonTable> jtable;   // JSON_TABLE's (kind function, name json_table)
    std::shared_ptr<const Program> program;   // V-a: kind program's
    // PB1 (docs/sql-pgboss-design.md): a column definition list, AS t (c type, ...)
    // (a function returning record); `col_defs_pos` its first column's place.
    using ColDef = RangeColDef;   // B6e3b: defs.hpp's
    std::vector<ColDef> col_defs;
    bool has_col_defs{};
    Pos col_defs_pos{};
};

struct Cte {
    std::string name;
    std::vector<std::string> cols;
    QueryP query;
    // G6 (docs/sql-pg-gaps-design.md): a data-modifying statement's (INSERT,
    // UPDATE, DELETE; `query` none): its RETURNING's rows.
    std::shared_ptr<struct Draft> dml;   // (B6b: a draft, the writer's input)
    Pos pos{};
    // M4 B2c4c: a nested one read from L2 (an error, the binder's): its statement not held.
    bool modifies{};
};

// S9c (docs/sql-stored-queries-design.md, Q13): a column assigned: its attnum and name; the
// value (an INSERT's: none, its source's); an INSERT's t(c.f.g), t(a[i]).
struct Assign {
    int32_t attnum{};
    std::string name;
    ExprH value;
    std::vector<std::string> fields;
    std::vector<ExprH> subs;
};
struct ModifyWhen {
    char match{};
    ExprH cond;
    char action{};
    std::vector<Assign> sets;
    char overriding{};
};
// What a query that writes does (lib/ir/l3.logos's Modify).
struct Modify {
    char command{};
    std::vector<Assign> sets;
    char overriding{};
    QueryP source;
    char conflict{};
    std::vector<ExprH> keys;
    ExprH keys_cond;
    std::string constraint;
    std::vector<Assign> conflict_sets;
    ExprH conflict_cond;
    std::vector<ModifyWhen> whens;
};

// S20 (docs/sql-stored-expressions-design.md): a locking clause as written (l3.logos's RowLock).
struct RowLock {
    struct Name {
        std::string schema, name;
        Pos pos{};
        bool operator==(const Name&) const = default;
    };
    uint8_t strength{};
    uint8_t wait{};
    std::vector<Name> of;   // none: every range
    bool operator==(const RowLock&) const = default;
};

struct Query {
    // A select block, or VALUES, or a set operation of two queries.
    SetOp op{SetOp::none};
    bool all{};
    QueryP left, right;

    bool is_values{};
    std::vector<std::vector<ExprH>> values;

    bool distinct{};
    std::vector<ExprH> distinct_on;
    std::vector<SelectItem> items;
    std::vector<TableRefP> from;
    ExprH where;
    std::vector<ExprH> group;
    // ROLLUP, CUBE, GROUPING SETS (V6): the sets of `group`'s indexes, their
    // concatenations already crossed; empty: a plain GROUP BY.
    std::vector<std::vector<int>> grouping_sets;
    ExprH having;
    // G8: WINDOW name AS (...), in order.
    std::vector<std::pair<std::string, std::shared_ptr<WindowDef>>> windows;

    std::vector<OrderItem> order;
    ExprH limit, offset;
    bool with_ties{};   // FETCH FIRST ... WITH TIES: the rows tied with the last given too (X-R4)
    std::vector<Cte> with;
    bool recursive{};
    std::vector<RowLock> locks;   // FOR UPDATE | SHARE ...
    bool is_return{};   // BEGIN ATOMIC's RETURN expr
    std::shared_ptr<Modify> modify;   // S9c: a query that writes
    Pos pos{};
};

// G6: a MERGE's WHEN clause. `match`: 'm' MATCHED, 's' NOT MATCHED BY SOURCE,
// 't' NOT MATCHED [BY TARGET]; `action`: 'u' UPDATE SET sets, 'd' DELETE,
// 'i' INSERT [(cols)] [OVERRIDING] VALUES (values) | DEFAULT VALUES (values
// empty, default_values), 'n' DO NOTHING.
struct MergeWhen {
    char match{};
    ExprH cond;
    char action{};
    std::vector<std::pair<std::string, ExprH>> sets;
    std::vector<Pos> set_pos;
    std::vector<std::string> cols;
    std::vector<Pos> col_pos;
    std::vector<ExprH> values;
    bool default_values{};
    char overriding{};
    Pos pos{};
};

// INSERT's ON CONFLICT: the arbiter (columns, a constraint's name, or none:
// every unique key), DO NOTHING or DO UPDATE SET ... WHERE (docs 6.6).
struct OnConflict {
    std::vector<std::string> cols;
    // H-R7: gram.y's index_params: a key's expression (its `cols` entry
    // empty), the inference's WHERE (a partial index's predicate).
    std::vector<ExprH> exprs;
    ExprH index_where;
    std::string constraint;
    bool update{};
    std::vector<std::pair<std::string, ExprH>> sets;
    ExprH where;
};

// M4 B6b (docs/sql-binder-writ-design.md): a statement as the parse fills it, its families'
// fields (the writers' input); its seal makes the statement (statement.hpp's Stmt), the fields in
// its item. Nothing past the seal names a draft.
struct Draft: Stmt {
    // A statement's statements (B6d: the item's at its seal, statements_of() and inner_of()
    // read them): G2's ALTER TABLE actions after its first, each a statement of its own (the
    // action's text in the table's SQL; empty: `text`), ALTER TYPE's, CREATE SCHEMA's
    // elements; a function's BEGIN ATOMIC statements (B5e2); PREPARE's, COPY's, ALTER ROLE /
    // DATABASE ... SET's, ALTER DEFAULT PRIVILEGES' statement.
    std::vector<std::shared_ptr<Stmt>> more;
    std::vector<std::shared_ptr<Stmt>> atomic;
    std::shared_ptr<Stmt> inner;
    // select, create view, insert's source, create table ... as, explain's, declare's (B3d2:
    // an AST or an L2 query; B6c: the item's, statement_query() reads it)
    QueryH query;
    std::string schema;            // name's schema (empty: by the search path)
    std::string name;              // table, index or view
    std::string table_schema;      // create index's table's schema
    std::string table;             // create index's table
    std::vector<std::string> names;   // drop's; create table ... as: the columns' names
    std::vector<std::string> schemas; // the schemas of drop's and truncate's names
    std::vector<std::string> values;  // SET's; BEGIN's and SET TRANSACTION's modes (transaction_isolation=read committed);
                                      // EXPLAIN's options (name=value)
    bool if_exists{};
    bool if_not_exists{};
    bool cascade{};                // DROP ... CASCADE
    bool or_replace{};             // CREATE OR REPLACE VIEW
    bool temp{};                   // CREATE TEMP TABLE | VIEW
    bool unlogged{};               // H-R8: CREATE UNLOGGED TABLE
    Pos name_pos{};                // CREATE TABLE | VIEW's name
    char on_commit{};              // CREATE TEMP TABLE ... ON COMMIT: 'p' PRESERVE ROWS, 'd' DELETE ROWS, 'x' DROP
    // P1b: CREATE TABLE's PARTITION BY; PARTITION OF parent FOR VALUES (ATTACH's bound too).
    std::shared_ptr<PartSpecDef> part_spec;
    std::string part_parent_schema, part_parent;
    Pos part_parent_pos{};
    std::shared_ptr<PartBoundDef> part_bound;
    // P1d (E3): ALTER TABLE ... ATTACH | DETACH PARTITION's partition (alter_op
    // "attach" | "detach"); DETACH's CONCURRENTLY | FINALIZE ("concurrently",
    // "finalize"; empty: none).
    std::string part_child_schema, part_child, part_detach;
    bool local{};                  // SET LOCAL
    std::vector<FkDef> fkeys;      // CREATE TABLE's, ALTER TABLE ADD's foreign keys (FK1)
    std::shared_ptr<FnDef> fn;     // CREATE FUNCTION's, ALTER FUNCTION's options, DO's
    std::vector<FnRef> fn_refs;    // DROP FUNCTION's, ALTER FUNCTION's
    std::shared_ptr<TriggerDef> trig;   // CREATE TRIGGER's (F5)
    std::shared_ptr<PolicyDef> policy;  // G16: CREATE / ALTER POLICY's
    bool merge_action{};                // G16: a MERGE's UPDATE or DELETE (run_merge's): its rows' policies are errors
    // H-R1: a MERGE's INSERT: its query's last `merge_pass` columns are the
    // source's, not inserted, its RETURNING's (qualified `merge_pass_qual`).
    size_t merge_pass{};
    std::string merge_pass_qual, merge_pass_schema;   // (the schema: of a source not aliased)
    ExprH call;                    // CALL's
    std::string object_kind;       // rename's: "table", "view", "index"
    std::string target;            // rename's new name
    std::string alter_op;          // ALTER TABLE's: "add", "drop", "rename"
    std::string column;            // ALTER TABLE's column (DROP, RENAME)
    bool column_if{};              // ADD COLUMN IF NOT EXISTS, DROP COLUMN IF EXISTS
    bool unique{};
    std::vector<ColumnDef> columns;
    std::vector<std::vector<std::string>> unique_keys;   // primary key first when `has_pk`
    std::vector<std::string> key_names;                  // of unique_keys (empty: the default)
    // PB4: their INCLUDE columns, parallel to unique_keys (shorter, or an empty
    // entry: none); CREATE INDEX's in `index_include`.
    std::vector<std::vector<std::string>> key_includes;
    std::vector<std::string> index_include;
    // P1c2b: the keys a CREATE TABLE's dropped as another's of the same columns
    // (a partition's SQL, all named, keeps them: ALTER TABLE ADD made each).
    std::vector<std::pair<std::string, std::vector<std::string>>> dup_keys;
    std::vector<std::vector<std::string>> dup_key_includes;   // PB4: theirs, parallel
    std::vector<CheckDef> checks;
    std::vector<TableLike> likes;        // CREATE TABLE's LIKE sources
    bool has_pk{};
    bool multiple_pk{};
    Pos multiple_pk_pos{};   // H-R4: the second PRIMARY KEY's
    std::vector<std::string> cols;       // insert's columns, index's columns, view's columns
    std::vector<std::string> opclasses;  // index's columns' operator classes (empty: the default)
    // R2: their parameters, by column (gist_trgm_ops(siglen = 32)); none: none given.
    std::vector<std::vector<std::pair<std::string, std::string>>> opclass_params;
    // G10: an index's key expressions (null: the column of `cols`, then empty),
    // its keys' options (PostgreSQL's indoption: 1 DESC, 2 NULLS FIRST), its
    // predicate in `where`; CREATE INDEX's and CREATE TABLE's WITH (name, value
    // as written; no value: empty), names lowercased, `toast.` kept.
    std::vector<ExprH> index_exprs;
    std::vector<int16_t> index_options;
    std::vector<Pos> index_pos;          // each key's place (an expression's errors')
    // N-R4: each key's ordering written (1: ASC or DESC, 2: NULLS FIRST or LAST),
    // refused by a method that orders none (gin, gist).
    std::vector<uint8_t> index_order_written;
    // PB4: CREATE INDEX's INCLUDE elements' places and what they hold beside a
    // column (ComputeIndexAttrs' errors, raised as it raises them): 0 none, 1 an
    // expression, 2 a collation, 3 an operator class, 4 ASC / DESC, 5 NULLS.
    std::vector<Pos> index_include_pos;
    std::vector<uint8_t> index_include_bad;
    bool nulls_not_distinct{};           // H-R7: CREATE UNIQUE INDEX ... NULLS NOT DISTINCT
    std::vector<Pos> option_pos;         // G15: CREATE COLLATION's options' places
    // FTS3: a TEXT SEARCH definition's values' kinds, parallel to reloptions: 's' a
    // string, 'n' a name (`schema.name` when qualified: 'q'), 'i' an integer, 'f' a
    // number, 'k' a keyword, 0 none (`(accept)`: the option without a value).
    std::vector<char> option_kinds;
    std::vector<std::pair<std::string, std::string>> reloptions;
    Pos reloptions_pos{};
    uint32_t query_at{};       // H-R5: CREATE VIEW's query's offset in its text
    uint32_t query_end{};      // P1a: and its end (WITH CHECK OPTION after it)
    // G11: CREATE MATERIALIZED VIEW (a create_table with `query`), REFRESH
    // MATERIALIZED VIEW (refresh_matview: schema, name): WITH NO DATA,
    // CONCURRENTLY.
    bool matview{};
    bool no_data{};
    bool concurrently{};   // (P1c2a: CREATE INDEX's, DROP INDEX's too)
    // G12: INSERT's t(a[i], ...): each column's subscripts (EK::subscript of
    // {lo[, hi]}, star a slice's), parallel to `cols`; empty: none anywhere.
    std::vector<std::vector<ExprH>> col_subs;
    std::vector<std::vector<std::string>> col_fields;   // H-R3: INSERT's t(c.f.g): a column's field path
    std::vector<Pos> col_pos;                           // H-R3: INSERT's columns' positions
    // G13: EXPLAIN EXECUTE name(args), CREATE TABLE ... AS EXECUTE name(args): the
    // prepared statement's name (its arguments in `args`).
    std::string exec_name;
    std::vector<std::pair<std::string, ExprH>> sets;
    std::vector<Pos> set_pos;            // UPDATE's SET items' names' positions
    std::string alter_text;
    std::string constraint_text;   // ADD CONSTRAINT's constraint as written (G2)
    std::string using_index;       // S17: ADD CONSTRAINT .. USING INDEX's (no columns in unique_keys then)
    Pos constraint_pos{};          // and its place
    bool of_view{};                // S18: ALTER VIEW .. RENAME COLUMN
    bool not_valid{};              // ADD CONSTRAINT ... NOT VALID (a CHECK's, G2)
    ExprH using_expr;              // ALTER COLUMN TYPE's USING (G2)
    Pos type_pos{};                // ALTER COLUMN TYPE's, CREATE DOMAIN's type's position (G2, G3b)
    Pos column_pos{};              // N-R6: ALTER COLUMN TYPE's column's position
    std::vector<TableRefP> from;         // UPDATE's FROM, DELETE's USING (G1)
    std::string alias;
    ExprH where;
    std::shared_ptr<OnConflict> on_conflict;
    std::vector<SelectItem> returning;   // INSERT's, UPDATE's, DELETE's
    CursorDef cursor;                    // DECLARE's
    FetchDef fetch;                      // FETCH's, MOVE's
    std::vector<TypeName> types;         // PREPARE's parameters' types
    std::vector<ExprH> args;             // EXECUTE's parameters
    std::vector<DbOpt> db_opts;   // CREATE DATABASE's
    std::vector<SeqOpt> seq;      // CREATE | ALTER SEQUENCE's options; ALTER COLUMN's identity options (SET, RESTART)
    ExprH default_;               // ALTER COLUMN c SET DEFAULT's (alter_op "default"; none: DROP DEFAULT)
    bool restart_identity{};      // TRUNCATE ... RESTART IDENTITY
    // P1b: UPDATE ONLY, DELETE FROM ONLY; TRUNCATE's ONLY names (by `names`);
    // P1c2a: CREATE INDEX ... ON ONLY.
    bool only{};
    std::vector<uint8_t> only_names;
    // SQ3: ALTER COLUMN's identity (alter_op "identity_add" | "identity_set" | "identity_drop"):
    // ADD's and SET GENERATED's kind ('a', 'd'; none: not set); INSERT's OVERRIDING
    // SYSTEM ('s') | USER ('u') VALUE.
    char identity{};
    char overriding{};
    // G6: WITH before an INSERT, UPDATE, DELETE, MERGE; a MERGE's WHEN clauses.
    std::vector<Cte> with;
    bool with_recursive{};
    std::vector<MergeWhen> merge_whens;
    std::vector<RoleOpt> role_opts;      // G7
    std::vector<PrivSpec> privs;         // G7b: GRANT's, REVOKE's
    bool grant_option{};
};
using DraftP = std::shared_ptr<Draft>;

}   // namespace memoria::sql::ast

namespace memoria::sql {

// e's node as an ast::Expr by value, its operands the handles they are (an L2 item's read
// by its ExprRef: B2c3a's copies, ExprBuilder's with_* and copy), `doc` keeping an L2
// node's operands (none: another keeps them, the binder's statement). B3d1: an L2 node's
// query, OVER and ORDER BY made AST (query_ref.hpp's query_ast), their expressions the
// handles they are.
inline ast::Expr node_value(ExprRef r, const std::shared_ptr<const void>& doc = nullptr);
inline ast::Expr node_value_plain(ExprRef r, const std::shared_ptr<const void>& doc)
{
    ast::Expr e;
    e.kind = r.kind();
    e.pos = r.pos();
    e.op_pos = r.op_pos();
    e.lit = r.lit();
    e.text = r.text();
    e.qual = r.qual();
    e.op = r.op();
    for (ExprRef a: r.args()) e.args.push_back(operand_of(a, doc));
    e.else_ = operand_of(r.else_(), doc);
    e.type = r.type();
    e.param = r.param();
    e.distinct = r.distinct();
    e.star = r.star();
    e.negated = r.negated();
    e.symmetric = r.symmetric();
    e.spec = r.spec();
    e.parens = r.parens();
    e.sql_syntax = r.sql_syntax();
    e.filter = operand_of(r.filter(), doc);
    e.within_group = r.within_group();
    e.arg_names = r.arg_names();
    e.arg_name_pos = r.arg_name_pos();
    e.variadic = r.variadic();
    e.fn_rid = r.fn_rid();
    e.of = r.of();
    return e;
}

// ---- M4 B3d1: the AST of what a QueryRef reads (an L2 item's: for the makers, the
// bridges), as node_value is of an expression: its parts made AST, its expressions the
// handles they are (an L2 node's ExprH::l2 over `doc`; none: borrowed, another keeps the
// document). An AST query's is itself, owning nothing.
inline ast::QueryP query_ast(QueryRef q, const std::shared_ptr<const void>& doc = nullptr);
// dml_ref.hpp's: a WITH query's (its data-modifying statement's too).
inline ast::Cte cte_value(CteRef c, const std::shared_ptr<const void>& doc);


inline std::vector<OrderItem> sorts_ast(Sorts xs, const std::shared_ptr<const void>& doc)
{
    std::vector<OrderItem> r;
    r.reserve(xs.size());
    for (const SortRef o: xs) r.push_back(OrderItem{operand_of(o.expr(), doc), o.desc(), o.nulls()});
    return r;
}

inline ast::TableRefP range_ast(RangeRef t, const std::shared_ptr<const void>& doc)
{
    if (!t) return nullptr;
    auto r = std::make_shared<ast::TableRef>();
    r->kind = t.kind();
    r->pos = t.pos();
    r->name_end = t.name_end();
    r->schema = t.schema();
    r->name = t.name();
    r->alias = t.alias();
    r->col_aliases = t.col_aliases().strings();
    if (t.query()) r->query = query_ast(t.query(), doc);
    r->join = t.join();
    r->left = range_ast(t.left(), doc);
    r->right = range_ast(t.right(), doc);
    r->on = operand_of(t.on(), doc);
    r->using_cols = t.using_cols().strings();
    r->natural = t.natural();
    r->lateral = t.lateral();
    r->args = exprs_ast(t.args(), doc);
    r->arg_names = t.arg_names().strings();
    r->arg_name_pos = t.arg_name_pos();
    r->variadic = t.variadic();
    r->fn_rid = t.fn_rid();
    r->ordinality = t.ordinality();
    r->only = t.only();
    r->jtable = t.jtable(doc);
    r->col_defs = t.col_defs();
    r->has_col_defs = t.has_col_defs();
    r->col_defs_pos = t.col_defs_pos();
    return r;
}

inline std::vector<ast::Assign> assigns_ast(Assigns xs, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::Assign> r;
    for (const AssignRef a: xs) r.push_back({a.attnum(), std::string(a.name()), operand_of(a.value(), doc), a.fields().strings(), exprs_ast(a.subs(), doc)});
    return r;
}

inline std::shared_ptr<ast::Modify> modify_ast(ModifyRef m, const std::shared_ptr<const void>& doc)
{
    if (!m) return nullptr;
    auto r = std::make_shared<ast::Modify>();
    r->command = m.command();
    r->sets = assigns_ast(m.sets(), doc);
    r->overriding = m.overriding();
    r->source = query_ast(m.source(), doc);
    r->conflict = m.conflict();
    r->keys = exprs_ast(m.keys(), doc);
    r->keys_cond = operand_of(m.keys_cond(), doc);
    r->constraint = m.constraint();
    r->conflict_sets = assigns_ast(m.conflict_sets(), doc);
    r->conflict_cond = operand_of(m.conflict_cond(), doc);
    for (const ModifyWhenRef w: m.whens()) r->whens.push_back({w.match(), operand_of(w.cond(), doc), w.action(), assigns_ast(w.sets(), doc), w.overriding()});
    return r;
}

inline ast::QueryP query_ast(QueryRef q, const std::shared_ptr<const void>& doc)
{
    if (!q) return nullptr;
    auto r = std::make_shared<ast::Query>();
    r->op = q.op();
    r->all = q.all();
    r->left = query_ast(q.left(), doc);
    r->right = query_ast(q.right(), doc);
    r->is_values = q.is_values();
    for (const Exprs row: q.values()) r->values.push_back(exprs_ast(row, doc));
    r->distinct = q.distinct();
    r->distinct_on = exprs_ast(q.distinct_on(), doc);
    for (const ItemRef it: q.items()) r->items.push_back(ast::SelectItem{operand_of(it.expr(), doc), it.alias(), it.star(), it.star_qual(), it.pos()});
    for (const RangeRef t: q.from()) r->from.push_back(range_ast(t, doc));
    r->where = operand_of(q.where(), doc);
    r->group = exprs_ast(q.group(), doc);
    r->grouping_sets = q.grouping_sets();
    r->having = operand_of(q.having(), doc);
    for (const WindowRef w: q.windows()) r->windows.emplace_back(std::string(w.name()), std::make_shared<WindowDef>(w.def(doc)));
    r->order = sorts_ast(q.order(), doc);
    r->limit = operand_of(q.limit(), doc);
    r->offset = operand_of(q.offset(), doc);
    r->with_ties = q.with_ties();
    for (const CteRef c: q.with()) r->with.push_back(cte_value(c, doc));   // B4d: a data-modifying one's statement too
    r->recursive = q.recursive();
    for (const RowLockRef l: q.locks()) {
        auto& x = r->locks.emplace_back(l.strength(), l.wait());
        for (const LockNameRef n: l.of()) x.of.emplace_back(std::string(n.schema()), std::string(n.name()), n.pos());
    }
    r->is_return = q.is_return();
    r->modify = modify_ast(q.modify(), doc);
    r->pos = q.pos();
    return r;
}

inline ast::Expr node_value(ExprRef r, const std::shared_ptr<const void>& doc)
{
    ast::Expr e = node_value_plain(r, doc);
    if (const QueryRef q = r.query()) e.query = query_ast(q, doc);
    if (const WindowRef w = r.over()) e.over = std::make_shared<WindowDef>(w.def(doc));
    e.agg_order = sorts_ast(r.agg_order(), doc);
    e.json = r.json();
    return e;
}

// ---- M4 B4c: the writer's input a DML statement's reading makes (the makers': a
// statement copied or rewritten), as query_ast is of a query: its parts made AST, its
// expressions the handles they are (an L2 node's over `doc`; none: borrowed, the statement
// keeps its document); an AST statement's queries, ranges and WITH statements aliased,
// owning nothing.
inline std::shared_ptr<ast::Draft> dml_value(DmlRef s, const std::shared_ptr<const void>& doc = nullptr);

inline ast::SelectItem item_value(ItemRef it, const std::shared_ptr<const void>& doc = nullptr)
{
    return ast::SelectItem{operand_of(it.expr(), doc), it.alias(), it.star(), it.star_qual(), it.pos()};
}

inline std::shared_ptr<ast::OnConflict> conflict_value(ConflictRef c, const std::shared_ptr<const void>& doc = nullptr)
{
    if (!c) return nullptr;
    auto r = std::make_shared<ast::OnConflict>();
    r->cols = c.cols().strings();
    r->exprs = exprs_ast(c.exprs(), doc);
    r->index_where = c.index_where();
    r->constraint = c.constraint();
    r->update = c.update();
    r->sets = sets_value(c.sets(), doc);
    r->where = c.where();
    return r;
}

inline ast::MergeWhen when_value(WhenRef w, const std::shared_ptr<const void>& doc = nullptr)
{
    ast::MergeWhen r;
    r.match = w.match();
    r.cond = w.cond();
    r.action = w.action();
    r.sets = sets_value(w.sets(), doc);
    r.set_pos = positions_value(w.set_pos());
    r.cols = w.cols().strings();
    r.col_pos = positions_value(w.col_pos());
    r.values = exprs_ast(w.values(), doc);
    r.default_values = w.default_values();
    r.overriding = w.overriding();
    r.pos = w.pos();
    return r;
}

inline ast::Cte cte_value(CteRef c, const std::shared_ptr<const void>& doc = nullptr)
{
    ast::Cte r;
    r.name = c.name();
    r.cols = c.cols().strings();
    if (c.query()) r.query = query_ast(c.query(), doc);
    if (const DmlRef d = c.stmt()) r.dml = dml_value(d, doc);
    r.modifies = c.modifies() && !r.dml;
    r.pos = c.pos();
    return r;
}

inline std::shared_ptr<ast::Draft> dml_value(DmlRef s, const std::shared_ptr<const void>& doc)
{
    auto r = std::make_shared<ast::Draft>();
    r->kind = s.kind();
    r->pos = s.pos();
    r->schema = s.schema();
    r->name = s.name();
    r->name_pos = s.name_pos();
    r->alias = s.alias();
    r->only = s.only();
    r->cols = s.cols().strings();
    r->col_pos = positions_value(s.col_pos());
    for (const NameRefs f: s.col_fields()) r->col_fields.push_back(f.strings());
    for (const Exprs sub: s.col_subs()) r->col_subs.push_back(exprs_ast(sub, doc));
    if (s.query()) r->query = QueryH::l2(doc, s.query());   // B6e3: a draft's query is L2's
    r->overriding = s.overriding();
    r->sets = sets_value(s.sets(), doc);
    r->set_pos = positions_value(s.set_pos());
    for (const RangeRef t: s.from()) r->from.push_back(range_ast(t, doc));
    r->where = s.where();
    r->on_conflict = conflict_value(s.on_conflict(), doc);
    for (const ItemRef it: s.returning()) r->returning.push_back(item_value(it, doc));
    for (const WhenRef w: s.merge_whens()) r->merge_whens.push_back(when_value(w, doc));
    for (const CteRef c: s.with()) r->with.push_back(cte_value(c, doc));
    r->with_recursive = s.with_recursive();
    r->merge_action = s.merge_action();
    r->merge_pass = s.merge_pass();
    r->merge_pass_qual = s.merge_pass_qual();
    r->merge_pass_schema = s.merge_pass_schema();
    return r;
}

// B5g3: an ALTER TABLE action with its fields read from its item, the item dropped: for the
// code that changes an action (a constraint's name chosen); L2Writer's seal_alter writes
// it again. Its expressions keep the item's document.
inline ast::Draft alter_unsealed(const Stmt& s)
{
    const AlterRef a(s);
    ast::Draft r;
    static_cast<Stmt&>(r) = s;
    r.item = {};
    r.name = a.name();
    r.schema = a.schema();
    r.if_exists = a.if_exists();
    r.only = a.only();
    r.matview = a.matview();
    r.alter_op = a.alter_op();
    r.alter_text = a.alter_text();
    r.part_child_schema = a.part_child_schema();
    r.part_child = a.part_child();
    r.part_bound = a.part_bound();
    r.part_detach = a.part_detach();
    r.column_if = a.column_if();
    r.columns = a.columns();
    r.unique_keys = a.unique_keys();
    r.key_names = a.key_names();
    r.key_includes = a.key_includes();
    r.checks = a.checks();
    r.has_pk = a.has_pk();
    r.fkeys = a.fkeys();
    r.constraint_text = a.constraint_text();
    r.using_index = a.using_index();
    r.constraint_pos = a.constraint_pos();
    r.of_view = a.of_view();
    r.not_valid = a.not_valid();
    r.column = a.column();
    r.cascade = a.cascade();
    r.target = a.target();
    r.reloptions = a.reloptions();
    r.reloptions_pos = a.reloptions_pos();
    r.column_pos = a.column_pos();
    r.type_pos = a.type_pos();
    r.using_expr = a.using_expr();
    r.default_ = a.default_();
    r.identity = a.identity();
    r.seq = a.seq();
    return r;
}

}   // namespace memoria::sql
