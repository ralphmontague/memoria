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

// M4 B6a, B6e4 (docs/sql-binder-writ-design.md): a parsed statement as its users name it:
// its kind, its text, its place and its L2 item, the families' readers' (stmt_ref.hpp,
// dml_ref.hpp); its handle.

#pragma once

#include <logos/writ/view.hpp>
#include <memoria/sql/kinds.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace memoria::sql {

// A statement's kind, the parse's.
enum class SK: uint8_t {
    select, create_table, drop_table, create_index, drop_index, create_view, drop_view,
    insert, update, delete_, begin, commit, rollback,
    savepoint, rollback_to, release,   // name: the savepoint's
    explain,   // query: its plan as rows of text
    truncate,  // names: the tables
    rename,    // ALTER TABLE | VIEW | INDEX name RENAME TO target: object_kind, name, target
    create_schema,   // name, if_not_exists
    drop_schema,     // names, if_exists, cascade
    set,             // SET name TO values; RESET name, SET name TO DEFAULT: values empty
    show,            // SHOW name
    wait_for,        // WAIT FOR LSN 'place' [WITH (options)]: name, values ("option=value")
    checkpoint,      // CHECKPOINT: the database written to its file
    deallocate,      // DEALLOCATE [PREPARE] name | ALL: name (empty: ALL)
    prepare,         // PREPARE name [(types)] AS statement: name, types, inner
    execute,         // EXECUTE name [(args)]: name, args
    alter_table,     // ALTER TABLE name ADD | DROP | RENAME COLUMN: alter_op, columns (ADD's),
                     // column (DROP's, RENAME's), target (RENAME's), column_if, cascade
    declare_cursor,  // DECLARE name ... CURSOR ... FOR query: name, cursor, query
    fetch,           // FETCH | MOVE [direction] [FROM | IN] name: name, fetch
    close_cursor,    // CLOSE name | ALL: name (empty: ALL)
    maintenance,     // ANALYZE | VACUUM | REINDEX: object_kind ("analyze", ...), names and schemas
                     // (the relations checked; none: all)
    set_constraints, // FK3: SET CONSTRAINTS ALL (object_kind "all") | names (names, schemas); target "deferred" | "immediate"
    set_transaction, // SET TRANSACTION modes: values ("setting=value"); or_replace: SET SESSION CHARACTERISTICS
    discard,         // DISCARD ALL | TEMP | PLANS | SEQUENCES: object_kind ("all", "temp", ...)
    listen,          // LISTEN name
    unlisten,        // UNLISTEN name | *: name (empty: *)
    notify,          // NOTIFY name [, 'payload']: name, values (the payload, or none)
    copy,            // COPY (docs/sql-copy-design.md): copy; a table's schema, name, cols, where;
                     // or inner, the statement whose rows COPY TO writes
    create_sequence, // CREATE [TEMP] SEQUENCE [IF NOT EXISTS] name options: schema, name, temp, seq
    alter_sequence,  // ALTER SEQUENCE [IF EXISTS] name options: schema, name, if_exists, seq
    drop_sequence,   // DROP SEQUENCE: names, schemas, if_exists, cascade
    // Databases (docs/msqld-databases-design.md, D3): a server's.
    create_database, // CREATE DATABASE name [WITH] options: name, db_opts
    drop_database,   // DROP DATABASE [IF EXISTS] name [(FORCE)]: name, if_exists, values (the options' words)
    alter_database,  // ALTER DATABASE name RENAME TO target: name, target
    // Functions (docs/sql-functions-design.md, F1)
    create_function, // CREATE [OR REPLACE] FUNCTION | PROCEDURE: schema, name, or_replace, fn
    drop_function,   // DROP FUNCTION | PROCEDURE | ROUTINE: fn_refs, object_kind, if_exists, cascade
    alter_function,  // ALTER FUNCTION ...: fn_refs[0], object_kind, alter_op ("rename", "schema", "owner",
                     // "options"), target, fn (its options)
    call,            // CALL f(args): call (an EK::func expression)
    do_block,        // DO 'body' [LANGUAGE l]: fn (language, body)
    // Triggers (docs/sql-functions-design.md, F5): the table's schema, name
    create_trigger,  // CREATE [OR REPLACE] TRIGGER: trig, or_replace
    drop_trigger,    // DROP TRIGGER [IF EXISTS] name ON table: column (the trigger), if_exists, cascade
    alter_trigger,   // ALTER TRIGGER name ON table RENAME TO target: column, target
    // User types (docs/sql-pg-gaps-design.md, G3): schema, name
    create_type,     // CREATE TYPE name AS ENUM (labels): object_kind "enum", values (the labels);
                     // CREATE DOMAIN (G3b): object_kind "domain", columns[0] (its base type, NOT NULL, DEFAULT),
                     // checks, values {"null"} when NULL was written
    alter_type,      // ALTER TYPE name ADD VALUE [IF NOT EXISTS] v [BEFORE | AFTER n]: alter_op "add_value",
                     // values {v}, column "before" | "after" (none: ""), target n, if_not_exists;
                     // RENAME VALUE v TO n: alter_op "rename_value", values {v}, target n;
                     // ALTER DOMAIN (G3b): object_kind "domain", alter_op "set_default" (columns[0].default_),
                     // "drop_default", "set_not_null", "drop_not_null", "add" (checks[0], not_valid),
                     // "drop_constraint" (target, if_exists, cascade), "validate" (target),
                     // "rename_constraint" (target, values {new name})
    drop_type,       // DROP TYPE | DOMAIN: object_kind "type" | "domain", names, schemas, if_exists, cascade
    merge,           // G6: MERGE INTO name [alias] USING from[0] ON where merge_whens [RETURNING]
    // Roles (docs/sql-pg-gaps-design.md, G7). A role's name as written; CURRENT_USER,
    // CURRENT_ROLE, SESSION_USER and PUBLIC unquoted: "\x01current_user", "\x01session_user",
    // "\x01public".
    create_role,     // CREATE ROLE | USER | GROUP name options: object_kind ("role", "user", "group"), name, role_opts
    alter_role,      // ALTER ROLE name options: name, role_opts; RENAME TO target; SET / RESET: inner (an SK::set)
    drop_role,       // DROP ROLE [IF EXISTS] names
    grant_role,      // GRANT names TO values [WITH role_opts] [GRANTED BY target]
    revoke_role,     // REVOKE [alter_op ("admin", "inherit", "set") OPTION FOR] names FROM values [GRANTED BY target] [CASCADE]
    alter_owner,     // ALTER object_kind ("table", "view", "sequence", "type", "domain", "schema",
                     // "materialized view", "database", "server") [IF EXISTS] schema.name OWNER TO target
    reassign_owned,  // REASSIGN OWNED BY names TO target
    drop_owned,      // DROP OWNED BY names [CASCADE]
    // G7b: GRANT privs ON object_kind (""/"table", "sequence", "schema", "database", "type", "domain",
    // "language", "server", "wrapper", "function", "procedure", "routine"; "all tables" ... "all routines": IN SCHEMA names)
    // names (schemas) | fn_refs TO values [WITH GRANT OPTION: grant_option] [GRANTED BY target];
    // REVOKE [GRANT OPTION FOR: alter_op "grant option"] ... FROM values [cascade].
    grant_priv,
    revoke_priv,
    // ALTER DEFAULT PRIVILEGES [FOR ROLE names] [IN SCHEMA schemas] inner (a grant_priv | revoke_priv
    // of object_kind "tables", "sequences", "functions", "routines", "types", "schemas").
    alter_default_privs,
    // G10: COMMENT ON object_kind ("table", "column", "index", "view", "sequence", "type",
    // "domain", "schema", "database", "role", "function", "procedure", "routine",
    // "constraint", "trigger") schema.name | names (a column's: its dotted name) | fn_refs
    // [ON table_schema.table (a constraint's, a trigger's; alter_op "domain": a domain's)]
    // IS values[0] (none: NULL).
    comment_on,
    refresh_matview,   // G11: REFRESH MATERIALIZED VIEW [CONCURRENTLY] schema.name [WITH [NO] DATA: no_data]
    // G15: collations. alter_op "create" (CREATE COLLATION [IF NOT EXISTS: if_not_exists]
    // schema.name (options: reloptions, their places option_pos)), "from" (... FROM
    // table_schema.table), "rename" | "owner" | "schema" (ALTER COLLATION schema.name ... target),
    // "refresh" (REFRESH VERSION), "refresh_db" (ALTER DATABASE name REFRESH COLLATION VERSION),
    // "drop" (DROP COLLATION [IF EXISTS] names, schemas [CASCADE]).
    collation,
    // G16: row security policies. alter_op "create" | "alter" | "rename" | "drop";
    // the table schema.name, the policy's name and parts in `policy`; rename's
    // target; drop's if_exists, cascade.
    policy,
    // H-R5: ALTER VIEW ... SET | RESET (options): alter_op "set" | "reset", reloptions.
    alter_view_opts,
    // LOCK [TABLE] names, schemas [IN alter_op ("access share" ... "access exclusive",
    // the default) MODE] [NOWAIT]: a no-op (docs/msqld-concurrency-design.md, CC4).
    lock_table,
    // E1 (docs/sql-fts-extensions-design.md): CREATE / DROP / ALTER EXTENSION.
    // alter_op "create" (name, if_not_exists, target: SCHEMA's, values: {VERSION's},
    // cascade), "drop" (names, if_exists, cascade), "update" (name, values: {TO's}),
    // "schema" (name, target).
    extension,
    // SV1 (docs/reeve-services-design.md, 2): foreign servers, services of Reeve. alter_op
    // "create" (name, if_not_exists, target the wrapper), "alter" (name), "rename" (name,
    // target), "drop" (names, if_exists, cascade); a mapping's "create" (name the role as
    // a role's statement has it, if_not_exists, target the server), "alter", "drop"
    // (if_exists). The options are reloptions, their places option_pos, option_kinds 'a'
    // (ADD), 's' (SET), 'd' (DROP); TYPE and VERSION are among them, "=type" and "=version".
    server,
    user_mapping,
    text_search,   // FTS3: CREATE / ALTER / DROP TEXT SEARCH ... (object_kind the object's, alter_op the command)
};

// M4 B4d: a statement's L2 item (lib/ir/l3.logos's StmtItem: a SelectStmt, an Insert, ...,
// a Utility) and what keeps its document; its family's reader reads it.
struct StmtH {
    logos::writ::TinyMapRef m;
    std::shared_ptr<const void> doc;
    explicit operator bool() const noexcept { return !m.is_null(); }
};

// M4 B6b: a parsed statement: its kind, text, place, truncated names' notices and its item
// (the families' fields, B6c its query, B6d its statements, read by their readers:
// stmt_ref.hpp, dml_ref.hpp). The parse fills a draft (lib/ir/ast.hpp's) and seals it
// into one.
struct Stmt {
    SK kind{};
    Pos pos{};
    std::string text;   // the statement's own text
    // Its names longer than 63 bytes, truncated (PostgreSQL's NAMEDATALEN): their notices'
    // messages, given at each run.
    std::vector<std::string> truncated;
    // Its item (B4d-B5g3): its family's form, the parse's or a maker's, read by its reader.
    StmtH item;
};

// A parsed statement (parse_sql's).
using StmtP = std::shared_ptr<Stmt>;

}   // namespace memoria::sql
