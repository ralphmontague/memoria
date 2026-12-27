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

// L3 trees of the catalog's expressions (docs/sql-stored-expressions-design.md, S1): an
// expression of a table's definition as a Writ tree with its columns by attnum
// (lib/ir/l3.logos), the AST made back from one, and their equality.
//
// Laws (section 3), checked in builds with assertions at each definition a table or an
// index is given (check_round_trip):
// - L1: expr_sql(to_ast(of(e))) is expr_sql(e) with the table's qualifiers dropped, and
//   of(to_ast(of(e))) equals of(e);
// - L2: equal trees deparse equal; equal deparses over one table make equal trees, but
//   where the deparse drops a part (a call's named arguments, SQL/JSON's clauses).

#pragma once

#include "../ir/l3_ir.hpp"

#include "../ir/ast.hpp"   // B6e3b: the AST, the writer's input (memoria/sql/ast.hpp with it)
#include <memoria/sql/query_ref.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/types.hpp>

#include <logos/writ/document.hpp>

#include <functional>
#include <limits>
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::sql {

struct Table;
struct Index;
struct Function;
struct UserType;
struct Catalog;
struct Resolutions;

namespace l3 {

namespace ir = memoria::sql::ir::l3;

// What an expression's names resolve in: a table's columns, or a domain's VALUE
// (attnum 0).
// Tables' columns have other attnums (ATTACH, DETACH): a tree that has those before is read by it, and `set` writes the
// ones there are now.
struct Renumbering {
    std::map<std::pair<uint64_t, int32_t>, int32_t> to;      // of a table's RID and an attnum that is another now
    std::vector<std::function<Expected<void>()>> set{};
    int32_t now(uint64_t rid, int32_t attnum) const
    {
        const auto at = to.find({rid, attnum});
        return at == to.end() ? attnum : at->second;
    }
    bool of(uint64_t rid) const
    {
        const auto at = to.lower_bound({rid, std::numeric_limits<int32_t>::min()});
        return at != to.end() && at->first.first == rid;
    }
};

// S9c: a table's constraint as a body's ON CONFLICT ON CONSTRAINT names it; `now` (if any): its name now, which `set`
// writes.
struct ConstraintUse {
    uint64_t rel{};
    std::string name, now{};
    bool found{};
    std::vector<std::function<Expected<void>()>> set{};
};

struct Scope {
    const Table* table{};
    bool domain{};
    // A trigger's WHEN (S5): NEW.x and OLD.x the table's columns, NEW and OLD its rows.
    bool trigger{};
    // S4b: references resolved by it (a user function's, a user type's, a ::regclass
    // relation's RID) and read back with the names they have in it; null: by name.
    const Catalog* cat{};
    // M3 Q2: a query's names, as the binder resolved them (Binder::resolutions).
    const Resolutions* rec{};
    // S8: where a query's bare type names and regclass constants are looked up, in order:
    // the session's path (null: a name without a schema stays a name).
    const std::vector<uint64_t>* path{};
    // M3 Q6: where the reader records each object it reads by RID (null: nowhere).
    std::vector<struct Ref>* refs{};
    // S11: composite types' fields too, each its place from 1; S12: NEW's and OLD's columns, JOIN USING's of tables.
    bool type_fields{};
    // S10: a function body's parameters' row types: their tables' RIDs (0: another type's).
    const std::vector<uint64_t>* params{};
    Renumbering* renumbering{};
    ConstraintUse* constraint{};
    // M4 B1 (docs/sql-binder-writ-design.md): the reader reads L2, the expression as
    // parsed: names, parameters by number, positions; nothing resolved (B3f1: L2's writer is
    // sql-ir's L2Writer).
    bool l2{};
};

// M3 Q6: an object a tree names: a relation, a function, a regclass constant's relation
// (attnum 0), a table's column (its attnum).
struct Ref {
    uint64_t rid{};
    int32_t attnum{};
    auto operator<=>(const Ref&) const = default;
};

// A tree: its document and its root.
class Tree {
public:
    Tree() = default;
    Tree(logos::writ::WritCtr doc): doc_(std::move(doc)) {}

    ir::Expr root() const noexcept;
    logos::writ::AnyVal root_value() const noexcept { return doc_.root(); }
    const logos::writ::WritCtr& doc() const noexcept { return doc_; }
    explicit operator bool() const noexcept { return bool(doc_); }

private:
    logos::writ::WritCtr doc_;
};

// e's tree over the scope. Errors: a column not in it (42703), a part an L3 expression
// does not hold (0A000: a subquery, an aggregate's clauses, a parameter). A whole row (t,
// t.*) and tableoid are PostgreSQL's attnums 0 and -6, read back as t.* and tableoid.
Expected<Tree> of(ExprRef e, const Scope& s);

// M4 B1: e as L2, written by sql-ir's L2Writer, deep (B3f1): an AST node written, an L2
// one copied; the tree's document its own. Errors: a part L2 does not hold yet (0A000: a
// data-modifying WITH query, an UPDATE's target: B4's).
Expected<Tree> l2_of(ExprRef e);
// The AST of an L2 tree, positions and parentheses included.
Expected<ExprH> l2_to_ast(const ir::Expr& e);
// M4 B3b: a query as L2 (a document whose root is a Query: names as written, targets as
// written, places), and the AST of one. Errors: l2_of(ExprRef)'s.
Expected<logos::writ::WritCtr> l2_of(QueryRef q);
Expected<ast::QueryP> l2_query_ast(const logos::writ::WritCtr& doc);

// The AST of a tree, its columns by their names now. Positions are none (0).
Expected<ExprH> to_ast(const ir::Expr& e, const Scope& s);

// M3 Q2 (docs/sql-stored-queries-design.md, Q-D2): a query as a tree (a document whose
// root is a Query), its names by s.rec, the record of the binder's binding of it, and
// s.cat; and the AST of one, its names as they are in s.cat now. Errors: a part the
// tree does not hold (0A000: a data-modifying WITH query), a name the
// record does not hold (XX000).
Expected<logos::writ::WritCtr> query_of(QueryRef q, const Scope& s);
Expected<ast::QueryP> query_ast(const logos::writ::WritCtr& doc, const Scope& s);
// M4 B3f2: the reading as an L2 query (a view's, a materialized view's, in the catalog).
Expected<QueryH> query_l2(const logos::writ::WritCtr& doc, const Scope& s);

// V-b: a query that is a Datalog program and nothing else (`plain`): its text, and what its
// .tables read: a relation by its RID (0: the system's), its columns by their attnums (a
// view's: their places from 1).
struct ProgramQuery {
    struct Read {
        uint64_t rid{};
        std::vector<int32_t> attnums;
        bool operator==(const Read&) const = default;
    };
    bool plain{};
    std::string text;
    std::vector<Read> reads;
};
Expected<ProgramQuery> program_query(const logos::writ::WritCtr& doc);

// M3 Q4: a policy's expressions (either null: none) over s.table as a tree (a document
// whose root is a PolicyDef), their subqueries' names by s.rec; and the expressions of
// one, over s.table and s.cat now. A column of the table inside a subquery is read
// qualified by the table's name; a subquery's range of that name then gets an alias (t_1).
struct PolicyExprs {
    ExprH using_, check;
};
Expected<logos::writ::WritCtr> policy_of(ExprRef using_, ExprRef check, const Scope& s);
Expected<PolicyExprs> policy_ast(const logos::writ::WritCtr& doc, const Scope& s);
// M3 Q5: an SQL-standard function body's statements, each a query with the record of
// its binding, as a tree (a document whose root is a FuncBody), the objects they name by
// `cat`; and the queries of one, their names in s.cat now. RETURN e is the query SELECT e.
struct BodyStatement {
    QueryRef query;
    const Resolutions* rec{};
};
Expected<logos::writ::WritCtr> func_body_of(std::span<const BodyStatement> stmts, const Catalog& cat, const std::vector<uint64_t>* path = nullptr,
                                                const std::vector<uint64_t>* params = nullptr);
Expected<std::vector<ast::QueryP>> func_body_ast(const logos::writ::WritCtr& doc, const Scope& s);
// M4 B6e2: its queries read as L2 (each a document of its own, as query_l2's).
Expected<std::vector<QueryH>> func_body_l2(const logos::writ::WritCtr& doc, const Scope& s);
// M3 Q6: the objects a definition's tree names (a query's, a policy's over `table`, a
// body's), sorted, each once. Errors: a tree that does not read back.
enum class DefKind { query, policy, body };
Expected<std::vector<Ref>> refs_of(const logos::writ::WritCtr& doc, DefKind kind, const Catalog& cat, const Table* table = nullptr, bool types = false);
// S11: those of one expression over s, composite types' fields too.
Expected<std::vector<Ref>> refs_of(ExprRef e, const Scope& s);

// S9: the objects any definition's tree names by RID (user functions, relations, a cast's
// user types), sorted, each once: found by its nodes' keys, nothing read back.
std::vector<uint64_t> named_objects(const logos::writ::WritCtr& doc);
// Those one expression names, over s (its columns are not among them).
Expected<std::vector<uint64_t>> named_objects(ExprRef e, const Scope& s);

// S10: the type a composite value's fields are of, by its RID: a composite type's, a table's
// or a view's whose row it is (0: a value of another type, an unnamed row); that of x as the
// binder's record has it.
uint64_t composite_rid(const Catalog& c, const SqlType& t);
uint64_t field_owner(const Catalog& c, const Resolutions& rec, const void* x);
// S10: `to` for the name `from` in each node of any definition's tree that names a field of
// the type `of` (`doc` is written to); whether any did.
Expected<bool> rename_field(logos::writ::WritCtr& doc, uint64_t of, std::string_view from, std::string_view to);

// S9c: whether an SQL-standard body names the constraint of the table `rel`; and with its name made `now` there (`body` is
// written to).
Expected<bool> names_constraint(const logos::writ::WritCtr& body, const Catalog& cat, uint64_t rel, std::string_view name);
Expected<bool> rename_constraint(logos::writ::WritCtr& body, const Catalog& cat, uint64_t rel, std::string_view name, std::string_view now);

// The numbers of columns in the tree made those there are now, in `cat` (`doc` is written to); whether any was another.
Expected<bool> renumber(logos::writ::WritCtr& doc, DefKind kind, const Catalog& cat, Renumbering& r, const Table* table = nullptr);

// Writ's equality and hash of the trees.
bool equal(const Tree& a, const Tree& b) noexcept;
uint64_t hash(const Tree& t) noexcept;

// An index's definition over its table's attnums (S3): a document whose root is an
// IndexDef; the index made back from one (its keys, expressions, predicate, options; not
// its name, container, parent or validity, which are its catalog object's).
Expected<logos::writ::WritCtr> index_def(const Index& ix, const Table& t, const Catalog* c = nullptr);
Expected<void> index_from_def(const logos::writ::Object& def, const Table& t, Index& ix, const Catalog* c = nullptr);

// A trigger's WHEN as a tree over t's columns (S5); and the expression of a tree, by t's
// names now.
Expected<Tree> when_tree(ExprRef when, const Table& t, const Catalog* c = nullptr);
Expected<ExprH> when_ast(const ir::Expr& e, const Table& t, const Catalog* c = nullptr);

// S9: a function's arguments' DEFAULTs as trees (a document whose root is an ArgDefaults;
// none: it has none, or one that a tree does not hold), and those read back into f by the
// names now: whether any reads otherwise.
Expected<logos::writ::WritCtr> arg_defaults_of(const Function& f, const Catalog& c);
Expected<bool> read_arg_defaults(const logos::writ::WritCtr& doc, const Catalog& c, Function& f);

// The text of a stored expression that is kept as text beside its tree.
Expected<std::string> stored_text(ExprRef e);

// Whether a and b over s are one expression: their trees are equal (D5). False when
// either is no tree over s (a column not in it, a part L3 does not hold).
bool same(ExprRef a, ExprRef b, const Scope& s);

// Whether two lists of trees hold the same trees, each list as a set.
bool same_set(const std::vector<Tree>& a, const std::vector<Tree>& b) noexcept;

// Whether e's expression over s satisfies L1 (in builds with assertions; else nothing):
// an error (XX000) naming `what` when not. An expression of a part L3 does not hold is
// not checked.
Expected<void> check_round_trip(ExprRef e, const Scope& s, std::string_view what);

// S4 (docs/sql-stored-expressions-design.md, D1): a table as its definition (a TableDef):
// its columns (types resolved: a user type's, a user collation's by RID), CHECKs,
// constraint keys, partition key, options; its expressions as trees over its attnums.
// S6c: `sources` false: without the expressions' sources as written (L4's comparisons: never
// read for meaning).
Expected<logos::writ::WritCtr> table_def(const Table& t, const Catalog& c, bool sources = true);
// S8: the relation 'text'::regclass names (a bare name along `path`), by its name with its
// schema, as a tree keeps it; `pg_temp.name` a temporary one's; `text` itself for no relation.
std::string relation_whole_name(const Catalog& c, std::string_view text, const std::vector<uint64_t>* path);
// The table a definition makes: what table_def keeps, set in t (its name, schema, OID,
// SQL, containers, a partition's parent and bound the caller's). A column of a domain
// without a DEFAULT of its own takes its domain's (column_domain's rule).
Expected<void> table_from_def(const logos::writ::Object& def, const Catalog& c, Table& t);
// S4d: a partition's bound as its definition keeps it, as its SQL writes it (FOR VALUES ...
// | DEFAULT); none: a definition of no partition.
std::optional<std::string> partition_bound_text(const logos::writ::Object& def);
// Where two definitions differ (L4's check): "" when they are one.
std::string table_def_diff(const logos::writ::Object& a, const logos::writ::Object& b);

// S4b: the expressions of t (its own DEFAULTs, generated columns, CHECKs, partition key)
// made again from a definition of it, their references by RID with their names in c; the
// rest of t kept. Likewise a domain's (DEFAULT, CHECKs) and an index's (keys, predicate).
Expected<void> reread_expressions(const logos::writ::Object& def, const Catalog& c, Table& t);
Expected<void> reread_domain_expressions(const logos::writ::Object& def, const Catalog& c, UserType& u);
Expected<void> reread_index_expressions(const logos::writ::Object& def, const Table& t, const Catalog& c, Index& ix);
// The text of each expression of t, of u, of ix, in a fixed order of places; and one
// place's expression taken from another version of it: what a reread changed, taken
// alone (a sequence's rename sets its defaults' text itself).
std::vector<std::string> expression_texts(const Table& t);
std::vector<std::string> expression_texts(const UserType& u);
std::vector<std::string> expression_texts(const Index& ix);
void take_expression(Table& t, const Table& from, size_t place);
void take_expression(UserType& u, const UserType& from, size_t place);
void take_expression(Index& ix, const Index& from, size_t place);

// S4: a domain as its definition (a DomainDef), and the domain a definition makes (its
// name, schema, OID and SQL the caller's); where two differ ("" none).
Expected<logos::writ::WritCtr> domain_def(const UserType& u, const Catalog& c, bool sources = true);
Expected<void> domain_from_def(const logos::writ::Object& def, const Catalog& c, UserType& u);
std::string domain_def_diff(const logos::writ::Object& a, const logos::writ::Object& b);

// L1 over every expression of a table (its DEFAULTs, generated columns, CHECKs, partition
// key), an index's (keys, predicate), a domain's CHECKs, in builds with assertions: what a
// table, an index or a domain is given checks, at DDL and at a load.
Expected<void> check_table(const Table& t);
Expected<void> check_index(const Table& t, const Index& ix);
Expected<void> check_domain(const UserType& u);

}   // namespace l3
}   // namespace memoria::sql
