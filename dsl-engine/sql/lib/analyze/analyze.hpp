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

// Analysis (sql-analyze): the binder, and what binds expressions until the
// catalog keeps them resolved (M3): the catalog relations' texts, partition
// trees, a table from its DDL, sequences' definitions.

#pragma once

#include "../catalog/session_calls.hpp"
#include "../core/vocab.hpp"
#include "bound.hpp"
#include "expr_builder.hpp"
#include "../ir/ast.hpp"   // B6e3b: the AST, the writer's input (memoria/sql/ast.hpp with it)
#include <memoria/sql/query_ref.hpp>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <unordered_map>
#include <memoria/ee/ir.hpp>
#include <memoria/sql/datalog_names.hpp>

namespace memoria::sql {

// The relations as the catalog numbers them (pg_class.oid, regclass:
// docs/sql-pg-compat-design.md, P4): tables, views, indexes (a unique key's
// too) and the attached relations, PostgreSQL's OIDs for its system ones.
struct RelationRef {
    uint64_t oid{};
    uint64_t schema{};
    std::string name;
    char kind{};        // r, v, i, S
};

class Storage;
struct TargetView;
struct ViewLevel;

}   // namespace memoria::sql

namespace memoria::sql {

// The description a canonical CREATE COLLATION gives (not checked: the
// catalog's).
CollationDesc collation_of_stmt(NamedRef s);   // CREATE COLLATION's (M4 B5b)

// SS6d (docs/session-store-design.md 7.3.4): rows by number (0, 1, ...) in a
// heap table of the session's results store, whose writer is never
// committed; dropped with this object. Used on the thread that made it.
class RowTable {
public:
    virtual ~RowTable() = default;
    // `n` rows appended after the others, row_at(i) giving the i-th's bytes.
    virtual Expected<void> append(size_t n, const std::function<std::span<const uint8_t> (size_t)>& row_at) = 0;
    // The bytes of row `i` into `out`.
    virtual Expected<void> read(uint64_t i, std::string& out) = 0;
    // Rows [from, from + n) in order, each's bytes to `fn` (valid during the call):
    // one walk, where read() descends the tree for each.
    virtual Expected<void> scan(uint64_t from, uint64_t n, const std::function<void (std::span<const uint8_t>)>& fn) = 0;
    virtual uint64_t size() const noexcept = 0;
};

inline constexpr uint64_t InformationSchemaOid = 5;

// A table's columns numbered 1.. when they are not (a table made here).
inline void number_columns(Table& t) noexcept
{
    if (t.natts > 0) return;
    for (size_t i = 0; i < t.cols.size(); i++) t.cols[i].attnum = int16_t(i + 1);
    t.natts = int16_t(t.cols.size());
}

// The column of an attnum; -1: none (dropped).
inline int column_at(const Table& t, int16_t attnum) noexcept
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (attnum_of(t, i) == attnum) return int(i);
    }
    return -1;
}

// FK1: a foreign key's columns of the table (`parent`: the parent's).
inline std::vector<int> fk_columns(const Table& t, const ForeignKey& fk, bool parent = false)
{
    std::vector<int> r;
    for (int16_t a: parent ? fk.parent_cols : fk.cols) r.push_back(column_at(t, a));
    return r;
}

// G10: a derived index's key of a row of its table (lib/session/table_def.cpp): false when
// the row has no entry (its predicate not true).
// FTS4: a derived index's first key expression's key (set_key's, bound over
// the table's columns: $i its i-th) and type.
Expected<std::pair<std::string, SqlType>> index_key_expr(StoreAccess& st, const Table& t, const Index& ix);

// G10: an expression's text as pg_get_expr's (catalog_relations.cpp).
std::string expr_sql_text(ExprRef e);
// The same with every name whole, `public` too: text that is parsed again, under any search
// path (S8 of docs/sql-stored-expressions-design.md).
std::string expr_text(ExprRef e);

Expected<std::shared_ptr<UserType>> user_type_of(const Stmt& create, const TypeScope* scope);

// `scope`: the types an ADD / ALTER ATTRIBUTE names (H-R3); `skipped`: DROP
// ATTRIBUTE IF EXISTS's missing names.
Expected<void> apply_alter_type(UserType& u, const Stmt& s, const TypeScope* scope = nullptr,
                                std::vector<std::string>* skipped = nullptr);

// G7b2: a privilege a statement needs: of a relation ('r' a table or view,
// 's' a sequence), a function ('f'), a schema ('n'), the database ('d');
// `privs` all of them, as the current user or (`as`) a view's owner. A
// relation's SELECT: of the columns read (`read`, by their index; none read:
// any column's), INSERT's and UPDATE's of the columns written (attnums).
struct PermNeed {
    uint64_t rid{};
    char kind{'r'};
    std::string what;
    std::string name;
    uint32_t privs{};
    std::shared_ptr<std::vector<uint8_t>> read;
    std::shared_ptr<const Table> table;
    std::vector<int16_t> inserted;
    std::vector<int16_t> updated;
    std::optional<uint64_t> as;
    uint32_t pos{};   // a schema's USAGE: the name's position (its error's)
};

// A column's default nextval('<name>'::regclass) of a sequence (`shown`: its
// name, qualified when not in public).
ExprH nextval_default(std::string_view shown);

// smallserial, serial, bigserial (serial2, serial4, serial8): the column's
// integer type; none for another name.
std::optional<TypeId> serial_type(std::string_view name) noexcept;

// CREATE SEQUENCE's or ALTER SEQUENCE's options applied to `base` (CREATE's:
// the defaults), PostgreSQL's init_params: their checks (22023, 42601) and its
// defaults by the type and the increment's sign. ALTER's RESTART: `restart`
// set to its value (the start's when none is given), checked against the new
// bounds; `current`: the state's last_value, checked when the bounds change
// (PostgreSQL's "RESTART value (n) cannot be less than MINVALUE (m)").
Expected<Sequence> sequence_of(std::span<const SeqOpt> opts, const Sequence* base,
                               std::optional<int64_t> current, std::optional<int64_t>* restart);

// The definition's CREATE SEQUENCE in `schema`, every option written: the
// catalog object's SQL.
std::string sequence_sql(const Sequence& s, std::string_view schema);

// Its options after AS, every one written (an identity's LIKE copy, SQ3).
std::string sequence_options(const Sequence& s);

// An option as written again (an identity column's in an expanded LIKE, SQ3).
std::string seq_opt_text(const SeqOpt& o);

// A sequence's type's name as PostgreSQL's pg_sequences shows it (smallint, ...).
std::string_view sequence_type_name(TypeId t) noexcept;

// pg_get_triggerdef's text of a trigger of table `t` (the names now).
std::string trigger_def(const StoreAccess& st, const Table& t, const Trigger& tr, bool pretty = false);

bool function_may_write(const StoreAccess& st, const Function& f, int depth = 0);
// A function of Reeve's that is no actor's: the layer above knows (reeve/writes.cpp), and is given here; none: it may.
extern bool (*reeve_may_write)(const StoreAccess& st, const Function& f, int depth);
// Whether a query's text has a word of a statement that writes, or calls what may.
bool text_may_write(const StoreAccess& st, std::string_view text, int depth = 0);

bool function_names_branches(const StoreAccess& st, const Function& f, int depth = 0);

bool calls_writing_function(const StoreAccess& st, std::string_view text, int depth = 0);

// A CALL's or a DO's text: whether what it runs may end its transaction, a task of Reeve always.
bool ends_transactions(const StoreAccess& st, std::string_view text, int depth = 0);

// The names a text calls (schema, name; lower case, strings skipped).
std::vector<std::pair<std::string, std::string>> called_names(std::string_view text);
// What core/signatures.hpp's in_step() says, as the error.
Expected<void> allowed_in_step(std::string_view name);

// G15: an expression's collation's strength (PostgreSQL's CollateStrength;
// BExpr::coll_how). 0: as its type says (implicit when collatable, else none).
enum CollHow: uint8_t { CollFromType = 0, CollImplicit = 1, CollConflict = 2, CollExplicit = 3, CollClash = 4 };

// SQL's aggregates, and Datalog's (5.5): count and sum of nothing are 0; min,
// max and mean of nothing are NULL (a failure).
// H-R3: the arguments of `e` over its own row: a domain check's checks
// (args[1..]) read the checked value as their column 0, not the query's
// slots, so a walker over the query's columns stops before them.
template <class N> size_t row_args(const N& e) noexcept
{
    return e.get_kind() == BK::call && e.get_fn() == Fn::domain_check && !e.get_args().empty() ? 1 : e.get_args().size();
}

   // _strict: NULL values skipped; _unique: keys

// SQL's aggregates by name (count(*) is count's).
std::optional<AggFn> sql_agg_of(std::string_view name);

// G17: a user function's signature as regprocedure has it, its input
// arguments' type OIDs (IN, INOUT, VARIADIC; a procedure's OUT not, as
// PostgreSQL 19's); a domain's own OID.
std::vector<uint32_t> fn_signature_oids(StoreAccess& st, const Function& f);

// An expression's leftmost position (PostgreSQL's exprLocation of an operator's).
Pos leftmost_pos(ExprRef x);

// a AND b, boolean (G16: a predicate before another).
SExpr bool_and(SExpr a, SExpr b);

// P1a (docs/sql-fts-extensions-design.md 7): an automatically updatable
// view, PostgreSQL's view_query_is_auto_updatable, one level of it: the view
// reads one relation (a table or such a view), its columns some of the
// relation's.
struct ViewLevel {
    const View* view{};
    std::string ref;          // its FROM item's name in the view: its alias, or the relation's name
    std::string ref_schema;   // not aliased: the relation's schema's name (schema.rel.col)
    std::string key;          // the relation's
    std::vector<std::string> cols;   // the view's columns
    std::vector<int> src;            // each one's column of the relation, -1 none
    std::vector<const char*> why;    // and why not (PostgreSQL's DETAIL)
};

// A DML statement's target view down to its table.
struct TargetView {
    std::vector<ViewLevel> levels;          // the statement's view first
    std::shared_ptr<const Table> table;     // the base table (instead: the view under it as a table)
    bool instead{};                         // a view under it with INSTEAD OF triggers of the event writes
    std::shared_ptr<const Table> shape;     // the statement's view as a table (its columns' names, types)
    std::vector<int> base;                  // a view column's column of the table, -1 none
    char cmd{};                             // 'i' INSERT, 'u' UPDATE, 'd' DELETE (errors' words)
    // The view columns `cols` written (INSERT's, UPDATE SET's): their table
    // columns; a column of no table's column PostgreSQL's 0A000 at the first
    // level that has one.
    Expected<std::vector<int>> written(const std::vector<int>& cols) const;
};

// F5: a view as a table of its columns; none for no view of the key.
Expected<std::shared_ptr<Table>> view_table(StoreAccess& st, std::string_view key);

// Why the view is not automatically updatable (PostgreSQL's DETAIL), for a
// statement that writes columns (`check_cols`) or not; none: it is.
const char* view_not_updatable(StoreAccess& st, const View& v, bool check_cols);

// P1a: PostgreSQL's relation_is_updatable: the events (8 INSERT, 4 UPDATE,
// 16 DELETE) the relation of `key` takes (with its INSTEAD OF triggers';
// `cols` its columns asked, 0-based; none: any).
int relation_updatable_events(StoreAccess& st, std::string_view key, bool include_triggers, const std::vector<int>* cols);

// P1a: `key` a view's: its target down to its table for `cmd` ('i', 'u',
// 'd'); PostgreSQL's 55000 when it is not automatically updatable.
Expected<std::shared_ptr<TargetView>> target_view_of(StoreAccess& st, std::string_view key, char cmd);

// E4: a partition's columns put in its order (`t.col_order`'s attnums first,
// the rest after in the order they have), its unique keys' positions moved;
// `t.col_order` cleared when the order is the one it had.
void apply_col_order(Table& t);

// E4: `t`'s columns put in the order `old`'s have (by name, a column renamed
// by attnum), `t.col_order` set.
void keep_col_order(Table& t, const Table& old);

// The tree of the partitioned table or partition `oid` belongs to (its
// root's); none when it is neither.
Expected<std::shared_ptr<const PartTree>> partition_tree(StoreAccess& st, uint64_t oid);

// PostgreSQL's text of a bound (pg_get_expr(relpartbound)): FOR VALUES ... | DEFAULT.
std::string partition_bound_text(const PartChild& c, const PartNode& parent);

// The partitions under the partitioned relation `oid` (all levels; none: none).
std::vector<uint64_t> partition_subtree(const PartTree& tree, uint64_t oid);

// get_const_expr's text of a bound's value (its type not shown): 1, 'a', MINVALUE.
std::string partition_value_text(const PartDatum& d, const SqlType& type);

// pg_get_partkeydef's: LIST (a), RANGE (a, (b + 1)), ...
std::string partition_key_text(const PartNode& node);

// pg_get_partition_constraintdef's text of a partition's constraint (its
// ancestors' and its own); none: none.
std::optional<std::string> partition_constraint_text(StoreAccess& st, const PartTree& tree, uint64_t oid);

// pg_partition_ancestors (which 0: regclass rows) and pg_partition_tree (1:
// partition_tree_columns' rows) of a relation's OID.
std::vector<RecordField> partition_tree_columns();

// M3 Q1 (docs/sql-stored-queries-design.md, Q-D1): what the binder resolved, by the
// AST node it resolved, while Binder::resolutions is set (a stored definition bound: none
// on a statement's path). The L3 writer reads it with the AST (Q2); M4's binder,
// writing L3 itself, deletes it.
// Levels and ranges are the AST's nodes, not counts: the L3 writer, walking the AST,
// counts them in its own levels (a FROM function's arguments are of their query's
// level, a FROM subquery's level is under its query's, as PostgreSQL has them).
struct Resolution {
    enum class K: uint8_t {
        column,     // a range's column: level, range, col (-1 its whole row, -2 tableoid)
        param,      // a function body's parameter: col its number (0-based); rid a composite's field's (1-based; 0 none)
        output,     // ORDER BY's, GROUP BY's name of an output column: level, col its ordinal
        relation,   // a table, view, materialized view or sequence: rid
        system,     // a catalog relation (pg_class, ...): by its name
        cte,        // a WITH query: range its body (the ast::Query of its Cte)
        function,   // a call of a name a user function has: rid (0: the built-in of the name)
    };
    K kind{};
    int col{-1};
    uint64_t rid{};
    const void* level{};   // the ast::Query whose scope resolved it
    const void* range{};   // a column's FROM item (ast::TableRef; a join's: its USING column col)
    int32_t shape{-1};     // S10: a parameter's field's: its composite's shape (SqlType::mod)
};
// S20 (docs/sql-stored-expressions-design.md): a range that FOR UPDATE | SHARE locks: the
// strongest of the clauses that name it (RowLock's numbers).
struct LockedRange {
    const void* range{};
    uint8_t strength{}, wait{};
};

struct Resolutions {
    std::unordered_map<const void*, Resolution> nodes;
    std::unordered_map<const void*, std::vector<Resolution>> stars;   // a select list's `*`: its columns
    // Q2: a query's output names (by its ast::Query), a FROM item's columns' names as its
    // level sees them (by its ast::TableRef): the writer has the AST, not the plan.
    std::unordered_map<const void*, std::vector<std::string>> outputs;
    std::unordered_map<const void*, std::vector<std::string>> columns;
    // S19: a join's USING or NATURAL columns (by its ast::TableRef), each side's.
    struct Merged {
        std::string name;
        Resolution left, right;
    };
    std::unordered_map<const void*, std::vector<Merged>> merged;
    // S20: a query's (by its ast::Query) locked ranges, by their ast::TableRefs.
    std::unordered_map<const void*, std::vector<LockedRange>> locked;
    // Q7: an expression's type as the binder gave it (by its ast::Expr), and the type it
    // was coerced to where it is an argument (an implicit cast's; a literal's type then).
    // S10: the type of the column an assignment sets a field of, by the assignment. S11: the
    // type whose fields the columns of a function in FROM are, by the FROM item.
    std::unordered_map<const void*, SqlType> types;
    std::unordered_map<const void*, SqlType> coerced;
    // QC1: a program without declarations (by its ast::TableRef): the query of it with what it lacked.
    std::unordered_map<const void*, QueryH> programs;
    // The program of a range: as it is, or completed.
    RangeRef program(RangeRef t) const
    {
        const auto it = programs.find(t.id());
        return it == programs.end() ? t : (*it->second).from()[0];
    }
};

// S9c (docs/sql-stored-queries-design.md, Q13): an INSERT, UPDATE, DELETE or MERGE as a
// query with a command (QueryRef::modify), its target's columns by their numbers; a query
// whose data-modifying WITH queries are such queries.
Expected<QueryH> modify_query(StoreAccess& st, DmlRef s);
Expected<QueryH> modifying_with(StoreAccess& st, QueryRef q);
// What a stored body keeps of a statement: a SELECT's query, a writing one's (above); none:
// a statement of another kind.
Expected<QueryH> stored_query(StoreAccess& st, const Stmt& s);

// Whether a query is `DATALOG <string>` (V-a).
bool is_program(QueryRef q);

class Binder {
public:
    Binder(StoreAccess& st, TextPool& pool, std::vector<SqlType>& params): st_(st), pool_(pool), params_(params) {}
    // P1a: the DML statement's target a view: its columns the expressions over
    // the table's row its levels make (bind_over_table, bind_returning, ...).
    std::shared_ptr<const TargetView> target_view;
    StoreAccess& storage() noexcept { return st_; }
    // Each level's WHERE over the table's row, the statement's view's first.
    Expected<std::vector<SExpr>> target_view_quals();
    // The table's columns its levels read (their select lists', WHEREs').
    // P1a: the columns each level's definition reads of its relation (the
    // innermost's, the table's, last): PostgreSQL's selectedCols of the level.
    Expected<std::vector<std::shared_ptr<std::vector<uint8_t>>>> target_view_reads();
    // P1a: one level of `v` into `out`; why it is not automatically updatable (none: it is).
    const char* view_level(const View& v, bool check_cols, ViewLevel& out);
    // R1: pg_trgm's functions and operators while the extension is on.
    std::optional<std::pair<Fn, int>> trgm_function(std::string_view name) const;
    std::optional<Fn> trgm_operator(std::string_view op) const;
    // N-R1: pg_trgm's schema is on the search path (its objects found unqualified).
    bool trgm_on_path(uint64_t schema) const;
    void empty_tsquery_notice(const Value& v, std::string_view text, uint32_t pos);   // N-R2

    // What is bound is L4: a handle of the binder's document, alive while the binder is. Who
    // runs it compiles it (`compile`, below).
    Expected<RExpr> bind_query(QueryRef q);
    // QC1: a program of a machine's with the tables that it names (complete_program).
    Expected<std::expected<CompleteProgram, DatalogError>> whole_program(std::string_view source, const DatalogLibrary* library, bool sides, std::string_view view = {});
    // The slot `i` of a row, a value of `t`: for what is made over a row of a caller's.
    SExpr row_slot(int i, const SqlType& t);
    SExpr value_of(const Value& v, const SqlType& t);
    // The document its handles are of (null: nothing bound).
    BindDoc* document() const noexcept { return doc_.get(); }

    // M3 Q1 (docs/sql-stored-queries-design.md, Q-D1): what the binder resolved, while
    // `resolutions` is set (Resolutions, above).
    using Resolution = sql::Resolution;
    using Resolutions = sql::Resolutions;
    Resolutions* resolutions{};
    // Tests (the record's law, Q-L0): every query bound by bind_query is checked against
    // its record: each name of it the binder resolved is in it (XX000 if not).
    static inline std::atomic<bool> check_resolutions{false};
    // Tests: each record checked, with its query (one thread's statements).
    static inline std::function<void(QueryRef, const Resolutions&, const Catalog&)> resolutions_seen;
    // Tests (Q2's law, Q-L1): each such query also written as its L3 tree, read back and
    // bound by another binder to the same plan (XX000 if not). One the tree does not
    // hold (0A000) is given to `round_trip_skipped`; the others counted.
    // Q2b's law (Q-L3): the tree read back is printed (query_sql), parsed, bound and
    // written again: the same tree.
    static inline std::function<void(std::string_view)> round_trip_skipped;
    static inline std::atomic<size_t> round_trips{0};
    Expected<void> query_round_trip(QueryRef q, const Resolutions& rec, const RExpr& r);
    // Tests (M5's law L3 since S4, docs/sql-l4-design.md): the L4 of each query bind_query
    // binds verifies, and a copy of it lowers to the same plan, field by field: the plan is
    // the document's and its environment's alone (XX000 "M5 L3: ..." if not).
    static inline std::atomic<bool> check_l4{false};
    static inline std::atomic<size_t> l4_checked{0};
    // Each such plan given to it (one thread's statements).
    static inline std::function<void(const struct Plan&)> plan_seen;
    Expected<RExpr> bind_query_checked(QueryRef q);
    // H-R7: the relations and functions bound from here checked as `role`'s
    // (REFRESH MATERIALIZED VIEW's query: its owner's, as a view's).
    void bind_as(uint64_t role) { perm_as_.push_back(role); }
    // An expression over no tables (a DEFAULT, VALUES of an INSERT).
    // G12: INSERT's t(a[i]...): `v` assigned at the subscripts to a NULL of `type` (array_set).
    Expected<SExpr> bind_array_assignment(SqlType type, SExpr v, Exprs subs, const std::string& col,
                                          SExpr base = nullptr);
    Expected<SExpr> bind_scalar(ExprRef e, const char* what = "VALUES");
    // G7b2 (docs/sql-pg-gaps-design.md, R4): the privileges the statement
    // needs, as the binder finds its relations and functions; a DML
    // statement's target's columns its expressions read (null: none kept).
    std::vector<PermNeed> perms;
    // A Datalog program stays one node, its text and its tables, and is not made a query (program_query.hpp): for who has rules of it,
    // and in the tests of the law that both give the same.
    bool programs_whole{};
    static inline std::atomic<bool> programs_by_engine{std::getenv("MEMORIA_SQL_PROGRAMS") && std::string_view(std::getenv("MEMORIA_SQL_PROGRAMS")) == "engine"};
    // QC3a: recursive programs too. Off until a question from outside goes into a recursion (QC3b).
    static inline std::atomic<bool> recursion_by_query{std::getenv("MEMORIA_SQL_PROGRAMS") && std::string_view(std::getenv("MEMORIA_SQL_PROGRAMS")) == "query"};
    // X1: the first temporary function the statement calls (a view calling one
    // is temporary: PostgreSQL's isQueryUsingTempRelation by its dependencies).
    const Function* temp_function{};
    // G11: an unpopulated materialized view read is refused (off: a
    // statement that does not run its query, CREATE ... WITH NO DATA).
    bool check_populated{true};
    // G16: tables read without their row security (a definition's binding: CREATE VIEW's).
    bool rls_off{};
    std::string defines;        // QC1: the view that the query is made for: a program's relation of its name is the output
    bool collect_relations{};   // G16: `perms` lists the relations read without roles too
    std::shared_ptr<std::vector<uint8_t>> target_read;
    void need_relation(uint64_t rid, char kind, std::string_view what, std::string_view name, std::shared_ptr<const Table> t,
                       std::shared_ptr<std::vector<uint8_t>> read);
    void need_function(const Function& f);
    // changes_of(relation, start): `listens` that there is one. Who runs the statement as it is, to its client, says that it may be there.
    bool may_listen{}, listens{};
    Expected<RExpr> changes_of(RangeRef t, const std::vector<SExpr>& args);
    // `reeve_state`'s: whoever may read the module's view of the state.
    Expected<void> need_state(const SExpr& name);
    void need_schema(uint64_t schema, uint32_t pos);
    // H-R5: a reg type's literal name's schema (its USAGE, at the literal).
    void need_literal_schema(const SExpr& lit);
    // An expression over one table's row (UPDATE's SET and WHERE, DELETE's WHERE).
    // `used`: marked with the columns e reads.
    // `clause`: its name in errors (aggregates "are not allowed in WHERE").
    Expected<SExpr> bind_over_table(ExprRef e, const Table& t, const std::string& alias,
                                    std::shared_ptr<std::vector<uint8_t>> used = nullptr, const char* clause = "WHERE");
    // An expression over the table's row followed by a row of its columns named
    // `alias2` (ON CONFLICT's `excluded`, docs 6.6).
    // N-R5: over the table's own columns, not a target view's names.
    Expected<SExpr> bind_over_base(ExprRef e, const Table& t, const std::string& alias,
                                   std::shared_ptr<std::vector<uint8_t>> used = nullptr, const char* clause = "WHERE");
    Expected<SExpr> bind_over_tables(ExprRef e, const Table& t, const std::string& alias, const std::string& alias2);
    // A RETURNING list over the table's row: its expressions, names, types.
    struct Returning {
        std::vector<SExpr> exprs;
        std::vector<std::string> names;
        std::vector<SqlType> types;
    };
    Expected<Returning> bind_returning(Items items, const Table& t, const std::string& alias);
    // G1: an UPDATE's FROM, a DELETE's USING, F: the join of the target and F under WHERE bound, `j` the query of it (its
    // FROM's first item the target, which F's own items do not see). What bind_set and bind_returning bind after it reads
    // the columns of F's items too, their slots after the target's.
    Expected<void> join_target(QueryRef j);
    // Its conditions that read the target alone, their values the same whenever they are computed (none: null), and
    // the target's columns that all of them read.
    SExpr target_conditions();
    const std::vector<uint8_t>& target_where_read() const;
    // Its rows: the target's columns `key`, then the slots of F's that were read (`slots`, in order). `width`: a whole row's.
    RExpr target_join_rows(std::span<const int> key, std::vector<int>& slots, int& width);
    // A value of UPDATE's SET.
    Expected<SExpr> bind_set(ExprRef e, const Table& t, const std::string& alias);
    // H-R1: a second relation RETURNING reads after the target's columns (a
    // MERGE's INSERT: the source's).
    struct ExtraRel {
        std::string alias;
        std::string schema;   // a relation's not aliased (Rel::schema)
        std::vector<std::string> cols;
        std::vector<SqlType> types;
    };
    std::optional<ExtraRel> returning_extra;
    // A table's CHECK constraints over its row: (name, boolean expression).
    using Checks = std::vector<std::pair<std::string, SExpr>>;
    Expected<Checks> bind_checks(const Table& t);
    // S14: of these only what makes the rows' values of the columns `cols`: their generated
    // values and their domains' constraints.
    Expected<Checks> bind_computed(const Table& t, const std::vector<size_t>& cols);
    // One of t's CHECK constraints' expression, as bind_checks binds it.
    Expected<SExpr> bind_table_check(const Table& t, ExprRef e);
    // S6 (docs/sql-stored-expressions-design.md, D7): each node bound here, the position
    // of the AST node it is made from (placed_in_source's).
    std::unordered_map<const void*, uint32_t>* origin_pos{};
    // G16 (docs/sql-pg-gaps-design.md): row security. The predicate of the
    // table's rows a command reads ('r' SELECT, 'w' UPDATE, 'd' DELETE; their
    // policies ANDed); null: the table has no row security. The new rows'
    // checks of `cmd` ('a', 'w'; `select`: the SELECT policies' USING too), named
    // "\x03" and the policy's name, or none: the permissive ones'.
    Expected<SExpr> rls_filter(const Table& t, std::string_view cmds, const std::string& alias);
    Expected<Checks> rls_checks(const Table& t, char cmd, bool select, char using_mark = 0);
    // (using_mark: an existing row's checks, the policies' USING, named
    // "\x03" mark ...: '\x04' ON CONFLICT DO UPDATE's, "new row ... (USING
    // expression)"; '\x05' MERGE's, "target row ... (USING expression)".)
    // A policy's expression over the table's row: boolean (CREATE / ALTER POLICY's check).
    Expected<SExpr> bind_policy_expr(ExprRef e, const Table& t);
    // G3b: a check's expression over the table's row, boolean (a domain's).
    Expected<SExpr> bind_check_over(ExprRef e, const Table& t);
    // G4: a generated column's expression over the table's row, its value of
    // the column's type; `validate`: PostgreSQL's checks of it (no subquery,
    // no generated column, immutable).
    Expected<SExpr> bind_generated(const Table& t, size_t col, bool validate);
    // G10: an index's key expression (`predicate`: its WHERE, boolean) over
    // the table's row; `validate`: PostgreSQL's checks of it (no subquery,
    // immutable).
    // `at`: the place of its errors (PostgreSQL's: the key's; a predicate's none).
    Expected<SExpr> bind_index_part(ExprRef e, const Table& t, bool predicate, bool validate, Pos at = {});
    // G3b: a value of a domain's base type, the domain's constraints checked
    // (Fn::domain_check; its base domains' too).
    // `mode` (H-R3): 0 the value; 1 an array's elements, the array the result;
    // 2 an array's elements, true the result (a column's check).
    Expected<SExpr> domain_checked(SExpr v, const UserType& d, int mode = 0);
    // H-R3: a string literal's value of an array of a domain checked now
    // (PostgreSQL's array_in calls domain_in at the parse): its error at `pos`.
    // (A domain's scalar literal is CoerceToDomain's, at the run: no position.)
    // H-R3: INSERT's t(c.f.g): a value of `type` (the column's) with its
    // field path assigned `value`, the rest NULL (`base` NULL).
    Expected<SExpr> bind_field_assignment(SqlType type, SExpr base, NameRefs path, size_t k, SExpr value,
                                          const std::string& col);
    Expected<void> literal_domain_check(const SExpr& v, uint64_t domain, bool elements, Pos pos);
    // The expression converted to a column's type, PostgreSQL's assignment.
    // `is_default`: a column's DEFAULT checked where it is declared: "default
    // expression" in the message, and a typed constant not converted (its value
    // is the insert's business, PostgreSQL's: `smallint default 100000`).
    Expected<SExpr> coerce_assign(SExpr e, SqlType to, const std::string& col, bool is_default = false);
    Expected<SExpr> subscript_int(SExpr i);   // H-R8
    // nextval or setval bound: the statement writes (a sequence's state is
    // the snapshot's; docs/sql-sequences-design.md, W).
    bool writes_sequences{};
    std::vector<std::string> asks_services;   // reeve_service('mail', true): what the services say is asked before the statement begins (SV2)
    // FOR UPDATE | SHARE over a table of the database (not a temporary one):
    // in a transaction block the statement is its first write, the branch's
    // writer taken (docs/msqld-concurrency-design.md, CC4).
    bool locks_rows{};
    std::vector<uint64_t>* used_fns{};   // K-R5: the user functions bound (DROP FUNCTION's dependencies)
    // N-R1: pg_trgm's functions and operators bound, as PostgreSQL describes
    // them ("function similarity(text,text)"; DROP EXTENSION's dependencies).
    std::vector<std::string>* used_exts{};
    // CALL's procedure (docs/sql-functions-design.md): its call, Fn::user.
    Expected<SExpr> bind_call(ExprRef e);
    // A user function of the name is in the catalog (schema-qualified or not).
    bool user_named(std::string_view name) const;
    bool user_before_catalog(std::string_view name) const;   // K-R4
    // The function may write (F-L10): a volatile one whose body has DML,
    // calls nextval or setval, or calls a user function that may.
    bool function_writes(const Function& f, int depth = 0) const;

    struct Scope;
    struct CteDef;

    // G6 (docs/sql-pg-gaps-design.md): a statement's top-level WITH whose
    // data-modifying CTEs run before it: their rows a work table each.
    struct StmtCtes {
        std::vector<CteRef> with;   // B4c: the readings (an L2 statement's, an AST one's, a MERGE's join)
        bool recursive{};
        struct Dml {
            int id{};                        // its work table's (negative); 0: a query's CTE
            std::vector<SqlType> types;      // RETURNING's
            std::vector<std::string> names;
            bool returning{};
        };
        std::vector<Dml> dml;   // by `with`'s index
        // H-R1: the tables the data-modifying CTEs write (keys): the
        // statement's own reads of them see them as they were before the
        // statement (PostgreSQL's one snapshot).
        std::set<std::string> written;
    };
    // H-R1: the statement's reads of the tables its CTEs write: each a work
    // table (its ID) of the rows the plan read before the CTEs ran.
    std::vector<std::pair<int, RExpr>> snapshots;
    // The statement's CTEs before the `visible`-th visible to what is bound
    // after (an INSERT's, UPDATE's, DELETE's own parts; a data-modifying CTE's
    // statement the ones before it).
    void outer_ctes(const StmtCtes& c, size_t visible);
    // The tables whose reads by what is bound from now on are of the rows before the statement too (keys; null: none but
    // outer_ctes'): a statement that writes them row by row or in several parts.
    const std::set<std::string>* read_before{};
    // What is bound is the statement's text, also where its document is another, made of the statement's
    // (UPDATE .. FROM's join, MERGE's parts): its places are those of ClosedTexts.
    bool own_text{};

    // H-R1: a DML statement's target (PostgreSQL's target RTE, in the range
    // table, not visible to its FROM's items): its errors name it.
    void note_target(const std::string& name, const std::string& alias, std::string key);

private:
    BindDocH doc_;   // what its expressions and relations are made in
    const std::set<std::string>* snap_keys_{};
    // H-R1: the relations of the levels being bound (PostgreSQL's range
    // tables up the parse states), for errorMissingRTE's messages: a level's
    // entries removed at its end.
    struct SeenRel {
        std::string ref;    // its alias, else its name
        std::string key;    // a relation's (empty: a subquery's, a function's)
        bool aliased{};
        bool target{};
        int depth{};
    };
    std::vector<SeenRel> seen_;
    // H-R1: a multiple-column SET's sub-SELECT, bound once for its columns.
    std::map<const void*, SExpr> multi_subs_;
    ExprRef multi_sub_{};          // the last one
    int merge_returning_ = 0;      // S9c: a MERGE's RETURNING is bound (modify): merge_action() is allowed
    ExprBuilder made_;   // B2b: the expressions the binder makes
    std::vector<ExprH> stored_;   // S9: the functions' DEFAULTs bound, their documents kept
    int depth_ = 0;
    std::vector<int> from_sub_;   // levels binding a FROM subquery that is not LATERAL
    int lateral_ = 0;             // binding a LATERAL item's body
    Unexpected missing_rte(std::string_view qual, const Scope& s) const;
    Expected<RExpr> query(QueryRef q, Scope* parent, std::vector<SExpr>* corr);
    Expected<RExpr> set_query(QueryRef q, Scope* parent, std::vector<SExpr>* corr);
    Expected<RExpr> modify(QueryRef q, Scope* parent, std::vector<SExpr>* corr);   // S9c (modify.cpp)
    Expected<RExpr> select(QueryRef q, Scope* parent, std::vector<SExpr>* corr);
    // `target`: the first item is an UPDATE's or a DELETE's target, not seen by the others (its scope and conditions kept there).
    struct TargetJoin;
    std::shared_ptr<TargetJoin> target_join_;
    Expected<RExpr> from_clause(QueryRef q, Scope& s, TargetJoin* target = nullptr);
    // The scope of the statement's own expressions: the target, then F's items.
    Expected<void> target_scope(Scope& s, const Table& t, const std::string& alias);
    // SET c[i] = v, SET c.f = v: c, the target's whatever columns F's items have.
    Expected<SExpr> set_base(ExprRef e, Scope& s);
    // `*`, `t.*`, `(x).*`: the columns; false: another item.
    Expected<bool> star_items(ItemRef it, Scope& s, std::vector<SExpr>& items, std::vector<std::string>& names);
    Expected<RExpr> from_item(RangeRef t, Scope& s, std::vector<SExpr>& conjuncts, bool flatten,
                              std::vector<SUnit>* units);
    Expected<RExpr> relation(RangeRef t, Scope& s);
    Expected<RExpr> relation_body(RangeRef t, Scope& s);
    // V-a: a Datalog program, its .tables bound (program.cpp).
    Expected<RExpr> program(RangeRef t);
    // QC1 (docs/query-core-design.md, 2): the program `t`, which names relations of the catalog without a word, with its .tables, its
    // declarations and its output.
    struct Completed {
        QueryH query;
        std::shared_ptr<const CompleteProgram> made;
    };
    Expected<const Completed*> completed(RangeRef t);
    Expected<std::optional<FoundRelation>> catalog_relation(const std::string& schema, const std::string& name);
    std::unordered_map<const void*, Completed> completed_;
    bool never_null(RangeRef rel, std::string_view column) const;
    int view_depth_ = 0;   // binding a view's query: its positions are its own text's
    std::vector<std::string> view_keys_;   // the views being bound, outermost first (a cycle: 42P17)
    std::vector<std::shared_ptr<std::vector<uint8_t>>>* level_used_{};   // P1a: target_view_reads'
    std::vector<uint64_t> perm_as_;   // G7b2: the owners of the views being bound (their relations checked as theirs)
    // H-R5: a security_invoker view's entry: its relations the current user's,
    // whatever view encloses it (PostgreSQL's: as if read directly).
    static constexpr uint64_t AsInvoker = ~uint64_t(0);
    std::optional<uint64_t> perm_as() const
    {
        if (perm_as_.empty() || perm_as_.back() == AsInvoker) return std::nullopt;
        return perm_as_.back();
    }
    // S20: what FOR UPDATE | SHARE locks: the range being bound; the query being bound, whole
    // (a locked view's or subquery's, a side of a locked set operation), the next one bound so;
    // the ranges that the query's own clauses lock.
    struct Locks {
        bool range{}, level{}, next{};
        const std::vector<LockedRange>* ranges{};
    } locks_;
    Expected<void> locked_ranges(QueryRef q, std::vector<LockedRange>& out);
    std::vector<uint64_t> rls_tables_;   // G16: the tables whose policies are being bound (a recursion's 42P17)
    // G16: a policy's parts: its role gate (null: PUBLIC's) and its USING (or WITH CHECK) bound.
    SExpr rls_applies_expr(const Table& t);
    SExpr rls_member_expr(const Policy& pol);
    Expected<SExpr> rls_qual(const Table& t, const Policy& pol, bool check, const std::string& alias);
    Expected<SExpr> policy_boolean(SExpr b);
    // The string literals' positions (each kept, so that its address is not another's).
    std::unordered_map<const void*, std::pair<SExpr, Pos>> literal_pos_;
    // M3 Q7: while a record is kept, each BExpr's node (the BExpr held: its address not
    // reused), for coerce to record the type a node is coerced to.
    std::unordered_map<const void*, std::pair<const void*, SExpr>> rec_src_;
    CteDef* cte_of(RangeRef t) const;
    Expected<RExpr> cte_plan(CteDef& c);
    Expected<void> cte_unread(CteDef& c);
    Expected<RExpr> cte_from_within(CteDef& c, Scope& s);
    Expected<SExpr> resolve(std::string_view qual, std::string_view name, Scope& s, Pos pos);
    Resolution last_res_{};   // resolve's (M3 Q1), while `resolutions` is set
    void resolved(const void* node, const Resolution& r)
    {
        if (resolutions) [[unlikely]] resolutions->nodes[node] = r;
    }
    // The DML target's relation at `offset` in `s`: the table's, or (P1a) the
    // target view's columns over the table's row; `quals` its levels' WHEREs.
    Expected<void> push_target(Scope& s, const Table& t, const std::string& alias, int offset,
                               std::shared_ptr<std::vector<uint8_t>> used, std::vector<SExpr>* quals = nullptr);
    // An expression; its error at its position (S1) unless an inner one gave one.
    Expected<SExpr> expr(ExprRef e, Scope& s);
    Expected<SExpr> expr_body(ExprRef e, Scope& s);
    // A ROW(...)'s x.* items as x's fields, (x).f1, (x).f2, ... (F5: ROW(OLD.*) compared).
    Expected<ExprRef> row_stars(ExprRef row, Scope& s);
    // What an expression of the query around `s` is in `s`: a value of its frame.
    SExpr from_around(const SExpr& e, Scope& s);
    Expected<SExpr> column(ExprRef e, Scope& s);
    // Whether e is the whole row of a FROM item: (t).a is then its column a.
    bool names_row(ExprRef e, const Scope& s) const;
    Expected<SExpr> func(ExprRef e, Scope& s);
    Expected<SExpr> builtin_func(ExprRef e, Scope& s);
    // A user function's call (docs/sql-functions-design.md, F1): PostgreSQL's
    // func_get_detail, simplified; `builtin` the built-in's error when one of
    // the name failed (shown when no user function is of it either).
    Expected<SExpr> user_func(ExprRef e, Scope& s, bool proc_call, Error* builtin = nullptr);
    // A call with named or VARIADIC arguments as one with positional ones (PostgreSQL's
    // parameters' names and defaults); nullopt when it has none.
    Expected<ExprRef> named_args(ExprRef e, Scope& s);
    Expected<SExpr> window(ExprRef e, Scope& s);
    Expected<void> agg_type(SAgg& spec, std::string_view name);
    // An aggregate's (GROUPING's) call bound in the query around, when it is that one's: `read`, what its arguments
    // are, has columns of queries around and none of this one (SQL's rule; PostgreSQL's check_agglevels_and_constraints).
    struct AggArgs;
    // `direct`, an ordered-set aggregate's, are to be of that query too.
    Expected<std::optional<SExpr>> agg_around(ExprRef e, const AggArgs& of, const std::vector<SExpr>& read, const std::vector<SExpr>& direct = {});
    Expected<SExpr> agg_filter(ExprRef e, Scope& s);
    // The number of a LIMIT or an OFFSET: it may read columns of the queries around.
    Expected<SExpr> row_count(ExprRef e, Scope& s, const char* clause);
    // G18: an ordered-set or hypothetical-set aggregate (WITHIN GROUP), or its misuse.
    Expected<SExpr> ordered_set_agg(ExprRef e, Scope& s);
    Expected<SExpr> subquery(ExprRef e, Scope& s);
    // `(a, b) op (SELECT x, y ...)`: e a binary comparison, the row on the left or not.
    Expected<SExpr> row_subquery(ExprRef e, bool row_left, Scope& s);
    Expected<SExpr> binop(std::string_view op, SExpr a, SExpr b);
    // Arrays' operators, constructor, subscripts, quantified comparisons, functions.
    Expected<SExpr> array_binop(std::string_view op, SExpr a, SExpr b);
    Expected<SExpr> range_binop(std::string_view op, SExpr a, SExpr b);   // G14
    // G14: unnest(multirange), range_minus_multi, multirange_minus_multi as
    // unnest of an array: the array's call in args, name "unnest"; false: not one.
    Expected<bool> range_srf(std::string& name, std::vector<SExpr>& args);
    // FTS1: tsvector's and tsquery's operators; nullptr when neither side is one.
    Expected<SExpr> ts_binop(std::string_view op, SExpr a, SExpr b);
    // PB3: bit strings' operators and functions (none: not theirs).
    Expected<SExpr> bit_binop(std::string_view op, SExpr a, SExpr b);
    Expected<SExpr> bit_func(const std::string& name, std::vector<SExpr>& args);
    // Their functions (core/signatures.hpp); nullptr: none of `name`'s fits.
    Expected<SExpr> ts_func(const std::string& name, std::vector<SExpr>& args);
    // FTS2: a text search SRF's (tsearch::Srf) arguments coerced, or 42883.
    Expected<void> ts_srf_args(uint8_t f, std::string_view name, std::vector<SExpr>& args);
    // json's and jsonb's operators (J2); nullptr when `op` is not one of theirs.
    Expected<SExpr> json_binop(std::string_view op, SExpr a, SExpr b);
    Expected<SExpr> json_func(const std::string& name, std::vector<SExpr>& args, bool& found);
    // jsonb_path_*'s arguments (J3.2): (target, path[, vars[, silent]]) coerced, the
    // defaults ('{}', false) added.
    Expected<std::vector<SExpr>> json_path_args(const std::string& name, std::vector<SExpr> args);
    // A value as its JSON text (to_json's), a key as its text (PostgreSQL's: a scalar's).
    Expected<SExpr> json_value_arg(SExpr e);
    Expected<SExpr> json_key_arg(SExpr e);
    // SQL/JSON's constructors and IS JSON (J4.1): parse_expr.c's transformJson*.
    Expected<SExpr> json_ctor(ExprRef e, Scope& s);
    Expected<SExpr> is_json(ExprRef e, Scope& s);
    // JSON_EXISTS, JSON_VALUE, JSON_QUERY (J4.2): transformJsonFuncExpr's.
    // A JSON_TABLE column's (J4.3): its item and PASSING's values bound already.
    struct JsonColumnCtx {
        SExpr item;
        std::vector<SExpr> passing;
    };
    Expected<SExpr> json_func(ExprRef e, Scope& s, const JsonColumnCtx* col = nullptr);
    Expected<SExpr> json_context(ExprRef x, const JsonFormat& f, Scope& s);
    Expected<RExpr> json_table(RangeRef t, Scope& fs);
    // PB1 (docs/sql-pgboss-design.md): a FROM function's column definition
    // list's fields; a function returning record specialized to them.
    Expected<std::vector<RecordField>> col_def_fields(RangeRef t);
    Expected<SqlType> cast_type_named(const TypeName& tn);
    Expected<FunctionP> col_defs_applied(RangeRef t, const FunctionP& f, std::span<const RecordField> defs);
    // transformJsonValueExpr's (isarg false, no target type): a value with FORMAT JSON
    // (`f`) as json; `implicit`: the format the default's (JSON(), JSON_SERIALIZE's).
    Expected<SExpr> json_formatted(SExpr v, const JsonFormat& f, bool implicit, uint32_t pos);
    // coerceJsonFuncExpr: a constructor's JSON as RETURNING's type.
    Expected<SExpr> json_returning(SExpr v, const JsonClause& j);
    Expected<SExpr> array_expr(ExprRef e, Scope& s);
    Expected<SExpr> subscript_one(SExpr a, ExprRef e, Scope& s);
    Expected<bool> subscripts_as_series(std::vector<SExpr>& args);
    Expected<SExpr> array_assignment(SExpr a, SExpr v, std::span<const ExprRef> subs, const std::string& col, Scope& s);
    Expected<SExpr> any_all_rest(ExprRef e, SExpr x, SExpr a, Scope& s);
    Expected<SExpr> array_func(const std::string& name, std::vector<SExpr>& args, bool& found);
    Expected<SExpr> coerce(SExpr e, SqlType to);
    Expected<SExpr> coerce_body(SExpr e, SqlType to);
    // `pos`: where the operand is (its error's position); ~0: none.
    Expected<SExpr> boolean(SExpr e, std::string_view ctx, Pos pos = ~Pos{0});
    // pos: the elements' positions, an error's (Q-R23: PostgreSQL's at the
    // element its common type fails).
    Expected<std::vector<SExpr>> unify(std::vector<SExpr> es, std::string_view ctx, std::span<const uint32_t> pos = {});
    // A subquery's or a CTE's columns of type unknown as text (PostgreSQL's
    // resolveTargetListUnknowns).
    Expected<RExpr> unknowns_as_text(RExpr p);

    StoreAccess& st_;
    TextPool& pool_;
    std::vector<SqlType>& params_;
    int next_cte_{1};
    std::vector<CteDef*> cte_env_;
    std::vector<std::shared_ptr<CteDef>> outer_defs_;   // G6: outer_ctes' (shared: CteDef is lib/analyze/internal.hpp's)
};

// G4, G10: an expression of immutable functions only (PostgreSQL's
// contain_mutable_functions: no now(), random(), nextval(), a stable or
// volatile user function, a cast that reads the session's settings).
bool immutable_expr(const SExpr& e);

// P1b: PostgreSQL's contain_mutable_functions_after_planning: an SQL
// function's call that inline_function inlines is as mutable as its body.
bool immutable_after_planning(StoreAccess& st, const SExpr& e, int depth = 0);

// G5 (F59): PostgreSQL's 42883 of a call no function matches, its DETAIL by
// PostgreSQL's functions of the name (lib/types/pg_builtin_procs.inc).
Unexpected missing_function(std::string_view signature, std::string_view name, size_t nargs);
// Whether PostgreSQL has a built-in function of the name (pg_builtin_procs.inc).
bool pg_builtin_function_named(std::string_view name) noexcept;

// G3b: a domain's check (null: its NOT NULL) as an expression over a column
// (VALUE the column).
ExprH domain_check_over(const ExprH& check, const std::string& col);

// The declared table of a CREATE TABLE.
Expected<std::shared_ptr<Table>> table_of(const Stmt& s, const TypeScope* scope);

// P1e: a partition's table from its parent's and its SQL (CREATE TABLE ... PARTITION OF).
// P1c2b: a partition's key as its SQL writes it.
struct PartKeySql {
    std::string name;
    std::vector<std::string> cols;
    bool primary{};
    std::vector<std::string> include;   // PB4
};

// PB4: " INCLUDE (a, b)" of a key's or an index's included columns (none: empty).
std::string include_sql(const Table& t, const std::vector<int>& cols);

std::string include_sql(const std::vector<std::string>& names);

// RENAME COLUMN: the column of the table's columns, partition key, CHECKs and generated
// columns named anew (none of the name: nothing).
struct ColumnRename {
    std::string from, to;
};
void rename_table_column(Table& t, const ColumnRename& r);

Expected<std::shared_ptr<Table>> partition_table_of(const Table& parent, const std::shared_ptr<const Stmt>& s, const TypeScope* scope);

namespace ddl_impl {
// S4d: a partition's own column options and CHECKs (local), from its table.
struct PartitionOwn {
    std::vector<ColumnDef> cols;
    std::vector<CheckDef> checks;
};
PartitionOwn partition_own_of(const Table& t);
// S4d: a partition's bound as its SQL writes it (FOR VALUES ... | DEFAULT).
std::string partition_bound_sql(const PartBoundDef& b);
// S4d: a partition's SQL from its table, with the names now: "CREATE [UNLOGGED ]TABLE s.c
// PARTITION OF s.p [(own) ]FOR VALUES ...[ PARTITION BY ...]"; `own`, `spec`, `bound`
// given in place of its table's.
std::string partition_sql(const Table& t, std::string_view schema, const Table& parent, std::string_view parent_schema,
                          const std::string* own = nullptr, const PartSpecDef* spec = nullptr, const std::string* bound = nullptr);
}   // namespace ddl_impl

// A bound table's CHECKs without their columns' qualifiers (Q-R7).
void unqualify_checks(Table& t);

// The expression has a subquery (a CHECK's or DEFAULT's may not; Q-R7).
bool expr_has_subquery(ExprRef e);

// Its first subquery (IN, EXISTS, scalar), or null.
ExprRef first_subquery(ExprRef e);

// An ALTER TABLE's change of a table's definition (T-h): applied when it runs
// and when the catalog is read (a table's SQL is its CREATE TABLE and the
// ALTERs since, applied in turn). The SQL is appended to t.sql.
Expected<void> apply_alter(Table& t, const Stmt& s, const TypeScope* scope);

// H-R2: the NOT NULL constraints' names (Column::nn_name): a column NOT NULL
// (or a primary key's) without one gets PostgreSQL's <table>_<column>_not_null
// (past the table's other constraints' names); one no longer NOT NULL loses it.
// `table` the table's name at that step (a replay's table keeps its CREATE's name
// until its end; each ALTER of its SQL names it as it was then).
void name_not_nulls(Table& t, std::string_view table = {});

// Over either representation of a scalar (bound.hpp): the binder's, and the row engine's
// (its planner's).

// Rebuilds the key of an expression from its parts.
template <class N> void set_key(N& e);
// Whether two expressions are one: by their keys, then exactly.
template <class N> bool same_node(const N& a, const N& b);
// An expression as text: equal texts, equal expressions, in any document (but for a
// subquery's address).
template <class N> std::string key_text(const N& e);

// A copy of the expression with each column of its row replaced by what `f` gives for it.
template <ScalarHandle E> E with_columns(const E& e, const std::function<E (const E&)>& f);
// A copy of the expression whose slots are mapped by `map` (slot -> new slot).
template <ScalarHandle E> E remap(const E& e, const std::vector<int>& map);

// The slots of the current row the expression reads.
template <class N> void slots_of(const N& e, std::vector<int>& out);

// A predicate's conjuncts (its ANDs flattened).
template <ScalarHandle E> void conjuncts_of(const E& e, std::vector<E>& out);

// docs/sql-functions-design.md: the names a function body's statements see
// as its parameters (the binder's, after the columns: PostgreSQL's SQL
// functions' rule): `qual` the function's name (f.a), `names` by the
// parameter's index (empty: none).
struct ParamScope {
    std::string qual;
    std::vector<std::pair<std::string, SqlType>> names;
    // PL/pgSQL's variables visible (innermost first): a block's label or the
    // function's name their qualifier, a slot of the parameters theirs.
    struct Var {
        std::string qual;
        std::string name;
        int index{};
        SqlType type;
    };
    std::vector<Var> vars;
    // plpgsql.variable_conflict: 'e' a name both a column and a variable is an
    // error, 'v' the variable, 'c' the column (an SQL function's: columns first).
    char conflict{'c'};
    std::optional<std::pair<int, SqlType>> find(std::string_view q, std::string_view name) const
    {
        for (const auto& v: vars) {
            if (v.name == name && (q.empty() || q == v.qual)) return std::pair<int, SqlType>{v.index, v.type};
        }
        if (!vars.empty()) return std::nullopt;
        if (!q.empty() && q != qual) return std::nullopt;
        for (size_t i = 0; i < names.size(); i++) {
            if (!names[i].first.empty() && names[i].first == name) return std::pair<int, SqlType>{int(i), names[i].second};
        }
        return std::nullopt;
    }
};

// FK1: what a foreign key reads of its parent: the table, the unique key its
// columns are, and for each of the key's columns the foreign key's position.
struct FkTarget {
    std::shared_ptr<const Table> parent;
    const UniqueKey* key{};
    std::vector<size_t> order;      // order[i]: the fk's position of key column i
    std::vector<int> child_cols;    // the child's columns, in the fk's order
    std::vector<int> parent_cols;   // the parent's, in the fk's order
};

Expected<FkTarget> fk_target(const StoreAccess& st, const Table& child, const ForeignKey& fk);

// PostgreSQL's pg_get_constraintdef of a foreign key, with the names now.
// `shown`: pg_get_constraintdef's (the referenced table qualified when the
// search path does not find it; else when its schema is not the child's).
std::string fk_definition(const StoreAccess& st, const Table& child, const ForeignKey& fk, bool shown = false);

// lock_timeout's and statement_timeout's text: milliseconds (0: none).
std::chrono::milliseconds timeout_of(std::string_view t);

// A sequence read as a relation (SELECT * FROM s, docs/sql-sequences-design.md):
// one row, last_value, log_cnt (0), is_called, its state when it is read.
Expected<std::shared_ptr<External>> sequence_relation(std::shared_ptr<const Sequence> q);

// pg_catalog's and information_schema's relations over the catalog (T-c4),
// attached when a store is made: `attach` the store's (Storage::attach).
using AttachRelation = std::function<Expected<void> (std::shared_ptr<const External> e, uint64_t schema)>;

Expected<void> attach_catalog_relations(StoreAccess& st, const AttachRelation& attach);

// The same with the store's own attach.
Expected<void> attach_catalog_relations(Storage& st);

// The catalog's relations (cached for the catalog's version).
const std::vector<RelationRef>& relation_refs(StoreAccess& st);

// One by its OID, by its key (rel_key); null when none.
const RelationRef* relation_ref(StoreAccess& st, uint64_t oid);

const RelationRef* relation_ref_by_key(StoreAccess& st, std::string_view key);

// An attached relation's OID: PostgreSQL's for its catalog's, else one of
// 10000 + its place among the attached.
uint64_t external_oid(std::string_view name, size_t place);

   // lib/session/internal.hpp's
struct Cursor {
    std::string name;
    std::string statement;          // its DECLARE's text (pg_cursors)
    std::vector<std::string> names;
    std::vector<SqlType> types;
    // SS6c (docs/session-store-design.md 7.3.2): its query, its rows made by
    // a fiber as FETCH takes them (null: all taken). `rows` holds those taken
    // from position base + 1: a NO SCROLL cursor's given ones are dropped.
    std::shared_ptr<Prepared> source;
    Rows rows;
    // Positions 1..base: a NO SCROLL cursor's dropped; a SCROLL one's in
    // `table` (SS6d: moved there past work_mem), the rest in `rows`.
    int64_t base{};
    std::unique_ptr<RowTable> table;
    int64_t pos{};
    bool hold{}, binary{}, scroll{true};   // scroll: may move backward
    bool in_txn{};                  // declared in the transaction in progress
    bool pinned{};                  // F6: a PL/pgSQL FOR loop's (kept by a COMMIT in it)
    int64_t created{};              // timestamptz: its DECLARE's time
    uint64_t seq{};                 // its DECLARE's number in the session (ROLLBACK TO's)
};

// A session's cursors, by name (Database::Settings::cursors).
struct Cursors {
    std::map<std::string, std::unique_ptr<Cursor>, std::less<>> by_name;
    uint64_t next_seq{};            // the next DECLARE's `seq`
};

// pg_get_keywords()'s rows: the grammar's keywords, 'U' unreserved (names too) or
// 'R' reserved.
struct SqlKeyword {
    std::string_view word;
    char catcode;
    bool bare = false;   // a column label without AS
};

const std::vector<SqlKeyword>& sql_keywords();

// pg_get_indexdef(oid[, column]): CREATE INDEX's text, or a column's name (1-based);
// nothing for an OID of no index.
std::optional<std::string> index_definition(StoreAccess& st, uint64_t oid, int column, bool pretty = false);

// G10: a comment (COMMENT ON) by PostgreSQL's OIDs (classoid 0: any catalog); a view's columns.
std::optional<std::string> description_of(StoreAccess& st, int64_t objoid, int64_t classoid, int64_t subid, bool shared);

std::optional<std::vector<std::string>> view_column_names(StoreAccess& st, const View& v);

// pg_get_constraintdef(oid): PRIMARY KEY (a), UNIQUE (a, b), CHECK ((expr)).
std::optional<std::string> constraint_definition(StoreAccess& st, uint64_t oid);

// pg_get_viewdef: a view's query as its SQL has it (by its PostgreSQL OID); `pretty`:
// pg_get_viewdef(oid, true)'s, PRETTYFLAG_PAREN.
std::optional<std::string> view_definition_of(StoreAccess& st, uint64_t oid, bool pretty = false);

// M3 Q1: the first name of q the binder resolved that `rec` does not hold ("" none).
// `user_fn`: whether a call's name is a user function's (its call recorded).
std::string resolutions_missing(QueryRef q, const Binder::Resolutions& rec,
                                const std::function<bool(const std::string&)>& user_fn);
// Q2, M3 Q4: what is bound as L4's text (l4::print): equal for two bindings of one query.
std::string l4_text(const RExpr& r);
std::string l4_text(const SExpr& e);
// L4's text with each relation of a 'name'::regclass (Fn::reg_in of a constant) by its whole
// name, a bare one found along `path`: a tree keeps it so however its source writes it (S8),
// so the laws that compare the two read this. Names of two relations still differ, so does
// what names none.
std::string relations_whole(const std::string& l4, const Catalog& c, const std::vector<uint64_t>& path);
// M3 Q2b: a query's AST as SQL text that parses back to it (positions aside); not
// ruleutils' layout (Q7's). 0A000 for what it does not print (JSON_TABLE, SQL/JSON,
// a data-modifying WITH query).
Expected<std::string> query_sql(QueryRef q);
// M3 Q4: an expression's text, as query_sql prints one (a policy's).
Expected<std::string> query_expr_sql(ExprRef e);
// M3 Q5: an SQL-standard function body's text (Function::body) from its queries: RETURN's
// ('r') the expression of its one query's one target, BEGIN ATOMIC's ('a') each query
// followed by ";".
Expected<std::string> body_sql(char body_kind, const std::vector<QueryH>& stmts);

// M3 Q7: a query's text in PostgreSQL's ruleutils layout (pg_get_viewdef's, pg_dump's),
// from its AST (a tree read back) and the record of its binding (`rec`: its names' ranges,
// its expressions' types and implicit casts). `names`: the outputs' names shown (a view's
// columns); 0A000 for what it does not print.
struct RuleOptions {
    bool paren = false;    // PRETTYFLAG_PAREN (pg_get_viewdef(oid, true)): fewer parentheses
    bool prefix = false;   // columns qualified by their range at the top level too
    int start_indent = 0;
    const std::vector<std::string>* arg_names{};   // a function body's: its arguments' names
    std::string function_name;                     // ... qualifying them where a range is in scope
    bool col_names_visible = true;                 // false: a body's statements (no AS ?column?)
    bool indent = true;                            // PRETTYFLAG_INDENT; false: one line (a RETURN body's)
    std::string relation;                          // a policy's: its table's name, for its columns
};
Expected<std::string> ruleutils_query(QueryRef q, const Resolutions& rec, const std::vector<std::string>* names,
                                      const RuleOptions& o = {});
Expected<std::string> ruleutils_expr(ExprRef e, const Resolutions& rec, const RuleOptions& o = {});
// A view's (a materialized view's) query in that layout, from its tree; nothing for one
// without a tree or one it does not print (the text then, as before).
std::optional<std::string> ruled_view_definition(StoreAccess& st, const View& v, bool pretty = false);
std::optional<std::string> ruled_matview_definition(StoreAccess& st, const Table& t, bool pretty = false);
std::optional<std::string> ruled_function_sqlbody(StoreAccess& st, const Function& f);
// A policy's USING and WITH CHECK expressions (pg_policies' qual, with_check); nothing for
// a policy without a tree.
struct RuledPolicy {
    std::optional<std::string> using_, check;
};
std::optional<RuledPolicy> ruled_policy(StoreAccess& st, const Policy& pol, const Table& t);

}   // namespace memoria::sql
