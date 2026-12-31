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

// The session (docs/sql-architecture-design.md, M1): sequences' links (docs/sql-sequences-design.md, SQ2).

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// `dropped`: the relations dropped besides `keys` (CASCADE's), in the order
// they were made; with `all`, `keys`' tables and views too (DROP SCHEMA's).
// ---- sequences' links (docs/sql-sequences-design.md, SQ2)

// A serial column's sequence: <table>_<column>_seq (PostgreSQL's
// ChooseRelationName), of the column's type; its key. `also`: names the
// statement takes besides the catalog's.
// `opts`: an identity column's options (SQ3; its SEQUENCE NAME the name).
Expected<std::string> make_serial_sequence(Storage& st, uint64_t schema, const std::string& table, const std::string& column,
                                           TypeId type, const std::function<bool (const std::string&)>& also,
                                           std::span<const SeqOpt> opts)
{
    std::vector<SeqOpt> all(1);
    all[0].name = "as";
    all[0].type = TypeName{std::string(sequence_type_name(type))};
    std::string name;
    for (const auto& o: opts) {
        if (o.name == "owned_by") {
            return sql_error_detail("0A000", "cannot change ownership of identity sequence",
                                    std::format("Sequence for column \"{}\" of table \"{}\" is owned by it.", column, table));
        }
        if (o.name != "sequence_name") {
            all.push_back(o);
            continue;
        }
        if (!name.empty()) return sql_error_at("42601", "conflicting or redundant options", o.pos);
        name = o.names.back();
        if (o.names.size() == 2) {
            const auto named = st.catalog().schema_oid(o.names[0]);
            if (!named) return sql_error("3F000", std::format("schema \"{}\" does not exist", o.names[0]));
            schema = *named;
        }
        if (name_taken(st, schema, name) || (also && also(name))) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", name));
        }
    }
    if (name.empty()) {
        name = choose_name(table, column, "seq", [&](const std::string& n) {
            return name_taken(st, schema, n) || (also && also(n));
        });
    }
    LOGOS_TRY(auto def, sequence_of(all, nullptr, std::nullopt, nullptr));
    def.name = name;
    def.schema = schema;
    def.sql = sequence_sql(def, st.catalog().schema_name(schema));
    LOGOS_TRY_VOID(st.create_sequence(std::make_shared<Sequence>(std::move(def))));
    return rel_key(schema, name);
}

// A column's default of the sequence: its name with its schema (S8 of
// docs/sql-stored-expressions-design.md; pg_temp a temporary one's).
ExprH serial_default(const Storage& st, const Sequence& q)
{
    const auto schema = temp_id(q.schema) ? std::string("pg_temp") : st.catalog().schema_name(q.schema);
    return nextval_default(schema.empty() ? sql_ident(q.name) : sql_ident(schema) + "." + sql_ident(q.name));
}

// The sequence a column default is nextval of: nextval('name') or
// nextval('name'::regclass), a literal name; null for another default.
std::shared_ptr<const Sequence> default_sequence(const Storage& st, ExprRef e)
{
    if (!e || e.kind() != EK::func || e.op() != "nextval" || e.args().size() != 1 || !e.qual().empty()) return nullptr;
    ExprRef a = e.args()[0];
    // 'name' or 'name'::regclass: bound when the default is made. A text
    // ('name'::text) is looked up at each call: no dependency (PostgreSQL's;
    // S-R12: DROP SEQUENCE of it was refused).
    if (a && a.kind() == EK::cast) {
        if (a.type().name != "regclass" || a.args().empty()) return nullptr;
        a = a.args()[0];
    }
    if (!a || a.kind() != EK::literal || a.lit() != Lit::string) return nullptr;
    const auto parts = name_parts(a.text());
    if (parts.empty() || parts.size() > 2) return nullptr;
    const auto key = parts.size() == 2 ? st.catalog().resolve(parts[0], parts[1]) : st.catalog().resolve({}, parts[0]);
    return key.empty() ? nullptr : st.catalog().sequence(key);
}

std::string seq_key(const Sequence& q) { return rel_key(q.schema, q.name); }

std::string column_named(const Table& t, int16_t attnum)
{
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (attnum_of(t, i) == attnum) return t.cols[i].name;
    }
    return {};
}

// The table's columns (one, or all) no longer defaults of any sequence.
Expected<void> unlink_defaults(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    for (const auto& q: st.catalog().contents().sequences) {
        auto d = q->defaults;
        std::erase_if(d, [&](const auto& x) { return x.first == toid && (!attnum || x.second == *attnum); });
        if (d.size() != q->defaults.size()) {
            LOGOS_TRY_VOID(st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity));
        }
    }
    return {};
}

// A column whose default is nextval of a sequence: its link.
Expected<void> link_default(Storage& st, uint64_t toid, int16_t attnum, ExprRef def)
{
    auto q = default_sequence(st, def);
    if (!q) return {};
    auto d = q->defaults;
    if (std::ranges::find(d, std::pair{toid, attnum}) != d.end()) return {};
    d.emplace_back(toid, attnum);
    return st.relink_sequence(seq_key(*q), q->owner, q->owner_col, std::move(d), q->identity);
}

// A column's identity sequence (SQ3); null when none.
std::shared_ptr<const Sequence> identity_sequence(const Storage& st, uint64_t toid, int16_t attnum)
{
    for (const auto& q: st.catalog().contents().sequences) {
        if (q->identity && q->owner == toid && q->owner_col == attnum) return q;
    }
    return nullptr;
}

// The sequences the table (its column) owns: dropped with it, PostgreSQL's
// automatic dependency (no notice).
Expected<void> drop_owned(Storage& st, uint64_t toid, std::optional<int16_t> attnum)
{
    std::vector<std::string> keys;
    for (const auto& q: st.catalog().contents().sequences) {
        if (q->owner == toid && (!attnum || q->owner_col == *attnum)) keys.push_back(seq_key(*q));
    }
    for (const auto& k: keys) {
        LOGOS_TRY_VOID(st.drop_sequence(k));
    }
    return {};
}

// A table changed by an ALTER TABLE of its own (its SQL's next statement).
Expected<void> alter_by_text(Storage& st, const Table& t, const std::string& text)
{
    LOGOS_TRY(auto stmts, parse_sql(text));
    auto nt = std::make_shared<Table>(t);
    LOGOS_TRY_VOID(apply_alter(*nt, *stmts.at(0), &st.catalog()));
    return st.redefine(rel_key(t.schema, t.name), nt);
}

// PostgreSQL's command tag of a statement run (CommandComplete's; psql prints it).
std::string command_tag(const Stmt& s, int64_t changes, int64_t rows, bool was_aborted)
{
    auto kind_word = [&]() -> std::string {
        const std::string k(NamedRef(s).object_kind());   // RENAME's (B5b)
        return k == "view" ? "VIEW" : k == "index" ? "INDEX" : k == "sequence" ? "SEQUENCE" : k == "materialized view" ? "MATERIALIZED VIEW" : "TABLE";
    };
    switch (s.kind) {
        case SK::select: return std::format("SELECT {}", rows);
        case SK::explain: return "EXPLAIN";
        case SK::show: return "SHOW";
        case SK::wait_for: return "WAIT";
        case SK::insert: return std::format("INSERT 0 {}", changes);
        case SK::update: return std::format("UPDATE {}", changes);
        case SK::delete_: return std::format("DELETE {}", changes);
        case SK::merge: return std::format("MERGE {}", changes);
        case SK::create_role: return "CREATE ROLE";
        case SK::alter_role: return "ALTER ROLE";
        case SK::drop_role: return "DROP ROLE";
        case SK::grant_role: return "GRANT ROLE";
        case SK::revoke_role: return "REVOKE ROLE";
        case SK::reassign_owned: return "REASSIGN OWNED";
        case SK::drop_owned: return "DROP OWNED";
        case SK::grant_priv: return "GRANT";
        case SK::revoke_priv: return "REVOKE";
        case SK::alter_default_privs: return "ALTER DEFAULT PRIVILEGES";
        case SK::comment_on: return "COMMENT";
        case SK::collation:
            return NamedRef(s).alter_op() == "drop" ? "DROP COLLATION" : NamedRef(s).alter_op() == "refresh_db" ? "ALTER DATABASE"
                 : NamedRef(s).alter_op() == "create" || NamedRef(s).alter_op() == "from" ? "CREATE COLLATION" : "ALTER COLLATION";
        case SK::text_search: {   // FTS3
            std::string k(NamedRef(s).object_kind());
            for (auto& ch: k) ch = char(std::toupper(uint8_t(ch)));
            return (NamedRef(s).alter_op() == "drop" ? "DROP TEXT SEARCH " : NamedRef(s).alter_op() == "create" ? "CREATE TEXT SEARCH " : "ALTER TEXT SEARCH ") + k;
        }
        case SK::policy: {   // G16; B5e1
            const AttachedRef a(s);
            return a.alter_op() == "drop" ? "DROP POLICY" : a.alter_op() == "create" ? "CREATE POLICY" : "ALTER POLICY";
        }
        case SK::alter_view_opts: return NamedRef(s).object_kind() == "index" ? "ALTER INDEX" : "ALTER VIEW";
        case SK::lock_table: return "LOCK TABLE";
        case SK::server:   // SV1
            return NamedRef(s).alter_op() == "drop" ? "DROP SERVER" : NamedRef(s).alter_op() == "create" ? "CREATE SERVER" : "ALTER SERVER";
        case SK::user_mapping:
            return NamedRef(s).alter_op() == "drop" ? "DROP USER MAPPING" : NamedRef(s).alter_op() == "create" ? "CREATE USER MAPPING" : "ALTER USER MAPPING";
        case SK::extension:
            return NamedRef(s).alter_op() == "drop" ? "DROP EXTENSION" : NamedRef(s).alter_op() == "create" ? "CREATE EXTENSION" : "ALTER EXTENSION";
        case SK::alter_owner: {
            std::string w = "ALTER " + std::string(NamedRef(s).object_kind());
            for (auto& ch: w) ch = char(std::toupper(uint8_t(ch)));
            return w;
        }
        case SK::create_table: {   // B5g2
            const CreateTableRef t(s);
            if (t.matview() && t.no_data()) return "CREATE MATERIALIZED VIEW";
            // G13: WITH NO DATA; H-R8: an EXECUTE's is "SELECT 0" (ExecCreateTableAs
            // runs it: its tag the query's count).
            if (t.no_data() && t.exec_name().empty()) return "CREATE TABLE AS";
            return statement_query(s) || !t.exec_name().empty() ? std::format("SELECT {}", changes) : "CREATE TABLE";
        }
        case SK::drop_table: return NamedRef(s).matview() ? "DROP MATERIALIZED VIEW" : "DROP TABLE";
        case SK::refresh_matview: return "REFRESH MATERIALIZED VIEW";
        case SK::create_index: return "CREATE INDEX";
        case SK::drop_index: return "DROP INDEX";
        case SK::create_view: return "CREATE VIEW";
        case SK::drop_view: return "DROP VIEW";
        case SK::create_sequence: return "CREATE SEQUENCE";
        case SK::alter_sequence: return "ALTER SEQUENCE";
        case SK::drop_sequence: return "DROP SEQUENCE";
        case SK::create_type: return TypeDefRef(s).object_kind() == "domain" ? "CREATE DOMAIN" : "CREATE TYPE";
        case SK::alter_type: return TypeDefRef(s).object_kind() == "domain" ? "ALTER DOMAIN" : "ALTER TYPE";
        case SK::drop_type: return TypeDefRef(s).object_kind() == "domain" ? "DROP DOMAIN" : "DROP TYPE";
        case SK::create_function: return RoutineRef(s).object_kind() == "module" ? "CREATE MODULE" : RoutineRef(s).fn_kind() == 'p' ? "CREATE PROCEDURE" : "CREATE FUNCTION";
        case SK::create_trigger: return "CREATE TRIGGER";
        case SK::drop_trigger: return "DROP TRIGGER";
        case SK::alter_trigger: return "ALTER TRIGGER";
        case SK::drop_function: return RoutineRef(s).object_kind() == "module" ? "DROP MODULE" : RoutineRef(s).object_kind() == "procedure" ? "DROP PROCEDURE" : RoutineRef(s).object_kind() == "routine" ? "DROP ROUTINE" : "DROP FUNCTION";
        case SK::alter_function: return RoutineRef(s).object_kind() == "procedure" ? "ALTER PROCEDURE" : RoutineRef(s).object_kind() == "routine" ? "ALTER ROUTINE" : "ALTER FUNCTION";
        case SK::call: return "CALL";
        case SK::do_block: return "DO";
        case SK::begin: {
            // START TRANSACTION's own tag (PostgreSQL's; S-R12).
            const auto w = s.text.find_first_not_of(" \t\r\n");
            const bool start = w != std::string::npos && s.text.size() >= w + 5
                && std::ranges::equal(std::string_view(s.text).substr(w, 5), std::string_view("start"),
                                      [](char a, char b) { return (a | 0x20) == b; });
            return start ? "START TRANSACTION" : "BEGIN";
        }
        case SK::commit:
            // PREPARE TRANSACTION never prepares (none here): rolled back.
            if (UtilRef(s).object_kind() == "prepare") return "ROLLBACK";
            return was_aborted ? "ROLLBACK" : "COMMIT";
        case SK::rollback: return "ROLLBACK";
        case SK::savepoint: return "SAVEPOINT";
        case SK::rollback_to: return "ROLLBACK";
        case SK::release: return "RELEASE";
        case SK::truncate: return "TRUNCATE TABLE";
        case SK::rename: return "ALTER " + kind_word();
        case SK::alter_table: return AlterRef(s).matview() ? "ALTER MATERIALIZED VIEW" : AlterRef(s).of_view() ? "ALTER VIEW" : "ALTER TABLE";   // B5g3
        case SK::create_schema: return "CREATE SCHEMA";
        case SK::drop_schema: return "DROP SCHEMA";
        case SK::set: return UtilRef(s).values().empty() && s.text.size() >= 5 && (s.text[0] == 'r' || s.text[0] == 'R') ? "RESET" : "SET";
        case SK::checkpoint: return "CHECKPOINT";
        case SK::create_database: return "CREATE DATABASE";
        case SK::drop_database: return "DROP DATABASE";
        case SK::alter_database: return "ALTER DATABASE";
        case SK::listen: return "LISTEN";
        case SK::unlisten: return "UNLISTEN";
        case SK::notify: return "NOTIFY";
        case SK::copy: return std::format("COPY {}", changes);
        case SK::discard: {
            std::string w(UtilRef(s).object_kind());
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return "DISCARD " + w;
        }
        case SK::deallocate: return UtilRef(s).name().empty() ? "DEALLOCATE ALL" : "DEALLOCATE";
        case SK::prepare: return "PREPARE";
        case SK::execute: return "EXECUTE";
        case SK::declare_cursor: return "DECLARE CURSOR";
        case SK::fetch: return std::format("{} {}", UtilRef(s).fetch().move ? "MOVE" : "FETCH", UtilRef(s).fetch().move ? changes : rows);
        case SK::close_cursor: return UtilRef(s).name().empty() ? "CLOSE CURSOR ALL" : "CLOSE CURSOR";
        case SK::maintenance: {
            std::string w(UtilRef(s).object_kind());
            for (char& c: w) c = char(std::toupper(uint8_t(c)));
            return w;
        }
        case SK::set_transaction: return "SET";
        case SK::set_constraints: return "SET CONSTRAINTS";
    }
    return "";
}

// A notice of the statement's run (S2).
void notice(Prepared& p, std::string_view state, std::string message, std::string detail, const char* severity)
{
    p.notices.push_back(Notice{severity, std::string(state), std::move(message), std::move(detail)});
}

// PostgreSQL's notice of a CASCADE's drops: one named, or their count and
// each in its DETAIL.
void cascade_notice(Prepared& p, const std::vector<std::string>& dropped)
{
    if (dropped.empty()) return;
    if (dropped.size() == 1) {
        notice(p, "00000", "drop cascades to " + dropped[0]);
        return;
    }
    std::string detail;
    for (const auto& d: dropped) detail += (detail.empty() ? "" : "\n") + ("drop cascades to " + d);
    notice(p, "00000", std::format("drop cascades to {} other objects", dropped.size()), std::move(detail));
}

// The session's temporary relations dropped, their schema too (DISCARD TEMP,
// the session's end); the schema's name kept for the next.
Expected<void> discard_temp(Storage& st)
{
    const auto t = st.catalog().temp();
    if (!t) return {};
    t->on_commit.clear();
    if (t->name.empty()) return {};
    const auto oid = st.catalog().schema_oid(t->name);
    if (!oid) return {};
    // The temporary functions (of temporary objects) first.
    for (const auto& f: st.catalog().contents().functions) {
        if (SessionCatalog::is_temp_id(f->oid)) {
            LOGOS_TRY_VOID(st.drop_function(f->oid));
        }
    }
    std::vector<DepObject> all;
    for (const auto& k: st.catalog().relations_in(*oid)) {
        if (auto o = relation_object(st, k)) all.push_back(*o);
    }
    LOGOS_TRY_VOID(drop_objects(st, nullptr, nullptr, all, true));
    return st.drop_schema(t->name);
}

// The ON COMMIT actions kept by the tables' keys: a renamed table's moved to
// its new key (Q-R26: its action was lost), a gone one's forgotten.
void rekey_on_commit(Storage& st, TempSchema& t)
{
    std::optional<SessionCatalog::Contents> all;
    std::vector<std::pair<std::string, TempSchema::Action>> moved;
    for (auto it = t.on_commit.begin(); it != t.on_commit.end();) {
        auto tab = st.catalog().table(it->first);
        if (tab && tab->oid == it->second.rid) {
            ++it;
            continue;
        }
        if (!all) all = st.catalog().contents();
        for (const auto& x: all->tables) {
            if (x->oid == it->second.rid) {
                moved.emplace_back(rel_key(x->schema, x->name), it->second);
                break;
            }
        }
        it = t.on_commit.erase(it);
    }
    for (auto& [k, a]: moved) t.on_commit.insert_or_assign(std::move(k), a);
}

// A commit's ON COMMIT actions, in its transaction before the store's commit:
// DELETE ROWS's tables emptied, DROP's dropped (an action of a table gone forgotten).
// H-R3: at a commit, the enums' labels added by it usable (their types'
// descriptions made again), the types made by it no longer fresh.
Expected<void> pending_enums_committed(Storage& st)
{
    if (!st.enums_pending) return {};
    st.enums_pending = false;
    for (const auto& u: st.catalog().user_types()) {
        if (u->kind != 'e' || (u->pending.empty() && !u->fresh)) continue;
        auto n = std::make_shared<UserType>(*u);
        n->pending.clear();
        n->fresh = false;
        LOGOS_TRY_VOID(st.redefine_type(std::move(n)));
    }
    return {};
}

Expected<void> on_commit_actions(Storage& st)
{
    LOGOS_TRY_VOID(pending_enums_committed(st));
    const auto t = st.catalog().temp();
    if (!t) return {};
    if (!t->on_commit.empty()) rekey_on_commit(st, *t);
    // K-R2: a table emptied referenced by one that is not (heap_truncate_check_FKs).
    std::unordered_set<uint64_t> emptied;
    for (const auto& [k, a]: t->on_commit) {
        if (a.what == TempSchema::OnCommit::delete_rows) emptied.insert(a.rid);
    }
    for (const auto& [k, a]: t->on_commit) {
        if (a.what != TempSchema::OnCommit::delete_rows) continue;
        auto tab = st.catalog().table(k);
        if (!tab || tab->oid != a.rid) continue;
        for (const auto& [child, fk]: st.catalog().referencing(tab->oid)) {
            if (emptied.contains(child->oid)) continue;
            return sql_error_detail("0A000", "unsupported ON COMMIT and foreign key combination",
                                    std::format("Table \"{}\" references \"{}\", but they do not have the same ON COMMIT setting.",
                                                child->name, tab->name));
        }
    }
    for (auto it = t->on_commit.begin(); it != t->on_commit.end();) {
        auto tab = st.catalog().table(it->first);
        if (!tab || tab->oid != it->second.rid) {
            it = t->on_commit.erase(it);
            continue;
        }
        if (it->second.what == TempSchema::OnCommit::delete_rows) {
            LOGOS_TRY_VOID(st.truncate(*tab));
            ++it;
            continue;
        }
        const std::string key = it->first;
        it = t->on_commit.erase(it);
        if (auto o = relation_object(st, key)) { LOGOS_TRY_VOID(drop_objects(st, nullptr, nullptr, {*o}, true)); }
    }
    return {};
}

// After a rollback: the actions of tables it took away forgotten.
void forget_rolled_back(Storage& st)
{
    const auto t = st.catalog().temp();
    if (t && !t->on_commit.empty()) rekey_on_commit(st, *t);
}

// DROP of another kind's relation: PostgreSQL's hint of the right DROP.
// A DROP of a relation not there: PostgreSQL's message names the relation
// alone, or a named schema not there (3F000; pg_temp is there once the
// session made its temporary schema). T-R1.
std::pair<std::string, const char*> drop_missing(const Storage& st, const char* kind, std::string_view schema,
                                                 std::string_view name, const char* code)
{
    const bool there = schema == "pg_temp" ? st.catalog().temp() && !st.catalog().temp()->name.empty() : bool(st.catalog().schema_oid(schema));
    if (!schema.empty() && !there) {
        return {std::format("schema \"{}\" does not exist", schema), "3F000"};
    }
    return {std::format("{} \"{}\" does not exist", kind, name), code};
}

std::string drop_hint(const Storage& st, const std::string& key)
{
    if (auto t = st.catalog().table(key)) {
        return t->matview() ? "Use DROP MATERIALIZED VIEW to remove a materialized view." : "Use DROP TABLE to remove a table.";
    }
    if (st.catalog().view(key)) return "Use DROP VIEW to remove a view.";
    if (st.catalog().index(key)) return "Use DROP INDEX to remove an index.";
    if (st.catalog().sequence(key)) return "Use DROP SEQUENCE to remove a sequence.";
    return {};
}

// CREATE SEQUENCE (docs/sql-sequences-design.md, SQ1).
// OWNED BY table.column | NONE: the column's table RID and attnum (0: NONE),
// PostgreSQL's process_owned_by checks.
Expected<std::pair<uint64_t, int16_t>> owned_by_of(const Storage& st, const SeqOpt& o, uint64_t seq_schema)
{
    if (o.names.size() == 1 && o.names[0] == "none") return std::pair<uint64_t, int16_t>{0, 0};
    if (o.names.size() < 2 || o.names.size() > 3) {
        return sql_error_detail_hint("42601", "invalid OWNED BY option", "", "Specify OWNED BY table.column or OWNED BY NONE.");
    }
    const std::string column = o.names.back();
    const std::string schema = o.names.size() == 3 ? o.names[0] : std::string();
    const std::string table = o.names[o.names.size() - 2];
    const auto key = st.catalog().resolve(schema, table);
    if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema, table)));
    auto t = st.catalog().table(key);
    if (!t) {
        // PostgreSQL's DETAIL names the kind (S-R12).
        const char* kind = st.catalog().index(key) ? "indexes" : st.catalog().view(key) ? "views" : st.catalog().sequence(key) ? "sequences" : nullptr;
        if (kind) {
            return sql_error_detail("42809", std::format("sequence cannot be owned by relation \"{}\"", table),
                                    std::format("This operation is not supported for {}.", kind));
        }
        return sql_error("42809", std::format("sequence cannot be owned by relation \"{}\"", table));
    }
    if (t->schema != seq_schema) return sql_error("55000", "sequence must be in same schema as table it is linked to");
    const int i = t->find(column);
    if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", column, table));
    return std::pair<uint64_t, int16_t>{t->oid, attnum_of(*t, size_t(i))};
}
}   // namespace session_impl

}   // namespace memoria::sql

