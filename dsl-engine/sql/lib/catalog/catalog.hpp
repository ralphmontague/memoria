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

// The catalog (sql-catalog): its objects (tables, indexes, views, sequences,
// roles, extensions), a published version, a session's reads of it
// (SessionCatalog) and what an engine asks of a store (StoreAccess)
// (docs/sql-catalog-split-design.md).

#pragma once

#include "../front/front.hpp"
#include "services.hpp"

#include <logos/writ/document.hpp>

namespace memoria::sql {

struct BExpr;
struct BuiltinExtension;
struct DbAttrs;
struct Extension;
struct External;
struct ForeignKey;
struct Function;
struct Index;
struct ParamScope;
struct ClosedTexts;
struct PartNode;
struct PartTree;
struct PredefinedRole;
struct Role;
struct Sequence;
class SessionCatalog;
class StoreAccess;
class Session;
struct Table;
struct TempSchema;
struct UserCollation;
struct View;

}   // namespace memoria::sql

namespace memoria::sql {

// G15: a user collation (CREATE COLLATION's): its registry id, its canonical SQL.
// E1 (docs/sql-fts-extensions-design.md): the extensions the engine has
// built in (no loadable modules): PostgreSQL's control files' facts.
struct BuiltinExtension {
    std::string_view name;
    std::string_view default_version;
    std::span<const std::string_view> versions;   // installable, oldest first
    std::string_view comment;
    bool relocatable;
    bool trusted;
    bool superuser;
    // On in every database from its start, never off (initdb's plpgsql; hrpc, whose
    // foreign-data wrapper services are of: SV1): `oid` its pg_extension row's.
    bool always{};
    uint32_t oid{};
};

std::span<const BuiltinExtension> builtin_extensions();

const BuiltinExtension* builtin_extension(std::string_view name);

// E1: a built-in extension turned on (CREATE EXTENSION): its name, the schema
// and version it was given (shown in pg_extension; its objects are the
// engine's), the object's RID.
struct Extension {
    std::string name;
    uint64_t schema{};
    std::string version;
    uint64_t oid{};
};

struct UserCollation {
    std::string name;
    uint64_t schema{};
    uint64_t oid{};        // the object's RID
    uint16_t id{};         // the registry's (SqlType::coll)
    std::string sql;       // its CREATE COLLATION, canonical (collation_sql)
};

struct Column {
    std::string name;
    SqlType type;
    bool not_null{};
    // H-R2: its NOT NULL constraint's name, PostgreSQL's chosen when the
    // column became NOT NULL (its table's name then: a renamed table's keep
    // theirs); given by name_not_nulls at each step of the table's replay.
    std::string nn_name;
    bool nn_merged{};   // P1c2b: a partition's NOT NULL merged into its parent's at ATTACH (its name kept, conislocal false)
    // S4d: a partition's own options (its SQL's `c WITH OPTIONS ...`): its NOT NULL,
    // its DEFAULT (one of NULL: default_ empty, the parent's overridden).
    bool own_nn{}, own_default{};
    ExprH default_;
    // PostgreSQL's attnum: given when the column is made, kept when columns
    // before it are dropped (Q-R19: the later columns moved down, a client
    // caching columns by (table, attnum) wrote to another column). 0: its
    // position + 1 (a table not numbered: number_columns()).
    int16_t attnum{};
    // SQ3: an identity column, GENERATED ALWAYS ('a') | BY DEFAULT ('d'); its
    // default (nextval of its sequence) is internal, never shown.
    char identity{};
    // G3b: its domain (the type object's RID; 0: none): `type` is the domain's
    // base type, its constraints checked with the table's. `domain_default`:
    // default_ is the domain's (not shown as the column's).
    uint64_t domain{};
    bool domain_default{};
    // H-R3: an array of a domain (`pos[]`): the domain's RID, its elements
    // checked (`type` the base type's array; `domain` 0).
    uint64_t domain_elem{};
    // G4: GENERATED ALWAYS AS (expr): its value computed from the row's others
    // at each write ('s' STORED, 'v' VIRTUAL: stored here too, shown as written).
    ExprH generated;
    char gen_kind{};
    // H-R4: when its expression's dependencies were recorded (pg_depend's
    // order, ATPrepAlterColumnType's first): the CREATE's in column order,
    // then ADD COLUMN, SET EXPRESSION, its own ALTER TYPE. A load's replay
    // gives the same numbers.
    uint32_t gen_seq{};
};

struct UniqueKey {
    std::string name;        // the constraint's or the index's name
    std::vector<int> cols;
    uint64_t ctr{};          // its index's container; 0: none (a key of several columns, C10);
                             // the table's own when the table is clustered by it (T1, T-f)
    bool primary{};          // the PRIMARY KEY
    bool index{};            // a unique index's (CREATE UNIQUE INDEX), not a constraint's
    // P1c2b (docs/sql-fts-extensions-design.md): a partition's key attached
    // to its parent's key `parent` (its name; empty: none); made for its
    // parent's (connoinherit false); a partitioned table's key not attached
    // in each partition (indisvalid false).
    std::string parent;
    bool made_inh{};
    bool invalid{};
    // PB4 (docs/sql-pgboss-design.md): its INCLUDE columns, kept with the key's
    // index in PostgreSQL's (indnatts), not in its uniqueness; the engine's
    // container holds the key alone.
    std::vector<int> include;
};

// A relation's key in the engine's catalog: its schema's OID and its name
// (docs/sql-tables-design.md, T-c3); never shown. The system schemas' OIDs.
inline constexpr uint64_t PgCatalogOid = 3;

std::string rel_key(uint64_t schema, std::string_view name);

uint64_t key_schema(std::string_view key) noexcept;

// A table's row estimate (P2): a published table is shared by the sessions
// and the workers, its estimate is changed through it by any (an estimate:
// an update lost to a race costs nothing; relaxed, no locked instruction).
class RowEstimate {
public:
    RowEstimate(int64_t v = 1) noexcept: v_(v) {}
    RowEstimate(const RowEstimate& o) noexcept: v_(o.get()), fixed_(o.fixed_.load(std::memory_order_relaxed)) {}
    RowEstimate& operator=(const RowEstimate& o) noexcept { set(o.get()); return *this; }
    // Both: a non-const object's `= n` would be ambiguous between the const one (better
    // in the argument) and the copy assignment (better in the object).
    RowEstimate& operator=(int64_t v) noexcept { set(v); return *this; }
    const RowEstimate& operator=(int64_t v) const noexcept { set(v); return *this; }
    operator int64_t() const noexcept { return get(); }
    int64_t get() const noexcept { return v_.load(std::memory_order_relaxed); }
    void set(int64_t v) const noexcept { if (!fixed_.load(std::memory_order_relaxed)) v_.store(v, std::memory_order_relaxed); }
    // From here on it is this, whatever is written: plans do not depend on what has happened.
    void fix(int64_t v) const noexcept
    {
        v_.store(v, std::memory_order_relaxed);
        fixed_.store(true, std::memory_order_relaxed);
    }
    const RowEstimate& operator+=(int64_t d) const noexcept { set(get() + d); return *this; }
    const RowEstimate& operator-=(int64_t d) const noexcept { set(get() - d); return *this; }
    void operator++(int) const noexcept { set(get() + 1); }
    void operator--(int) const noexcept { set(get() - 1); }
private:
    mutable std::atomic<int64_t> v_;
    mutable std::atomic<bool> fixed_{false};
};

// FK1 (docs/sql-foreign-keys-design.md): a foreign key of a table, a
// catalog object of its own ("fkey"): the tables by OID, the columns by
// attnum, so that renames keep it.
struct ForeignKey {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    // Columns by attnum (attnum_of(), column_at()): a column dropped before
    // them moves them, not their attnums.
    std::vector<int16_t> cols;         // the child's
    uint64_t parent{};                 // the parent table's OID (the catalog's RID)
    std::vector<int16_t> parent_cols;  // the parent's, a unique key's
    char match{'s'};                   // 's' SIMPLE, 'f' FULL
    char on_delete{'a'}, on_update{'a'};   // 'a' NO ACTION, 'r' RESTRICT, 'c' CASCADE, 'n' SET NULL, 'd' SET DEFAULT
    std::vector<int16_t> delete_set_cols;  // ON DELETE SET NULL | DEFAULT (cols); empty: all of `cols`
    bool deferrable{}, deferred{};
    bool validated{true};
    bool enforced{true};               // NOT ENFORCED (PostgreSQL 18): never checked, no actions
    std::string sql;                   // its ALTER TABLE ... ADD CONSTRAINT as made (names then)
    // P1c4a (docs/sql-fts-extensions-design.md): a partition's clone of its
    // parent table's foreign key: that one's name (conparentid; empty: its own).
    std::string parent_fk;
    // P1c4b: a key referencing a partitioned table: its constraint for each
    // partition of it (the partition's RID, the constraint's name), depth
    // first in partition-bound order; none for a clone (P1c4a).
    std::vector<std::pair<uint64_t, std::string>> ref_parts;
};

struct TriggerWhen {
    std::shared_ptr<const Function> fn;
};

struct Trigger {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    uint64_t fn{};                     // its function's RID (0: a built-in's, `builtin`)
    // FTS2: PostgreSQL's built-in trigger functions: 1 tsvector_update_trigger,
    // 2 tsvector_update_trigger_column (no function object; named by CREATE's text).
    uint8_t builtin{};
    char timing{'b'};                  // 'b' BEFORE, 'a' AFTER
    uint8_t events{};                  // TrigInsert | TrigDelete | TrigUpdate | TrigTruncate
    bool row{};                        // FOR EACH ROW
    std::vector<int16_t> update_cols;  // UPDATE OF's columns by attnum
    std::string when;                  // WHEN's condition's text; empty: none
    ExprH when_expr;                   // S9: the condition, its calls by their functions' RIDs
    std::vector<std::string> args;     // the function's arguments (TG_ARGV)
    char enabled{'O'};                 // pg_trigger's tgenabled: 'O', 'D', 'A', 'R'
    // P1c3: a partition's clone of its parent's row trigger: the parent's
    // trigger's name (tgparentid; empty: none).
    std::string parent;
    // WHEN's condition compiled (a PL/pgSQL expression over NEW and OLD), made
    // at its first firing; shared by the catalog's copies.
    std::shared_ptr<TriggerWhen> when_fn = std::make_shared<TriggerWhen>();
    // Fires in the session: 'O' and 'A' at session_replication_role origin
    // and local, 'R' and 'A' at replica.
    bool fires(bool replica) const noexcept { return enabled == 'A' || enabled == (replica ? 'R' : 'O'); }
};

// G16 (docs/sql-pg-gaps-design.md): a row security policy (pg_policy's row).
struct Policy {
    std::string name;
    uint64_t oid{};                    // its object in the catalog
    char cmd{'*'};                     // polcmd: '*' ALL, 'r' SELECT, 'a' INSERT, 'w' UPDATE, 'd' DELETE
    bool permissive{true};
    std::vector<uint64_t> roles;       // the roles' RIDs; 0 PUBLIC
    std::string using_, check;         // USING's, WITH CHECK's expressions as written; empty: none
    std::vector<uint64_t> refs;        // the relations its expressions read (but its table): it depends on them
    ExprH using_expr, check_expr; // parsed
    // M3 Q4: its expressions as an L3 PolicyDef (the expressions made from it, their
    // texts printed from it after a rename).
    std::shared_ptr<const logos::writ::WritCtr> def;
    // M3 Q5: the texts its tree printed when last read (USING's, then WITH CHECK's, a
    // line apart): a reread rewrites its SQL only when they change.
    std::string def_text;
    bool applies_to(char c) const noexcept { return cmd == '*' || cmd == c; }
};

// G16: a policy's SQL, its CREATE POLICY (its table's name a placeholder: the
// document's reference is its table).
std::string policy_sql(const Policy& pol);

struct Table {
    std::string name;
    uint64_t schema{};                 // its schema's OID
    std::vector<Column> cols;
    std::vector<UniqueKey> uniques;   // the primary key first
    struct Check {
        std::string name;
        ExprH expr;                   // over the table's row, bound per statement
        bool validated{true};         // G2: ADD ... NOT VALID's false until VALIDATE CONSTRAINT
        // P1e: a partition's: its parent's (coninhcount 1), its own too
        // (conislocal: a CHECK of its SQL, merged or not).
        bool local{true};
        int16_t inherited{};
    };
    std::vector<Check> checks;        // CHECK constraints (docs 6.6)
    std::vector<ForeignKey> fkeys;     // FK1: its foreign keys (objects of their own)
    std::vector<Trigger> triggers;     // F5: its triggers, by name
    std::vector<Policy> policies;      // G16: its row security policies, by name
    bool rls{}, rls_force{};           // G16: relrowsecurity, relforcerowsecurity (its SQL's ALTERs)
    // H-R7: its storage parameters as written (pg_class.reloptions; CREATE
    // TABLE's WITH, its SQL's ALTER TABLE SET / RESET).
    std::vector<std::pair<std::string, std::string>> reloptions;
    uint64_t ctr{};                    // the heap's container number
    uint64_t oid{};                    // its object in the catalog (T7)
    RowEstimate size_hint{1};          // the planner's estimate of the rows, plus 1 (a heap's next RID at the load, counted since; the sessions' together, P2); never a RID (P1)
    int cluster{-1};                   // clustered (T1, T-f): the key's column, a row's RID its value
    uint64_t large{};                  // the large-value table's container (T6, T-g); 0: none yet
    std::string sql;
    // The columns ever made (PostgreSQL's relnatts, the dropped ones too):
    // the next one's attnum is natts + 1. Derived from the table's SQL (its
    // CREATE and ALTERs replayed), not stored.
    int16_t natts{};
    // G11 (docs/sql-pg-gaps-design.md): a materialized view's query, its
    // relations qualified (empty: a table), parsed; populated (relispopulated).
    std::string mv_sql;
    QueryH mv_query;   // M4 B3f2: an L2 query (its readers read a QueryRef: never made an AST, the catalog's every session's)
    // M3 Q3b: a materialized view's query as an L3 tree (View::def's).
    std::shared_ptr<const logos::writ::WritCtr> mv_def;
    std::string mv_def_text;   // M3 Q5: View::def_text's
    bool populated{true};

    bool matview() const noexcept { return !mv_sql.empty(); }
    // V-b: WITH (incremental = true): a materialized view that follows its tables.
    bool incremental() const noexcept
    {
        for (const auto& [n, v]: reloptions) {
            if (n == "incremental") return v.empty() || std::string_view("tTyY1").contains(v[0]) || v == "on" || v == "ON" || v == "On";
        }
        return false;
    }
    bool unlogged{};                   // H-R8: CREATE UNLOGGED TABLE (pg_class.relpersistence 'u'; its SQL's)
    // P1b (docs/sql-fts-extensions-design.md): PARTITION BY's key (its SQL's).
    // P1e: a partitioned table (the root or a partition with PARTITION BY) has
    // no containers: its rows are its leaves'; a row of it is read and
    // written by a RID tagged with its leaf (part_rid).
    std::shared_ptr<const PartSpecDef> part_spec;
    // P1e: a partition: its parent's RID, its bound, its SQL (CREATE TABLE ...
    // PARTITION OF, its own column options and CHECKs). Its columns are the
    // root's, its CHECKs its parent's and its own, its unique keys its
    // parent's (its own containers).
    uint64_t part_parent{};
    std::shared_ptr<const PartBoundDef> part_bound;
    std::shared_ptr<const Stmt> part_stmt;
    // E4: a partition of its own column order (an attached table's): its
    // columns' attnums (its root's: a column's identity in the tree) in its
    // order; empty: its parent's order (apply_col_order).
    std::vector<int16_t> col_order;
    bool partition() const noexcept { return part_parent != 0; }
    bool partitioned() const noexcept { return bool(part_spec); }
    int find(std::string_view col) const noexcept;
};

struct Index {
    std::string name;
    uint64_t schema{};       // its table's
    std::string table;       // its table's key (rel_key)
    std::vector<int> cols;
    std::vector<int> include;   // PB4: its INCLUDE columns (not in its container)
    bool unique{};
    std::string sql;
    uint64_t ctr{};          // Set<Varchar> of the columns' values and the RID as ordered bytes (T3); 0: none
    uint64_t oid{};          // its object in the catalog (T7)
    // GIN (docs/sql-gin-design.md, G2): one column; the container's keys an entry's
    // (a T3 string) and the RID's.
    bool gin{};
    std::string opclass;     // gin's: jsonb_ops, jsonb_path_ops, array_ops, gin_trgm_ops, tsvector_ops, ...
    // USING gist: built as GIN (gist_trgm_ops, tsvector_ops, tsquery_ops; R2,
    // FTS4 of docs/sql-fts-extensions-design.md), shown as gist.
    bool gist{};
    std::vector<std::pair<std::string, std::string>> opclass_params;   // (siglen = n), as written
    // pg_get_indexdef's key suffix of a GIN-built index: its operator class
    // unless the type's default, its parameters.
    std::string gin_key_suffix() const;
    // H-R7: a btree key's operator class as written (text_pattern_ops, ...;
    // empty: the default), by key; none: all defaults.
    std::vector<std::string> opclasses;
    // G10 (docs/sql-pg-gaps-design.md): its keys' expressions, parallel to
    // `cols` (an expression's column -1; none: no expression), its keys'
    // options (indoption: 1 DESC, 2 NULLS FIRST), its predicate (a partial
    // index), its storage parameters (name, value).
    std::vector<ExprH> exprs;
    std::vector<int16_t> options;
    ExprH where;
    std::vector<std::pair<std::string, std::string>> reloptions;
    // H-R7: NULLS NOT DISTINCT: a key with NULLs a value like another (a
    // derived index's check, unique_check's).
    bool nulls_not_distinct{};
    // P1c2a (docs/sql-fts-extensions-design.md): the index it is a partition
    // of (its object's RID; 0: none), and indisvalid (false: an index ON ONLY
    // a partitioned table whose partitions' indexes are not all attached).
    uint64_t parent{};
    bool valid = true;
    // Its keys are computed (an expression, a predicate): index_keys'.
    bool derived() const noexcept
    {
        if (where || nulls_not_distinct) return true;
        for (const auto& e: exprs) {
            if (e) return true;
        }
        return false;
    }
};

// G10: an object's comments: (kind, key): text (Storage::set_comment).
using ObjectComments = std::map<std::pair<char, std::string>, std::string>;

// A table's GIN index, as the planner and the writes see it.
struct GinIndex {
    uint64_t ctr{};
    int col{};
    uint8_t opclass{};       // GinOpclass
    std::string name;
    // FTS4: an index on an expression (col -1): its catalog object (the value
    // computed, index_keys'), the expression's key bound over the table's
    // columns (key_text's, a column $i its i-th).
    const Index* ix{};
    std::string expr_key;
};

// G7b: ALTER DEFAULT PRIVILEGES' entry (pg_default_acl's row): the privileges
// the objects of a kind ('r' tables, 'S' sequences, 'f' functions, 'T' types,
// 'n' schemas) a role makes (in a schema; 0 any) get.
struct DefaultAcl {
    uint64_t role{};
    uint64_t schema{};
    char kind{};
    uint32_t pg_oid{};
    std::vector<AclItem> items;
};

// A role (docs/sql-pg-gaps-design.md, G7): the catalog's object of kind
// "role"; pg_authid's attributes, its members (pg_auth_members' rows of it).
struct Role {
    std::string name;
    uint64_t oid{};                  // its object's RID
    bool super{}, inherit{true}, createrole{}, createdb{}, login{}, replication{}, bypassrls{};
    int32_t connlimit{-1};
    std::optional<int64_t> valid_until;    // timestamptz
    std::optional<std::string> password;   // a SCRAM-SHA-256 verifier
    std::vector<std::string> config;       // ALTER ROLE ... SET's "name=value"
    struct Member {
        uint64_t member{};           // a role's RID (0: the bootstrap superuser)
        uint64_t grantor{};
        bool admin{}, inherit{true}, set{true};
        uint32_t pg_oid{};           // pg_auth_members' oid
    };
    std::vector<Member> members;
};

using RoleP = std::shared_ptr<const Role>;

// CL5 (docs/msqld-cluster-design.md, C1): a database's attributes, the
// catalog's object of kind "dbattr" named by the database's OID (a cluster's
// system database's; without a cluster the database's own catalog's):
// pg_database's owner, ACL and limits, pg_db_role_setting's settings. None
// stored: the defaults. OID 0: the settings of every database (ALTER ROLE
// ALL SET, ALTER ROLE r SET's are the role's own: Role::config).
struct DbAttrs {
    uint32_t datoid{};
    uint64_t owner{};                     // a role's RID (0 the bootstrap superuser)
    std::shared_ptr<const Acl> acl;       // none: acl_default('d', owner)
    int32_t connlimit{-1};
    bool allowconn{true}, istemplate{};
    std::vector<std::string> config;      // ALTER DATABASE SET's "name=value"
    std::map<uint64_t, std::vector<std::string>> role_config;   // ALTER ROLE r IN DATABASE SET's, by r's RID
    uint64_t rid{};                       // its object's (0: none stored)
    bool is_default() const noexcept
    {
        return !owner && !acl && connlimit == -1 && allowconn && !istemplate && config.empty() && role_config.empty();
    }
};

using DbAttrsP = std::shared_ptr<const DbAttrs>;

// CL5: a database as an object of owner_of, acl_of, set_owner, set_acl
// (GRANT ON DATABASE, DROP OWNED, REASSIGN OWNED): its OID in a range no
// object's RID reaches (below TempBase).
inline constexpr uint64_t DbRidBase = uint64_t(1) << 47;

// CL7 (docs/msqld-cluster-design.md, C6): PostgreSQL 17's predefined roles,
// every catalog's (the cluster's; the embedded engine's own), NOLOGIN, at
// PostgreSQL's OIDs; their RIDs in a range no object's RID reaches (below
// DbRidBase). Only their members are stored (an object of kind
// "predefrole" when there are any).
inline constexpr uint64_t PredefRidBase = uint64_t(1) << 46;

constexpr uint64_t predef_rid(uint32_t pg_oid) noexcept { return PredefRidBase | pg_oid; }

constexpr bool is_predef_rid(uint64_t rid) noexcept { return (rid >> 32) == (PredefRidBase >> 32); }

struct PredefinedRole {
    std::string_view name;
    uint32_t oid;
};

inline constexpr PredefinedRole PredefinedRoles[] = {
    {"pg_database_owner", 6171},       {"pg_read_all_data", 6181},        {"pg_write_all_data", 6182},
    {"pg_monitor", 3373},              {"pg_read_all_settings", 3374},    {"pg_read_all_stats", 3375},
    {"pg_stat_scan_tables", 3377},     {"pg_read_server_files", 4569},    {"pg_write_server_files", 4570},
    {"pg_execute_server_program", 4571}, {"pg_signal_backend", 4200},     {"pg_checkpoint", 4544},
    {"pg_maintain", 6337},             {"pg_use_reserved_connections", 4550}, {"pg_create_subscription", 6304},
    // PostgreSQL 18's (H-R15): no autovacuum workers here, no effect.
    {"pg_signal_autovacuum_worker", 6392},
};

inline constexpr uint64_t PgDatabaseOwner = predef_rid(6171), PgReadAllData = predef_rid(6181), PgWriteAllData = predef_rid(6182),
    PgMonitor = predef_rid(3373), PgReadAllSettings = predef_rid(3374), PgReadAllStats = predef_rid(3375),
    PgStatScanTables = predef_rid(3377), PgReadServerFiles = predef_rid(4569), PgWriteServerFiles = predef_rid(4570),
    PgExecuteServerProgram = predef_rid(4571), PgSignalBackend = predef_rid(4200), PgCheckpoint = predef_rid(4544),
    PgMaintain = predef_rid(6337);

// The predefined role of the name (none: nullptr).
const PredefinedRole* predefined_role(std::string_view name) noexcept;

const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept;

constexpr uint64_t db_rid(uint32_t datoid) noexcept { return DbRidBase | datoid; }

constexpr bool is_db_rid(uint64_t rid) noexcept { return (rid >> 32) == (DbRidBase >> 32); }

struct View {
    std::string name;
    uint64_t schema{};               // its schema's OID
    std::vector<std::string> cols;
    QueryH query;   // M4 B3f2: an L2 query, as mv_query
    std::string sql;                 // its relations qualified by their schemas (T-c3)
    uint64_t oid{};                  // its object in the catalog (T7)
    // M3 Q3 (docs/sql-stored-queries-design.md): its query as an L3 tree, the objects
    // it names by RID; `query` is made from it, and `sql`'s query printed from it after
    // a rename.
    std::shared_ptr<const logos::writ::WritCtr> def;
    // M3 Q5: the text its tree printed when last read (made at CREATE and at the open):
    // a reread rewrites `sql` only when it changes (a rename of a name it uses).
    std::string def_text;
    std::vector<Trigger> triggers;   // F5: INSTEAD OF and statement triggers, by name
    // H-R5: its options (WITH, ALTER VIEW SET): security_barrier,
    // security_invoker, as written (pg_class.reloptions); its SQL's.
    std::vector<std::pair<std::string, std::string>> options;
    // security_invoker: its relations read with the reader's privileges
    // (and policies), not its owner's.
    bool security_invoker() const
    {
        for (const auto& [n, v]: options) {
            if (n != "security_invoker") continue;
            std::string w = v;
            for (auto& c: w) c = char(std::tolower(uint8_t(c)));
            return w == "true" || w == "on" || w == "yes" || w == "1" || w == "t" || w == "y";
        }
        return false;
    }
};

// A sequence's definition (docs/sql-sequences-design.md, SQ1): the catalog's,
// transactional as a table's. Its state (last_value, is_called) is not: the
// store's sessions share it (Storage::nextval).
struct Sequence {
    std::string name;
    uint64_t schema{};               // its schema's OID
    uint64_t oid{};                  // its object in the catalog
    uint64_t ctr{};                  // its state's heap: one row
    TypeId type{TypeId::int8};       // int2, int4 or int8
    int64_t increment{1};
    int64_t min{1};
    int64_t max{INT64_MAX};
    int64_t start{1};
    int64_t cache{1};
    bool cycle{};
    std::string sql;                 // its CREATE SEQUENCE, every option written
    // SQ2 (docs/sql-sequences-design.md, section 5): OWNED BY, the table's
    // object RID and the column's attnum (0: none); the columns whose
    // default is nextval of it (a load makes their defaults again with its
    // name now: a rename of it changes them, PostgreSQL's by OID).
    uint64_t owner{};
    int16_t owner_col{};
    std::vector<std::pair<uint64_t, int16_t>> defaults;
    // SQ3: the owner column's identity sequence (PostgreSQL's internal
    // dependency): dropped with it only; its object's `owner` has a third
    // element 1.
    bool identity{};
};

// What pg_*_size counts: the heap, the indexes, both.
enum class RelPart: uint8_t { heap, indexes, total, table, large_count };

using BExprP = std::shared_ptr<BExpr>;

// docs/sql-functions-design.md: a user-defined function or procedure, as
// the catalog has it (made again from `sql` at a load).
struct Function {
    struct Arg {
        std::string name;              // empty: none
        char mode{'i'};                // 'i' IN, 'o' OUT, 'b' INOUT, 'v' VARIADIC
        SqlType type;
        std::string type_name;         // as PostgreSQL names it (format_type)
        std::string def_sql;           // its DEFAULT's text; empty: none
        ExprH def_expr;                // S9: the DEFAULT, its calls by their functions' RIDs
        uint64_t rowtype{};            // a table's row type: the table's RID
        uint64_t domain{};             // G3b: a domain's RID (`type` its base's)
        // F7: a polymorphic pseudo-type ('e' anyelement, 'a' anyarray, 'n'
        // anynonarray, 'c' anycompatible, 'A' anycompatiblearray, 'N'
        // anycompatiblenonarray, '*' "any"); `type` unknown until specialized.
        char poly{};
    };
    std::string name;
    uint64_t schema{};                 // its schema's OID
    uint64_t oid{};                    // its object in the catalog (RID)
    char kind{'f'};                    // 'f' function, 'p' procedure
    std::vector<Arg> args;             // every argument, OUT ones too
    // The result: a type (`ret`), void, a record of columns (RETURNS TABLE, OUT
    // arguments, a table's row type: `cols`), each SETOF or not.
    SqlType ret;
    std::string ret_name;              // the result type's name (format_type)
    bool ret_void{};
    bool setof{};
    bool returns_table{};
    bool trigger{};                    // RETURNS trigger (F5): `ret` an anonymous record
    uint64_t ret_rowtype{};            // RETURNS [SETOF] t: the table's RID (its columns `cols`)
    uint64_t ret_domain{};             // G3b: RETURNS a domain: its RID (`ret` its base type)
    char ret_poly{};                   // F7: a polymorphic result (Arg::poly's codes)
    // F7: a specialization of a polymorphic function for a call's types (its
    // types concrete): the two families' types and their key (empty: none).
    std::string poly_key;
    SqlType poly_elem, poly_common;
    mutable const void* pl_key{};      // its PL/pgSQL caches' key, found at its first call
    // PB1 (docs/sql-pgboss-design.md): a function returning record specialized
    // to a call's column definition list (`cols` the list's).
    bool col_defs{};
    bool polymorphic() const noexcept
    {
        if (ret_poly) return true;
        for (const auto& a: args) {
            if (a.poly) return true;
        }
        return false;
    }
    // The VARIADIC input's element type (none: not variadic).
    const Arg* variadic() const noexcept
    {
        for (const auto& a: args) {
            if (a.mode == 'v') return &a;
        }
        return nullptr;
    }
    std::vector<std::pair<std::string, SqlType>> cols;
    std::string language;              // "sql", "plpgsql", "c"
    std::string body;                  // its text; c: the registry's name
    char body_kind{};                  // 0: AS 'body'; 'r': RETURN expr (body: expr); 'a': BEGIN ATOMIC (body: statements)
    bool window{};                     // WINDOW (refused at CREATE: not supported)
    // A PL/pgSQL body parsed (at CREATE and at load).
    std::shared_ptr<const plpgsql::Function> pl;
    // S9: a trigger's WHEN: the body's one expression as a SELECT, its calls by RID.
    StmtP condition;
    // LANGUAGE c, internal: its registration (null: the program has none of
    // that name; a call is then 42883).
    const NativeFunction* native{};
    // An SQL-standard body's objects (tables, views, sequences, functions: RIDs),
    // PostgreSQL's dependencies of prosqlbody.
    std::vector<uint64_t> refs;
    char volatility{'v'};              // 'i', 's', 'v'
    bool strict{};
    bool definer{};
    bool leakproof{};
    char parallel{'u'};                // 's', 'r', 'u'
    double cost{100}, rows{0};
    std::vector<std::pair<std::string, std::string>> config;   // SET name = value
    std::string sql;                   // its CREATE, canonical
    // M3 Q5 (docs/sql-stored-queries-design.md): an SQL-standard body as an L3 FuncBody,
    // the objects it names by RID; `body` printed from it after a rename (`def_text`:
    // the text it printed when last read). Null: none (a quoted body, a
    // polymorphic function's, one the tree does not hold).
    std::shared_ptr<const logos::writ::WritCtr> def;
    std::string def_text;

    // The IN, INOUT and VARIADIC arguments (a procedure's OUT ones too): a call's.
    // Its signature's (proargtypes'): IN, INOUT, VARIADIC.
    std::vector<const Arg*> inputs() const
    {
        std::vector<const Arg*> r;
        for (const auto& a: args) {
            if (a.mode == 't' || a.mode == 'o') continue;
            r.push_back(&a);
        }
        return r;
    }
    // A call's: a procedure's OUT arguments too (PostgreSQL 14's CALL; they
    // are not evaluated, their body's parameters are null).
    std::vector<const Arg*> call_args() const
    {
        std::vector<const Arg*> r;
        for (const auto& a: args) {
            if (a.mode == 't' || (a.mode == 'o' && kind != 'p')) continue;
            r.push_back(&a);
        }
        return r;
    }
    // A record of columns: TABLE, OUT arguments, a row type.
    bool returns_record() const noexcept { return !cols.empty(); }
    // The tables whose row types it takes or gives (its dependencies).
    std::vector<uint64_t> rowtypes() const
    {
        std::vector<uint64_t> r;
        if (ret_rowtype) r.push_back(ret_rowtype);
        for (const auto& a: args) {
            if (a.rowtype && std::ranges::find(r, a.rowtype) == r.end()) r.push_back(a.rowtype);
        }
        return r;
    }
};

using FunctionP = std::shared_ptr<const Function>;

// A relation of the table model (3.2) attached by name (6.5, R3): read by queries
// as a table, through its access patterns.
struct External {
    std::string name;
    std::shared_ptr<const tables::Relation> rel;
    std::vector<SqlType> types;
    std::vector<std::string> cols;
};

// P1b (docs/sql-fts-extensions-design.md): a partitioned table's tree, made
// from the catalog (the table's PARTITION BY, its partitions' views) and kept
// while the catalog does not change (Storage::part_trees_).
struct PartKey {
    int col{-1};               // a column of the root table's row; -1: `expr`
    std::string name;          // the column's
    ExprH expr;                // an expression's, as written
    BExprP bound;              // `expr` bound over the root table's row
    SqlType type;
    std::string collation;     // its COLLATE's as written; empty: the column's or type's
    std::string opclass;
};

// A bound's value: 'v' a value (`null` NULL), 'n' MINVALUE, 'x' MAXVALUE; its
// ordered bytes (dense::key_append) and its value's text.
struct PartDatum {
    char kind{'v'};
    bool null{};
    Value value;               // in the tree's pool
    std::string bytes;
    std::string text;
};

struct PartChild {
    uint64_t oid{};            // the partition's object
    std::string key;           // its rel key
    char kind{};               // 'l' 'r' 'h' 'd' (PartBoundDef's)
    std::vector<PartDatum> values, lower, upper;
    int64_t modulus{}, remainder{};
    std::shared_ptr<const PartNode> sub;   // a partitioned partition's
};

struct PartNode {
    uint64_t oid{};            // the partitioned relation's object
    std::string key;
    char strategy{};           // 'l' 'r' 'h'
    std::vector<PartKey> keys;
    std::vector<PartChild> children;
    std::unordered_map<std::string, size_t> list;   // LIST: a value's bytes: its child
    // LIST of an integer key: a value's child by the value (a row's lookup with
    // no key bytes made: a third of a leaf's scan).
    std::unordered_map<int64_t, size_t> list_ints;
    bool int_list{};
    int list_null{-1};
    int def{-1};               // the DEFAULT partition's child
    std::vector<size_t> ranges;   // RANGE: the children by their lower bounds
    std::vector<int> hash;        // HASH: a remainder of the greatest modulus: its child, -1 none
    // P1e: the children in PostgreSQL's partition-bound order (partdesc's:
    // an Append's): RANGE by lower bound, LIST by least value then the
    // NULL's, HASH by modulus and remainder; the DEFAULT last.
    std::vector<size_t> order;
};

// P1c1: a leaf's NOT NULLs and CHECKs (its table's: its own and its
// parents'), bound over its row (the root's columns), for a row written
// through a partitioned table.
struct PartRel {
    std::string name;                 // its relation's (a leaf's errors name it)
    std::string key;                  // its rel key
    std::vector<uint8_t> not_null;    // by column
    // The CHECKs, by name.
    std::vector<std::pair<std::string, std::shared_ptr<BExpr>>> checks;
    std::shared_ptr<Table> table;     // P1e: the leaf's table (the tree's catalog version's)
    uint32_t tag{};                   // its RIDs' tag (part_rid)
};

struct PartTree {
    std::shared_ptr<const PartNode> root;
    std::unordered_map<uint64_t, PartRel> rels;   // a leaf's
    // P1e: the leaves in PostgreSQL's order (the nodes' `order`, depth
    // first): a partitioned relation's are a span of them.
    std::vector<uint64_t> leaves;
    std::unordered_map<uint64_t, uint32_t> tags;                        // a leaf's object: its tag
    std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> spans;  // a partitioned relation's: its leaves [first, last)
    // A partition's object: its node's parent node, its index among the children.
    std::unordered_map<uint64_t, std::pair<const PartNode*, size_t>> parent;
    // A partitioned relation's object: its node.
    std::unordered_map<uint64_t, const PartNode*> nodes;
    std::shared_ptr<TextPool> pool;   // the bound key expressions'
    // E4: a partition of another column order than the root's: its column i
    // is the root's column orders[oid][i] (by attnum). Absent: the root's.
    std::unordered_map<uint64_t, std::vector<int>> orders;
    std::unordered_map<uint64_t, std::vector<int>> inverse;   // a root column's position in it (-1: none)
    size_t root_cols{};   // the root's columns
};

// E4: a row of relation `from` of a tree as a row of relation `to`: out[i] =
// in[map[i]]; empty: the same order (the row passed as it is).
struct ColMap {
    std::vector<int> at;
    bool same() const noexcept { return at.empty(); }
    void apply(RowRef in, Row& out) const
    {
        out.resize(at.size());
        for (size_t i = 0; i < at.size(); i++) out[i] = at[i] >= 0 ? in[size_t(at[i])] : Value{};
    }
    // A `used` vector (a column read, by position) of `to` as `from`'s.
    std::vector<uint8_t> used_from(const std::vector<uint8_t>& used, size_t from_cols) const
    {
        std::vector<uint8_t> r(from_cols);
        for (size_t i = 0; i < at.size() && i < used.size(); i++) {
            if (used[i] && at[i] >= 0) r[size_t(at[i])] = 1;
        }
        return r;
    }
};

ColMap col_map(const PartTree& tree, uint64_t from, uint64_t to);

// E4: `row` of relation `from` as relation `to`'s (`row` itself when the
// orders are one; else `scratch` filled). The root's: tree.root->oid.
const Row& rel_row(const PartTree& tree, uint64_t from, uint64_t to, const Row& row, Row& scratch);

// FTS3: the text search objects a storage's statements see (its catalog's and
// the built-ins), lib/ts_catalog.cpp.
class StorageTsObjects final: public tsearch::Objects {
public:
    explicit StorageTsObjects(const SessionCatalog& st) noexcept: st_(st) {}
    std::shared_ptr<const tsearch::Object> object(char kind, uint32_t oid) const override;
    std::optional<uint32_t> oid_of(char kind, std::string_view schema, std::string_view name) const override;
    std::string shown(char kind, uint32_t oid) const override;
    bool schema_exists(std::string_view name) const override;
    std::string schema_name(uint64_t schema) const override;

private:
    const SessionCatalog& st_;
};

constexpr uint64_t FirstCtr = 4;

// PostgreSQL's FirstNormalObjectId: the OIDs below are the system's.
constexpr uint32_t FirstNormalOid = 16384;

const std::map<std::string, RoleP, std::less<>>& predefined_roles_map();

// The numbers of a session's temporary relations: their objects' RIDs and
// their containers' are from here on (a database's never reach it), so a
// number says which store has it.
constexpr uint64_t TempBase = uint64_t(1) << 48;

constexpr bool temp_id(uint64_t n) noexcept { return n >= TempBase; }

struct Catalog {
    std::map<std::string, std::shared_ptr<Table>, std::less<>> tables;
    std::map<std::string, Index, std::less<>> indexes;
    std::map<std::string, View, std::less<>> views;
    std::map<std::string, uint64_t, std::less<>> schemas;   // name: OID
    std::map<std::string, std::shared_ptr<const Sequence>, std::less<>> sequences;
    std::map<uint64_t, std::shared_ptr<const Function>> functions;   // by RID (docs/sql-functions-design.md)
    std::map<std::string, std::shared_ptr<const UserType>, std::less<>> types;   // G3: by rel_key
    std::map<std::string, std::shared_ptr<const UserCollation>, std::less<>> collations;   // G15: by rel_key
    std::map<uint64_t, std::shared_ptr<const tsearch::Object>> ts_objects;   // FTS3: text search's, by RID
    std::map<std::string, std::shared_ptr<const Extension>, std::less<>> extensions;   // E1: by name
    // SV1: foreign servers by name; the user mappings by (server's RID, role's RID);
    // the wrapper hrpc's object (0: none, nobody has given a right on it or a comment).
    std::map<std::string, std::shared_ptr<const ForeignServer>, std::less<>> servers;
    std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<const UserMapping>> user_mappings;
    uint64_t wrapper{};
    std::map<std::string, RoleP, std::less<>> roles{predefined_roles_map()};   // G7: by name (CL7: the predefined first)
    std::map<std::string, uint64_t, std::less<>> predef_objs;   // CL7: a predefined role's stored members' object
    std::map<uint32_t, DbAttrsP> dbattrs;               // CL5: by the database's OID
    std::unordered_map<uint64_t, uint64_t> owners;      // G7: an object's RID: its owner's (none: 0)
    std::unordered_map<uint64_t, std::shared_ptr<const Acl>> acls;   // G7b: an object's RID: its ACL (none: defaults)
    std::vector<DefaultAcl> default_acls;                // G7b: the database object's
    std::unordered_map<uint64_t, std::shared_ptr<const ObjectComments>> comments;   // G10: an object's RID: its comments
    uint64_t next_ctr{FirstCtr};
    // PostgreSQL's OIDs: the objects' (their documents'); their keys' (row
    // types, constraints, defaults: given at the commit that made them,
    // kept in their relation's document; series 6 R1).
    std::unordered_map<uint64_t, uint32_t> pg_of;   // RID: OID
    std::unordered_map<uint32_t, uint64_t> rid_of;
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t> key_oids;   // (relation's RID, kind, name)
    std::unordered_set<uint32_t> key_oid_set;
    uint32_t next_pg{FirstNormalOid};
    uint32_t written_next_pg{};   // the database object's: next_pg as the snapshot has it
    uint32_t database_oid{};      // the database object's datoid (D2); 0: 5
    UUID twophase;                // CL3: the database object's last two-phase decision recorded
    int64_t compared{};           // the database object's: when its copies were last to be compared, 0: never
    std::string superuser;        // CL4: a cluster's bootstrap superuser's name (its database object's)
    bool ctype_utf8{};            // L1: the database object's locale C.UTF-8 (Unicode's classes and case)
    // The version's number (Shared::generation when it was published): a
    // session takes the two together (P3.2: a session made on another thread
    // while a version was published took the new version with the old
    // number, and its next write failed with 40001).
    uint64_t generation{};
};

// A session's temporary relations (docs/sql-temp-tables-design.md): their
// schema, made on the first, and the ON COMMIT actions of its tables. They
// are in the session's store (docs/session-store-design.md, SS-2), which
// goes with the last holder of this.
struct TempSchema {
    std::string name;   // pg_temp_N; empty until made
    std::shared_ptr<SessionStore> store;
    enum class OnCommit: uint8_t { delete_rows, drop };
    struct Action {
        OnCommit what;
        uint64_t rid;   // the table's: one made again under the name has none
    };
    std::map<std::string, Action, std::less<>> on_commit;   // by the table's key
};

// What a session reads the catalog by: the published version it took, the
// transaction's draft, the temporary part, the cluster's catalog (roles), the
// foreign relations, the search path and the user. Every read of the catalog
// is here; the store (Storage) writes the draft, publishes it at a commit and
// sets the rest (docs/sql-catalog-split-design.md, 2.2).
class SessionCatalog: public TypeScope {
public:
    SessionCatalog() = default;
    // ts_view_ refers to the object: not copied, not moved.
    SessionCatalog(const SessionCatalog&) = delete;
    SessionCatalog& operator=(const SessionCatalog&) = delete;

    // The catalog the session reads: a published version (P2), or the
    // transaction's draft once it changed the catalog: the version's maps
    // copied, its tables shared until one is changed (wtable).
    std::shared_ptr<const Catalog> cat_ = std::make_shared<const Catalog>();
    std::shared_ptr<Catalog> draft_;
    // The published version taken (SS-2): cat_ is it with the session's
    // temporary part, or it.
    std::shared_ptr<const Catalog> pub_ = cat_;
    const Catalog& cat() const noexcept { return draft_ ? *draft_ : *cat_; }
    std::vector<std::string> path{"$user", "public"};
    std::shared_ptr<TempSchema> temp_;   // the session's temporary schema
    const std::map<std::string, std::string>* settings{};
    // The relations attached (the database's, shared by its sessions).
    const std::map<std::string, std::shared_ptr<const External>, std::less<>>* externals{};
    // CL: the cluster's system database's catalog (roles, databases); none:
    // this is a cluster's, or a database alone.
    const SessionCatalog* cluster{};
    // The OID of a relation's thing that has none yet (key_pg_oid): the
    // store's, given for the session.
    std::function<uint32_t(uint64_t rel, char kind, std::string_view name)> key_oid_fallback;

    // "$user": the session's user (PostgreSQL's: a schema of the user's name, when there is one).
    std::string user() const;
    // The schemas searched: pg_catalog first unless the path names it, then
    // the path's that exist ("$user": the schema of the user's name).
    // The session's temporary schema is searched first (PostgreSQL's, for
    // relations) unless the path names pg_temp.
    std::vector<uint64_t> path_oids() const;
    bool relation_exists(std::string_view key) const;
    // The table's index containers: (container, columns; a derived index's
    // (G10) its Index, its keys computed).
    struct IxCols {
        uint64_t first{};
        std::vector<int> second;
        const Index* ix{};
    };
    std::vector<IxCols> index_cols(const Table& t) const;

    uint32_t database_oid() const noexcept;
    // L1: the database's locale C.UTF-8 (else C); set outside a transaction.
    bool ctype_utf8() const noexcept;
    std::shared_ptr<Table> table(std::string_view key) const;
    // A table's UNIQUE or PRIMARY KEY of that name in the schema (its index
    // is a relation of the name; Q-R7).
    bool key_named(uint64_t schema, std::string_view name) const;
    const View* view(std::string_view key) const;
    std::shared_ptr<const External> external(std::string_view key) const;
    // The catalog as it is, for pg_catalog's and information_schema's
    // relations (T-c4); valid while the catalog does not change.
    struct Contents {
        std::vector<std::pair<std::string, uint64_t>> schemas;   // name, OID
        std::vector<std::shared_ptr<const Table>> tables;
        std::vector<const View*> views;
        std::vector<const Index*> indexes;
        std::vector<std::pair<uint64_t, std::shared_ptr<const External>>> externals;   // schema, relation
        std::vector<std::shared_ptr<const Sequence>> sequences;
        std::vector<FunctionP> functions;   // docs/sql-functions-design.md
        std::vector<std::shared_ptr<const UserType>> types;   // G3
    };
    Contents contents() const;
    const Index* index(std::string_view key) const;
    // Schemas (T-c3). The search path is the session's (SET search_path), its
    // changes undone by ROLLBACK as PostgreSQL's; pg_catalog is searched
    // first unless the path names it.
    std::optional<uint64_t> schema_oid(std::string_view name) const;
    std::string schema_name(uint64_t oid) const;
    // User types (docs/sql-pg-gaps-design.md, G3). TypeScope's: by the search
    // path (`schema` empty) or in the schema.
    std::optional<SqlType> user_type(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserType> user_type_named(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserType> user_type_def(std::string_view schema, std::string_view name) const override;
    std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const;
    std::shared_ptr<const UserType> user_type_in(uint64_t schema, std::string_view name) const;
    std::shared_ptr<const UserType> user_type_of_pg_oid(uint32_t oid) const;
    // The type of a PostgreSQL OID: a built-in one's, a user type's or its array's.
    std::optional<SqlType> type_of_pg_oid(uint32_t oid) const;
    std::vector<std::shared_ptr<const UserType>> user_types() const;
    // G15: user collations, by the search path (`schema` empty) or in the schema.
    std::optional<uint16_t> user_collation(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserCollation> user_collation_named(std::string_view schema, std::string_view name) const;
    std::shared_ptr<const UserCollation> user_collation_by_rid(uint64_t rid) const;
    std::vector<std::shared_ptr<const UserCollation>> user_collations() const;
    // FTS3 (docs/sql-fts-extensions-design.md): text search's objects of the
    // database (lib/types/ts_objects.hpp; kinds 'p', 't', 'd', 'c'): one of `kind` in
    // `schema` by name, by RID, all of a kind (by RID). A new one (`o->rid` 0:
    // made, its rid and oid set; its owner the creator's for a dictionary and a
    // configuration) or one written anew (its rid's: name, schema, definition);
    // one dropped (its comment too).
    std::shared_ptr<const tsearch::Object> ts_object(char kind, uint64_t schema, std::string_view name) const;
    std::shared_ptr<const tsearch::Object> ts_object_by_rid(uint64_t rid) const;
    std::vector<std::shared_ptr<const tsearch::Object>> ts_objects(char kind) const;
    // The objects the storage's statements see.
    const tsearch::Objects& ts() const noexcept { return ts_view_; }
    // E1 (docs/sql-fts-extensions-design.md): the built-in extensions turned
    // on in the database, by name (CREATE EXTENSION).
    std::shared_ptr<const Extension> extension(std::string_view name) const;
    std::vector<std::shared_ptr<const Extension>> extensions() const;
    // SV1 (docs/reeve-services-design.md, 2): the services' foreign servers; the mappings
    // of one, everyone's (AclPublic) the last; the wrapper hrpc's object (0: none yet,
    // its rights are the defaults). (catalog/services.cpp)
    std::shared_ptr<const ForeignServer> server(std::string_view name) const;
    std::shared_ptr<const ForeignServer> server_by_rid(uint64_t rid) const;
    std::vector<std::shared_ptr<const ForeignServer>> servers() const;
    std::shared_ptr<const UserMapping> user_mapping(uint64_t server, uint64_t role) const;
    std::vector<std::shared_ptr<const UserMapping>> user_mappings(uint64_t server) const;
    uint64_t wrapper() const noexcept;
    // PostgreSQL's OIDs (docs/sql-pg-compat-design.md, P4): an object's, 32
    // bits, apart from its RID (the catalog's key, the `oid` members here). 0: none.
    uint32_t pg_oid(uint64_t rid) const;
    std::optional<uint64_t> rid_of_pg_oid(uint32_t oid) const;
    // The OID of a thing of a relation that has no object of its own: given on
    // the first ask, for the session. `kind`: 'i' a unique key's index (a
    // clustered table's primary key, a key of several columns), 'c' a
    // constraint, 'd' a column's default, 't' the row type, 'a' its array.
    uint32_t key_pg_oid(uint64_t rel, char kind, std::string_view name = {}) const;
    // The key of `schema.name`, or of `name` by the search path; empty: none.
    std::string resolve(std::string_view schema, std::string_view name) const;
    // The schemas an unqualified name is looked up in, in order (pg_catalog first
    // unless the path names it).
    std::vector<uint64_t> search_schema_oids() const;
    // X1 (docs/sql-fts-extensions-design.md 8): a function's or a procedure's: the
    // path without the session's temporary schema, which is never searched for
    // them (PostgreSQL's; a pg_temp function is called qualified).
    std::vector<uint64_t> function_schema_oids() const;
    // A relation's name as PostgreSQL's messages show it: qualified when written so.
    static std::string shown(std::string_view schema, std::string_view name);
    // The schema a relation is made in: the named one, or the first of the
    // search path that exists (3F000 when none).
    Expected<uint64_t> creation_schema(std::string_view schema) const;
    // The keys of a schema's tables and views.
    std::vector<std::string> relations_in(uint64_t schema) const;
    const std::vector<std::string>& search_path() const noexcept;
    // The session's temporary schema (null: none yet). Its schema is searched
    // first for relations, unless the path names pg_temp; `pg_temp` names it.
    const std::shared_ptr<TempSchema>& temp() const noexcept;
    // The relation of `key` (a table, view, index or sequence) is the
    // session's temporary one: in its store (docs/session-store-design.md, SS-2).
    bool temporary(std::string_view key) const;
    // A schema of temporary relations: the session's or another's.
    static bool is_temp_schema(std::string_view name) noexcept { return name.starts_with("pg_temp_"); }
    // Another session's temporary schema.
    bool other_temp(std::string_view schema) const noexcept;
    // G7: roles, by name (the catalog's), and owners. An object's owner is a
    // role's RID, 0 the bootstrap superuser (an object without one); the
    // objects made take the creator's (set_creator, the current user's).
    RoleP role(std::string_view name) const;
    RoleP role_by_rid(uint64_t rid) const;
    std::vector<RoleP> roles() const;
    bool has_roles() const noexcept;
    // CL8 (docs/msqld-cluster-design.md, section 5): a joined database's own
    // roles and attributes, read past the cluster (its file's from before it
    // was joined): its roles but the predefined ones with no members stored;
    // the objects' owners (RID, owner's RID); the own roles' and attributes'
    // objects removed (taken into the cluster).
    std::vector<RoleP> own_roles() const;
    std::vector<DbAttrsP> own_db_attrs() const;
    std::vector<std::pair<uint64_t, uint64_t>> owners() const;
    bool has_cluster() const noexcept;
    // Whether this database's last commit recorded `mark` as its two-phase
    // decision (the resolver's question; the mark's high half is the
    // database's OID, database_oid()).
    bool decided(const UUID& mark) const;
    std::string cluster_superuser() const;
    // CL5: a role's PostgreSQL OID (10: the bootstrap superuser's, RID 0)
    // and the role of one (none: 10, or no role): the cluster's catalog's
    // when there is one (a role's RID is the cluster's object's, not this
    // database's: pg_oid would read another object's).
    uint32_t role_oid(uint64_t rid) const;
    RoleP role_of_oid(uint32_t oid) const;
    // The bootstrap superuser's name (RID 0): the cluster's; without one the
    // login user's unless a role has that name ("postgres" then; R1).
    std::string bootstrap_name(std::string_view login) const;
    // CL5: a database's attributes (nullptr: the defaults), the cluster's
    // when there is one; all of them; set (the defaults: removed).
    DbAttrsP db_attrs(uint32_t datoid) const;
    std::vector<DbAttrsP> all_db_attrs() const;
    // An object's owner and ACL; a database's (db_rid) its attributes'.
    uint64_t owner_of(uint64_t rid) const;
    // The objects a role owns (their RIDs).
    std::vector<uint64_t> owned_by(uint64_t role) const;
    // G7b: an object's privileges (none: its defaults and no column's; RID 1
    // the database's); the objects with ACLs; the default privileges. An
    // object made gets the defaults' ACL of its owner (and schema).
    std::shared_ptr<const Acl> acl_of(uint64_t rid) const;
    // The comments: of this database's objects; of the roles (the cluster's, whose RIDs may
    // be objects' here).
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> comments() const;
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> role_comments() const;
    std::vector<uint64_t> acl_objects() const;
    const std::vector<DefaultAcl>& default_acls() const;
    // FK1: the foreign keys that reference the table of RID `parent`: their
    // tables (a pointer into each: the table's fkeys).
    // The foreign keys referencing the table `parent` (P1c4a: not a partition's clones).
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> referencing(uint64_t parent) const;
    // Sequences (docs/sql-sequences-design.md). The definition is the
    // catalog's; the state is a row of the sequence's heap: both the
    // snapshot's, committed and rolled back with the transaction (S2).
    std::shared_ptr<const Sequence> sequence(std::string_view key) const;
    // The sequence of a PostgreSQL OID (regclass); null when it is none.
    std::shared_ptr<const Sequence> sequence_of_pg_oid(uint32_t oid) const;
    // Functions (docs/sql-functions-design.md): their objects, kept by RID.
    // The functions named `name` (empty: any) in schema `schema` (0: every schema).
    std::vector<FunctionP> functions(uint64_t schema, std::string_view name) const;
    FunctionP function(uint64_t rid) const;
    FunctionP function_of_pg_oid(uint32_t oid) const;
    // The table of an object RID (an owner's); null when none.
    std::shared_ptr<const Table> table_of_rid(uint64_t oid) const;
    // An object of the session's store (temporary).
    static bool is_temp_id(uint64_t rid) noexcept;
    // A table's indexes: (container, columns), the unique keys' first.
    std::vector<std::pair<uint64_t, std::vector<int>>> indexes_of(const Table& t);

private:
    StorageTsObjects ts_view_{*this};
public:
    // What the session gives binding (the store's, set around a statement):
    // the function body being bound, its parameters' names (none: not in
    // one); the running statement's notices (N-R2: what binding its text
    // says, PostgreSQL's parse analysis: an empty tsquery literal's NOTICE;
    // none outside a statement's execution).
    const ParamScope* param_scope{};
    // The statement's texts that see no WITH from outside them (Reeve's captured queries);
    // none: it has no such texts.
    const ClosedTexts* closed_texts{};
    std::vector<Notice>* bind_notices{};
    // The catalog's version: a change of it bumps it (the store's), and what
    // was made of an older one is made again (plans bound before rebind, the
    // caches here).
    uint64_t version{1};
    // P1b: the partition trees made at `version` (partition_tree's cache).
    struct PartTrees {
        uint64_t version{};
        std::unordered_map<uint64_t, std::shared_ptr<const PartTree>> by_oid;
    };
    mutable PartTrees part_trees;
    // The catalog relations' derived lookups (catalog_relations.cpp), of one
    // version (Q-R19: rebuilt at each call, a query over pg_class quadratic).
    mutable std::shared_ptr<void> relations_cache;
};

// What an engine asks of a store (docs/sql-catalog-split-design.md, 2.3):
// the session's catalog, and through virtual calls the rows, the sequences,
// the branches and the work space. Storage is one; an engine (sql-exec,
// sql-analyze) reaches a store only through this.
class StoreAccess {
public:
    // The session whose statement runs (an EngineSession's, while it is): the calls of
    // user functions in what the store computes itself (an expression index's keys).
    // None: a store without a session's statement (Datalog's, a load).
    Session* calls_session{};
    // A bench of actors: what is run is a step's, which a replay makes again (docs/reeve-actors-design.md, 3).
    bool in_step{};
    struct SeqValue {
        int64_t last{};
        bool called{};
    };
    // The session's catalog: every read of the catalog is its.
    const SessionCatalog& catalog() const noexcept { return *catalog_; }
    SessionCatalog& catalog() noexcept { return *catalog_; }
    // The catalog's version (SessionCatalog::version): the relations are by
    // key (rel_key), resolve() gives it.
    uint64_t version() const noexcept { return catalog_->version; }

    // Rows. stream: a table's rows as they are read, fn(rowid, row), the
    // row's strings views into its document valid during the call; fn must
    // not write to the table; false from fn stops the scan. `used`: the
    // columns decoded (the others NULL); null: all. `from`: the rows from this
    // row number (0: the first, in the table's order) on.
    virtual Expected<void> stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                                  const std::vector<uint8_t>* used = nullptr, uint64_t from = 0) = 0;
    // The rows of `ids` as stream's (an id not in the table skipped).
    virtual Expected<void> fetch(const Table& t, std::span<const int64_t> ids,
                                 const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                                 const std::vector<uint8_t>* used = nullptr) = 0;
    // The row ids whose columns of the index are `key` (none when a value is NULL).
    virtual Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> key) = 0;
    // The row ids whose leading columns of the index are `eq` and whose next
    // column is within the bounds (nullptr: unbounded; a NULL bound: none).
    virtual Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                                  const Value* hi, bool hi_strict) = 0;
    // The same rows' ids in the index's order (NULLs after the values, equal keys by row id), or from its end: `n` at
    // most at a time, `at` where the last call ended (empty: nothing given yet). None: no more. Without bounds the rows
    // whose next column is NULL are there too.
    virtual Expected<void> index_page(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict, const Value* hi, bool hi_strict,
                                      bool backward, size_t n, std::string& at, std::vector<int64_t>& ids) = 0;
    // GIN (docs/sql-gin-design.md): the table's GIN indexes; the RIDs of the
    // rows having all (any) of the entries, ascending.
    virtual std::vector<GinIndex> gin_indexes_of(const Table& t) = 0;
    virtual Expected<std::vector<int64_t>> gin_lookup(uint64_t ctr, const GinQuery& q) = 0;
    // The rows a table has in the statement's snapshot; a relation's bytes.
    virtual Expected<int64_t> row_count(const Table& t) = 0;
    virtual Expected<int64_t> relation_size(std::string_view key, RelPart part) = 0;
    // An object's kind and name ("table", "t") by its RID; nullopt: none.
    virtual std::optional<std::pair<std::string, std::string>> object_named(uint64_t rid) = 0;

    // Sequences: nextval, setval (`remember`: the session's currval too),
    // the state; the session's currval and lastval.
    virtual Expected<int64_t> nextval(const Sequence& s) = 0;
    virtual Expected<void> setval(const Sequence& s, int64_t v, bool called, bool remember) = 0;
    virtual Expected<SeqValue> sequence_value(const Sequence& s) = 0;
    virtual std::optional<int64_t> currval(uint64_t oid) const = 0;
    virtual std::optional<std::pair<uint64_t, int64_t>> lastval() const = 0;

    // Branches (docs/sql-branches-design.md): the session's branch, the point
    // it reads, the store's file; a branch made, removed, made again.
    virtual const std::string& branch() const noexcept = 0;
    virtual std::optional<std::string> current_point() const = 0;
    virtual const std::string& path() const noexcept = 0;
    // The database's name as a server gave it (empty: the file's).
    virtual const std::string& name() const noexcept = 0;
    virtual Expected<void> create_branch(std::string_view name, std::string_view at) = 0;
    // `close`: a server closes the branch's database, or says that it has sessions (false); none: no server's.
    using CloseBranch = std::function<std::optional<bool>()>;
    virtual Expected<void> delete_branch(std::string_view name, const CloseBranch& close = {}) = 0;
    virtual Expected<void> reset_branch(std::string_view name, std::string_view at, const CloseBranch& close = {}) = 0;
    // The store's branches (memoria_branches).
    struct BranchRow {
        std::string name;
        std::string head;        // the head's point (a snapshot's ID)
        uint64_t sequence{};
        std::string made_from;   // the branch it was made from, and the point
        std::string made_at;
        int64_t time{};          // the head's commit (timestamptz; 0: unknown)
    };
    virtual Expected<std::vector<BranchRow>> branches() = 0;
    // History (BR3): the points (memoria_log: `ancestry`, what the session
    // reads and its ancestors, newest first; memoria_points: all, newest first).
    struct PointRow {
        std::string point, parent, branch;
        uint64_t sequence{};
        int64_t time{};          // timestamptz; 0: unknown
    };
    virtual Expected<std::vector<PointRow>> points(bool ancestry) = 0;

    // What keeps the branch's incremental views (memoria_view_circuit, docs/sql-datalog-views-design.md, 17); none: there is nothing yet
    // since the store was opened.
    struct ViewCircuit {
        uint64_t from_tables{};  // how often it was filled from the tables,
        uint64_t from_state{};   // and taken from what the store has of it
        std::string unused{};    // why the last time it was not
        uint64_t bytes{};        // in memory
        uint64_t stored{}, journal{};            // in the store: runs, and what is added to them
        // docs/sql-views-time-design.md, 2: of the views with now(), a timestamptz each.
        std::optional<int64_t> time{}, next_due{};
        std::string error{};                     // why the last step by the clock was not made
    };
    virtual std::optional<ViewCircuit> view_circuit() const = 0;

    // Work space: a spill's container (docs/session-store-design.md, SS6).
    virtual Expected<std::unique_ptr<SpillCtr>> create_spill() = 0;

protected:
    StoreAccess() = default;
    ~StoreAccess() = default;
    SessionCatalog* catalog_{};   // the implementation's, set when it is made
};

// current_database(), pg_database's: the file's name without its extension, memory in memory.
std::string database_name(const StoreAccess& st);

}   // namespace memoria::sql
