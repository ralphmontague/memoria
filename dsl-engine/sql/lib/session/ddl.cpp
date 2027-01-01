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

// The session (docs/sql-architecture-design.md, M1): DDL's statements and the databases' statements.

#include "internal.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// H-R1/H-R2: PostgreSQL's pass of an ALTER TABLE action (tablecmds.c's
// AlterTablePass): the actions of one statement run pass by pass, in the
// statement's order within a pass (`SET NOT NULL, DROP NOT NULL` leaves the
// column NOT NULL: DROP's pass is first).
int alter_pass(const Stmt& s)
{
    const AlterRef a(s);   // B5g3
    const std::string_view op = a.alter_op();
    if (op == "drop" || op == "drop_not_null" || op == "drop_constraint" || op == "drop_expression" || op == "identity_drop") return 0;
    if (op == "type") return 1;
    if (op == "add") return 2;
    if (op == "set_expression") return 3;
    if (op == "set_not_null") return 7;
    if (op == "add_constraint") return a.unique_keys().empty() ? 10 : 8;
    if (op == "default") return a.default_() ? 10 : 0;   // DROP DEFAULT's: AT_PASS_DROP
    if (op == "set_default" || op == "drop_default" || op == "identity_add") return 10;
    return 11;
}

// P1c4: CREATE SCHEMA's elements (transformCreateSchemaStmtElements): each
// object's schema the new one (another named: 42P15), run in PostgreSQL's
// order (sequences, tables, views, indexes, triggers, grants, then the
// tables' foreign keys as ALTER TABLE ... ADD), the new schema first in the
// search path while they run (CreateSchemaCommand's override).
Expected<void> schema_elements_run(Prepared& p, Ctx& ctx, const std::string& schema)
{
    const StmtP whole = p.stmt;
    const auto elements = statements_of(*whole);   // B6d: the item's
    if (elements.empty()) return {};
    auto& st = *p.engine->st;
    std::vector<StmtP> by_kind[7];
    auto place = [&](std::string& at, bool temp) -> Expected<void> {
        if (at.empty()) at = schema;
        else if (at != schema) {
            return sql_error("42P15", std::format("CREATE specifies a schema ({}) different from the one being created ({})", at, schema));
        }
        if (temp) return sql_error("42P16", "cannot create temporary relation in non-temporary schema");
        return {};
    };
    for (const auto& x: elements) {   // (each made by statements_of: its own)
        switch (x->kind) {
            case SK::create_sequence: {
                // B5b: an L2 item, its schema checked only; the search path below has the
                // new schema first, where it is made.
                std::string at(NamedRef(*x).schema());
                LOGOS_TRY_VOID(place(at, NamedRef(*x).temp()));
                by_kind[0].push_back(x);
                break;
            }
            case SK::create_table: {
                // B5g2: an L2 item, its schema checked only (as a sequence's); its foreign
                // keys out, each an ALTER TABLE ADD of its own, run_create_table told to
                // make none (fkeys_later).
                const CreateTableRef xt(*x);
                std::string at(xt.schema());
                LOGOS_TRY_VOID(place(at, xt.temp()));
                for (const auto& d: xt.fkeys()) {
                    auto a = std::make_shared<Draft>();
                    a->kind = SK::alter_table;
                    a->alter_op = "add_constraint";
                    a->schema = at;
                    a->name = std::string(xt.name());
                    a->fkeys = {d};
                    by_kind[6].push_back(seal_alter(*a));   // B5g3
                }
                by_kind[1].push_back(x);
                break;
            }
            case SK::create_view: {   // B5g1: as a sequence's
                std::string at(ViewRef(*x).schema());
                LOGOS_TRY_VOID(place(at, ViewRef(*x).temp()));
                by_kind[2].push_back(x);
                break;
            }
            case SK::create_index: {
                // B5f: as a sequence's (its table found by the search path, the new schema first).
                std::string at(IndexRef(*x).table_schema());
                LOGOS_TRY_VOID(place(at, false));
                by_kind[3].push_back(x);
                break;
            }
            case SK::create_trigger: {   // B6b: the item's (B5e1 read the AST's, none since)
                std::string at(AttachedRef(*x).schema());
                LOGOS_TRY_VOID(place(at, false));
                by_kind[4].push_back(x);
                break;
            }
            default: by_kind[5].push_back(x); break;
        }
    }
    const auto path = st.catalog().search_path();
    std::vector<std::string> inner{schema};
    inner.insert(inner.end(), path.begin(), path.end());
    st.set_search_path(inner);
    Expected<void> r;
    for (const auto& group: by_kind) {
        for (const auto& x: group) {
            p.stmt = x;
            p.fkeys_later = x->kind == SK::create_table;
            r = run_ddl(p, ctx);
            p.fkeys_later = false;
            if (!r) break;
        }
        if (!r) break;
    }
    p.stmt = whole;
    st.set_search_path(path);
    return r;
}

// SET TRANSACTION (run_ddl's).
Expected<void> run_set_transaction(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (s.object_kind() == "snapshot") return set_transaction_snapshot(p);
    // K-R2: a function's (run_ddl took it as nothing). Its caller's
    // query has run: the transaction's first snapshot is taken
    // (check_transaction_isolation's, _deferrable's, _read_only's).
    if (s.or_replace()) {
        for (const auto& m: s.values()) {
            const auto eq = m.find('=');
            if (m.starts_with("transaction_deferrable")) continue;
            LOGOS_TRY_VOID(set_setting(*p.engine, "default_" + std::string(m.substr(0, eq)), {std::string(m.substr(eq + 1))}));
        }
        return {};
    }
    if (st.in_transaction()) {
        p.engine->txn_queried = true;
        return set_transaction_modes(*p.engine, s.values().strings());
    }
    // A procedure's transaction its COMMIT began, no query in it yet.
    if (p.engine->pl_txn_fresh) return {};
    for (const auto& m: s.values()) {
        const auto eq = m.find('=');
        const auto key = m.substr(0, eq), value = m.substr(eq + 1);
        LOGOS_TRY(auto now, show_setting(*p.engine, key));
        if (key == "transaction_isolation" && now != value) {
            return sql_error("25001", "SET TRANSACTION ISOLATION LEVEL must be called before any query");
        }
        if (key == "transaction_deferrable" && now != value) {
            return sql_error("25001", "SET TRANSACTION [NOT] DEFERRABLE must be called before any query");
        }
        if (key == "transaction_read_only" && now == "on" && value == "off") {
            return sql_error("25001", "transaction read-write mode must be set before any query");
        }
    }
    return {};
}

// DO BLOCK (run_ddl's).
Expected<void> run_do_block(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const Stmt& s = *p.stmt;
    const FnDef fd = RoutineRef(s).fn();   // B5e2
    if (fd.language == "sql") return sql_error("0A000", "language \"sql\" does not support inline code execution");
    if (fd.language == "reeve") return do_reeve(p, fd.as.empty() ? std::string() : fd.as[0], ctx);
    if (fd.language != "plpgsql") return sql_error("42704", std::format("language \"{}\" does not exist", fd.language));
    {
        Function f;
        f.name = "inline_code_block";
        f.language = "plpgsql";
        f.body = fd.as.empty() ? std::string() : fd.as[0];
        LOGOS_TRY_VOID(compile_pl(*p.engine, s, f, &p.notices));
        auto& e = *p.engine;
        NonAtomic na(e, !st.in_transaction() && !e.implicit_block && (e.fn_depth == 0 || e.pl_nonatomic));
        return pl_call(e, [&] { return plpgsql_do(*f.pl, ctx); });
    }
}

// DISCARD (run_ddl's).
Expected<void> run_discard(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    // PostgreSQL's DISCARD ALL: CLOSE ALL, DEALLOCATE ALL, RESET ALL,
    // DISCARD TEMP; PLANS and SEQUENCES: nothing kept to discard.
    if (s.object_kind() == "all") {
        if (st.in_transaction()) return sql_error("25001", "DISCARD ALL cannot run inside a transaction block");
        if (p.engine->cursors) p.engine->cursors->by_name.clear();
        if (p.engine->prepared) p.engine->prepared->by_name.clear();
        p.engine->listens.emplace_back('u', std::string());
        // SET SESSION AUTHORIZATION DEFAULT; RESET ALL (Q-R26: kept).
        LOGOS_TRY_VOID(reset_all(*p.engine, true));
    }
    // ALL and SEQUENCES: the session's currval and lastval (SQ1).
    if (s.object_kind() == "all" || s.object_kind() == "sequences") st.forget_sequences();
    if (s.object_kind() == "all" || s.object_kind() == "temp") return discard_temp(st);
    return {};
}

// CREATE TABLE (run_ddl's).
Expected<void> run_create_table(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const Stmt& s = *p.stmt;
    const CreateTableRef ts(s);   // B5g2
    const auto ts_reloptions = ts.reloptions();
    const auto ts_likes = ts.likes();
    {
        auto opts = ts_reloptions;   // G10: checked; kept as pg_class's (H-R7), they change nothing here
        // H-R7: oids (transformCreateStmt's interpretOidsOption): false
        // dropped, true refused.
        for (auto it = opts.begin(); it != opts.end();) {
            if (it->first != "oids") {
                ++it;
                continue;
            }
            std::string v = it->second;
            for (auto& ch: v) ch = char(std::tolower(uint8_t(ch)));
            if (v.empty() || v == "true" || v == "on" || v == "1" || v == "yes" || v == "t" || v == "y") {
                return sql_error("0A000", "tables declared WITH OIDS are not supported");
            }
            it = opts.erase(it);
        }
        if (ts.part_spec() && !opts.empty()) {   // P1b: partitioned_table_reloptions
            return sql_error_detail_hint("42809", "cannot specify storage parameters for a partitioned table", "",
                                         "Specify storage parameters for its leaf partitions instead.");
        }
        LOGOS_TRY_VOID(check_reloptions(opts, ts.matview() ? 'm' : 't'));
    }
    LOGOS_TRY(uint64_t schema, creation_schema(st, ts, ts.temp()));
    if (name_taken(st, schema, ts.name())) {
        if (ts.if_not_exists()) {
            notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", ts.name()));
            if (statement_query(s) || !ts.exec_name().empty()) p.tag_override = ts.matview() ? "CREATE MATERIALIZED VIEW" : "CREATE TABLE AS";   // PostgreSQL's tag of one skipped
            return {};
        }
        return sql_error("42P07", std::format("relation \"{}\" already exists", ts.name()));
    }
    if (statement_query(s) || !ts.exec_name().empty()) return create_table_as(p, ctx);
    if (ts.part_bound()) return create_partition(p, ctx, schema);   // P1b
    StmtP expanded;
    if (!ts_likes.empty()) {
        LOGOS_TRY(expanded, expand_like(st, s));
        // B5g2: two primary keys refused here: the second's place is in the text written
        // out (PostgreSQL: none).
        if (ts.multiple_pk() || CreateTableRef(*expanded).multiple_pk()) {
            return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", ts.name()));
        }
    }
    {
        // A NULL default is dropped (default_of), PostgreSQL's after its
        // type's check (Q-R30: `int default null::text` was taken).
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        for (const auto& c: CreateTableRef(expanded ? *expanded : s).columns()) {
            if (!c.default_ || default_of(c.default_)) continue;
            LOGOS_TRY(SqlType type, type_named(c.type, &st.catalog()));
            type = unmodified(type);
            LOGOS_TRY(auto e, b.bind_scalar(*c.default_));
            LOGOS_TRY_VOID(b.coerce_assign(e, type, c.name, true));
        }
    }
    LOGOS_TRY(auto t, table_of(expanded ? *expanded : s, &st.catalog()));
    t->schema = schema;
    // Its keys' names are relations' (their indexes'): one taken is
    // 42P07 (Q-R7: two of a name in pg_class, one OID). PostgreSQL
    // numbers an unnamed key's (t_a_key1); the name here is made from
    // the table's SQL again at each load, so it is refused.
    for (const auto& u: t->uniques) {
        if (u.name == ts.name() || name_taken(st, schema, u.name)) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", u.name));
        }
    }
    // serial columns: their sequences first (PostgreSQL's order), owned
    // by the columns once the table is made (SQ2).
    std::vector<std::pair<size_t, std::string>> serials;
    {
        const auto src_columns = CreateTableRef(expanded ? *expanded : s).columns();   // B5g2
        for (size_t i = 0; i < src_columns.size(); i++) {
            // An identity column's (SQ3): of its type, its options.
            const bool identity = t->cols[i].identity;
            const auto type = identity ? std::optional<TypeId>(t->cols[i].type.id) : serial_type(src_columns[i].type.name);
            if (!type) continue;
            LOGOS_TRY(auto key, make_serial_sequence(st, schema, t->name, t->cols[i].name, *type, [&](const std::string& n) {
                return n == t->name || std::ranges::any_of(t->uniques, [&](const UniqueKey& u) { return u.name == n; });
            }, src_columns[i].identity_opts));
            t->cols[i].default_ = serial_default(st, *st.catalog().sequence(key));
            serials.emplace_back(i, std::move(key));
        }
    }
    // The CHECKs and DEFAULTs bind now, so a bad one fails the CREATE.
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    for (size_t i = 0; i < t->cols.size(); i++) {   // G4: PostgreSQL's checks of the expressions
        if (t->cols[i].generated) { LOGOS_TRY(auto g, b.bind_generated(*t, i, true)); (void)g; }
    }
    LOGOS_TRY(auto checks, compile(b.bind_checks(*t)));
    (void)checks;
    unqualify_checks(*t);
    if (t->part_spec) {   // P1b
        if (ts.unlogged()) return sql_error("0A000", "partitioned tables cannot be unlogged");
        LOGOS_TRY_VOID(check_part_spec(st, *t, *t->part_spec));
        for (const auto& u: t->uniques) {
            LOGOS_TRY_VOID(check_part_unique(st, *t, t->part_spec.get(), u.cols, u.primary ? "PRIMARY KEY" : "UNIQUE"));
        }
    }
    LOGOS_TRY_VOID(st.create_table(t));
    for (size_t i = 0; i < t->cols.size(); i++) {
        const int16_t attnum = attnum_of(*t, i);
        auto it = std::ranges::find(serials, i, &std::pair<size_t, std::string>::first);
        if (it != serials.end() && t->cols[i].identity) {
            LOGOS_TRY_VOID(st.relink_sequence(it->second, t->oid, attnum, {}, true));
        }
        else if (it != serials.end()) {
            LOGOS_TRY_VOID(st.relink_sequence(it->second, t->oid, attnum, {{t->oid, attnum}}));
        }
        else {
            LOGOS_TRY_VOID(link_default(st, t->oid, attnum, t->cols[i].default_));
        }
    }
    p.engine->created_in[t->oid] = p.engine->current_sub();
    keep_on_commit(st, s, *t);
    // FK1: its foreign keys, the table made (one may reference it).
    if (!p.fkeys_later) {   // B5g2: CREATE SCHEMA's adds them after, by ALTER TABLE
        LOGOS_TRY_VOID(create_fkeys(st, rel_key(t->schema, t->name), ts.fkeys(), false, ctx));
    }
    for (const auto& c: t->cols) {
        if (!c.default_) continue;
        if (expr_has_subquery(*c.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
        LOGOS_TRY(auto e, b.bind_scalar(*c.default_));
        // The type is checked here, its modifier when the default is
        // used, as PostgreSQL's (a length coercion is not folded).
        SqlType bare = unmodified(c.type);
        LOGOS_TRY(e, b.coerce_assign(e, bare, c.name, true));
    }
    // LIKE ... INCLUDING INDEXES: the tables' other indexes too, named as
    // CREATE INDEX names them (Q-R25: only the keys were copied).
    for (const auto& l: ts_likes) {
        if (!(l.including & LikeIndexes)) continue;
        const auto src_key = st.catalog().resolve(l.schema, l.name);
        auto src = st.catalog().table(src_key);
        if (!src) continue;
        std::vector<std::string> sqls;
        for (const Index* ix: st.catalog().contents().indexes) {
            if (ix->table != src_key) continue;
            std::string sql = std::format("CREATE {}INDEX ON {}.{} {}(", ix->unique ? "UNIQUE " : "", sql_ident(st.catalog().schema_name(t->schema)),
                                          sql_ident(t->name),
                                          !ix->gin ? "" : ix->gist ? "USING gist " : "USING gin ");
            // H-R4: an expression's key (its column -1) as its text, the
            // keys' options and the predicate copied (the column was read
            // at -1).
            for (size_t i = 0; i < ix->cols.size(); i++) {
                sql += i ? ", " : "";
                if (ix->cols[i] >= 0) sql += sql_ident(src->cols[size_t(ix->cols[i])].name);
                else if (i < ix->exprs.size() && ix->exprs[i]) sql += "(" + expr_text(*ix->exprs[i]) + ")";
                else continue;
                const int16_t o = i < ix->options.size() ? ix->options[i] : 0;
                if (o & 1) sql += " DESC";
                if ((o & 2) && !(o & 1)) sql += " NULLS FIRST";
                if (!(o & 2) && (o & 1)) sql += " NULLS LAST";
            }
            if (ix->gin && !ix->opclass.empty()) sql += " " + ix->opclass;
            if (ix->gin && !ix->opclass_params.empty()) {
                sql += " (";
                for (size_t i = 0; i < ix->opclass_params.size(); i++) {
                    sql += std::format("{}{} = {}", i ? ", " : "", ix->opclass_params[i].first, ix->opclass_params[i].second);
                }
                sql += ")";
            }
            sql += ")";
            sql += include_sql(*src, ix->include);   // PB4
            if (ix->nulls_not_distinct) sql += " NULLS NOT DISTINCT";
            if (ix->where) sql += " WHERE " + expr_text(*ix->where);
            sqls.push_back(sql);
        }
        for (const auto& sql: sqls) {
            LOGOS_TRY(auto parsed, parse_sql(sql));
            // (run as this statement's part: its Prepared, the statement swapped)
            auto own = std::exchange(p.stmt, parsed.at(0));
            auto r = run_ddl(p, ctx);
            p.stmt = std::move(own);
            LOGOS_TRY_VOID(std::move(r));
        }
    }
    return {};
}

namespace {

// The views (materialized, incremental too) that read a table, with their columns' names and
// types before it changes: one the change breaks or gives other columns is the changed column's
// reader (Q-R7: was a match of the name in their SQL, literals and other tables' columns too).
struct Readers {
    std::vector<std::pair<std::string, std::optional<ViewShape>>> views;

    static Expected<Readers> of(Storage& st, const std::string& key)
    {
        Readers r;
        // P1b: a partition follows its table: its own readers are the column's.
        std::vector<std::string> todo{key};
        while (!todo.empty()) {
            const auto at = std::move(todo.back());
            todo.pop_back();
            LOGOS_TRY(auto deps, st.dependents(at));
            for (const auto& [vk, oid]: deps) {
                if (auto pt = st.catalog().table(vk); pt && pt->partition()) {
                    todo.push_back(vk);
                    continue;
                }
                if (std::ranges::any_of(r.views, [&](const auto& x) { return x.first == vk; })) continue;
                r.views.emplace_back(vk, reader_shape(st, vk));
            }
        }
        return r;
    }

    std::vector<std::string> broken(Storage& st) const
    {
        std::vector<std::string> r;
        for (const auto& [vk, before]: views) {
            if (!st.catalog().view(vk) && !st.catalog().table(vk)) continue;
            if (!before || reader_shape(st, vk) != before) r.push_back(vk);
        }
        return r;
    }
};

// S11: a function's rows of t's row type, of a partition's, have its columns of now in what reads them.
Expected<void> rows_reread(Storage& st, const Table& t)
{
    LOGOS_TRY_VOID(st.reread_row(t.oid));
    if (!t.part_spec) return {};
    LOGOS_TRY(const auto tree, partition_tree(st, t.oid));
    if (!tree) return {};
    for (uint64_t oid: partition_subtree(*tree, t.oid)) { LOGOS_TRY_VOID(st.reread_row(oid)); }
    return {};
}

// P1b: a column of a partition key (any level's) neither goes nor changes its type.
Expected<void> not_partition_key(Storage& st, const Table& t, const AlterRef& ar)
{
    LOGOS_TRY(auto name, partition_key_user(st, t, ar.column()));
    if (name.empty()) return {};
    if (ar.alter_op() == "drop") {
        return sql_error("42P16", std::format("cannot drop column \"{}\" because it is part of the partition key of relation \"{}\"", ar.column(), name));
    }
    return sql_error_at("42P16", std::format("cannot alter column \"{}\" because it is part of the partition key of relation \"{}\"", ar.column(), name),
                        uint32_t(ar.column_pos()));
}

// G2, S13, S14 (docs/sql-stored-expressions-design.md): a statement's ALTER COLUMN .. TYPE
// `actions` on the table t, one change: each conversion over the rows as they were, the table
// written once, then what reads the columns asked.
Expected<void> alter_types(Prepared& p, Ctx& ctx, const std::string& key, const Table& t, std::span<const StmtP> actions)
{
    auto& st = *p.engine->st;
    auto nt = std::make_shared<Table>(t);
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    std::vector<size_t> cols;
    std::vector<BExprP> convs;
    for (const auto& a: actions) {
        const AlterRef ar(*a);
        const int i = t.find(ar.column());
        if (i >= 0) {
            LOGOS_TRY_VOID(not_partition_key(st, t, ar));
            if (ar.only() && t.part_spec) {   // N-R6
                LOGOS_TRY(auto parts, partition_keys_of(st, t));
                if (!parts.empty()) return sql_error("42P16", std::format("type of inherited column \"{}\" must be changed in child tables too", ar.column()));
            }
            if (t.cols[size_t(i)].generated && ar.using_expr()) {
                auto e = sql_error_detail("42611", "cannot specify USING when altering type of generated column",
                                          std::format("Column \"{}\" is a generated column.", ar.column()));
                return Unexpected(with_position(std::move(e.error()), uint32_t(ar.column_pos())));
            }
            if (std::ranges::find(cols, size_t(i)) != cols.end()) {
                return sql_error("0A000", std::format("cannot alter type of column \"{}\" twice", ar.column()));
            }
        }
        LOGOS_TRY_VOID(apply_alter(*nt, *a, &st.catalog()));
        LOGOS_TRY(auto conv, compile(type_conversion(t, *nt, *a, b)));
        cols.push_back(size_t(i));
        convs.push_back(std::move(conv));
    }
    for (size_t i: cols) {
        const auto& c = nt->cols[i];
        if (!c.default_) continue;
        LOGOS_TRY(auto de, b.bind_scalar(*c.default_));
        if (!b.coerce_assign(de, c.type, c.name, true)) {
            return sql_error("42804", std::format("default for column \"{}\" cannot be cast automatically to type {}", c.name, type_name(c.type)));
        }
    }
    LOGOS_TRY(const auto readers, Readers::of(st, key));
    // The columns, their partitions' too (each parent's before them).
    std::vector<DepObject> roots;
    for (size_t i: cols) {
        const auto r = column_and_partitions(st, t, t.cols[i].name);
        roots.insert(roots.end(), r.rbegin(), r.rend());
    }
    LOGOS_TRY_VOID(retyped(st, roots, false));
    LOGOS_TRY(const auto checks, checks_reading(st, roots));
    LOGOS_TRY(const auto fkeys, fkeys_reading(st, roots, *nt));
    for (size_t i: cols) {   // G4: PostgreSQL's checks of the expressions
        if (!nt->cols[i].generated) continue;
        if (auto g = b.bind_generated(*nt, i, true); !g) return Unexpected(placeless(std::move(g.error())));
    }
    // A check's error has no place in this statement (its text is the CREATE's).
    if (auto r = b.bind_checks(*nt); !r) return Unexpected(placeless(std::move(r.error())));
    auto computed = compile(b.bind_computed(*nt, cols));
    if (!computed) return Unexpected(placeless(std::move(computed.error())));
    unqualify_checks(*nt);
    LOGOS_TRY(const auto all, st.read(t));
    LOGOS_TRY(const auto out, alter_column_types(st, t, *nt, cols, convs, all.first, *computed, ctx));
    // An index's expression's error has no place in this statement (H-R2).
    auto rb = st.rebuild(key, nt, out.size(), [&](size_t i, Row& row) { out.decode(i, row); }, all.second, true,
                         [&](size_t i, Row& row) { all.first.decode(i, row); });
    if (!rb) return Unexpected(placeless(std::move(rb.error())));
    LOGOS_TRY_VOID(rows_reread(st, t));
    if (const auto broken = readers.broken(st); !broken.empty()) {
        std::string col = t.cols[cols[0]].name;
        if (const auto by = relation_object(st, broken[0]); by && cols.size() > 1) {
            LOGOS_TRY(const auto* c, named_root(st, roots, *by));
            if (c) col = c->name;
        }
        return sql_error_detail("0A000", "cannot alter type of a column used by a view or rule",
                                std::format("rule _RETURN on {} depends on column \"{}\".", described(st, broken[0]), col));
    }
    LOGOS_TRY_VOID(partition_keys_hold(st, roots, ctx));
    LOGOS_TRY_VOID(checks_hold(st, checks, ctx));
    return fkeys_hold(st, fkeys, ctx);
}

// S18 (docs/sql-stored-expressions-design.md): ALTER VIEW .. RENAME COLUMN: the name in the view's column list, then in
// the trees that read the view.
Expected<void> rename_view_column(Prepared& p, const std::string& key, const View& v, const AlterRef& ar)
{
    auto& st = *p.engine->st;
    auto names = view_column_names(st, v);
    if (!names) return sql_error("XX000", std::format("view {}: its query does not bind", v.name));
    const auto at = std::ranges::find(*names, std::string_view(ar.column()));
    if (at == names->end()) return sql_error("42703", std::format("column \"{}\" does not exist", ar.column()));
    if (std::ranges::find(*names, std::string_view(ar.target())) != names->end()) {
        return sql_error("42701", std::format("column \"{}\" of relation \"{}\" already exists", ar.target(), v.name));
    }
    LOGOS_TRY(const auto readers, Readers::of(st, key));
    const uint64_t oid = v.oid;
    const std::string name = v.name;
    *at = std::string(ar.target());
    View n = v;
    n.cols = std::move(*names);
    LOGOS_TRY(n.sql, view_sql_with(st, n, n.options));
    LOGOS_TRY_VOID(st.replace_view(key, std::move(n)));
    LOGOS_TRY_VOID(st.rename_field_uses(oid, ar.column(), ar.target()));
    LOGOS_TRY_VOID(st.reread_views());
    const auto broken = readers.broken(st);
    if (broken.empty()) return {};
    return sql_error("0A000", std::format("cannot rename column {} of view {}: {} reads it", ar.column(), name, described(st, broken[0])));
}

}   // namespace

// An ALTER TABLE's action; `types`: its ALTER COLUMN .. TYPE actions, this one the first (S14).
static Expected<void> alter_table_action(Prepared& p, [[maybe_unused]] Ctx& ctx, std::span<const StmtP> types = {})
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    const auto ar_reloptions = ar.reloptions();
    const auto ar_checks = ar.checks();
    const auto ar_columns = ar.columns();
    const auto ar_seq = ar.seq();
    const auto ar_fkeys = ar.fkeys();
    const auto key = st.catalog().resolve(ar.schema(), ar.name());
    const auto shown = SessionCatalog::shown(ar.schema(), ar.name());
    if (ar.alter_op() == "attach" || ar.alter_op() == "detach") {   // P1d (E3)
        if (const Index* ix = key.empty() ? nullptr : st.catalog().index(key)) {
            // P1c2a: an index (transformPartitionCmd, ATSimplePermissions).
            auto it = st.catalog().table(ix->table);
            const bool parted = it && it->part_spec;
            if (ar.alter_op() == "attach" && parted) return sql_error("42P16", std::format("\"{}\" is not a partitioned table", ix->name));
            return sql_error_detail("42809", std::format("ALTER action {} PARTITION cannot be performed on relation \"{}\"",
                                                         ar.alter_op() == "attach" ? "ATTACH" : "DETACH", ix->name),
                                    parted ? "This operation is not supported for partitioned indexes." : "This operation is not supported for indexes.");
        }
        if (key.empty() || (!st.catalog().table(key) && !st.catalog().view(key))) {
            if (ar.if_exists()) {
                notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", ar.name()), {}, "NOTICE");
                return {};
            }
            return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
        }
        return ar.alter_op() == "attach" ? attach_partition(p, ctx, key) : detach_partition(p, ctx, key);
    }
    auto t = st.catalog().table(key);
    if (t && t->partition() && !ar.matview() && ar.alter_op() != "enable_trigger") {   // (P1c3: a partition's triggers its own)
        // P1b: a partition's columns are its parent's (ATPrepCmd's checks).
        const std::string& o = ar.alter_op();
        if (o == "add") return sql_error("42P16", "cannot add column to a partition");
        if (o == "drop") return sql_error("42P16", std::format("cannot drop inherited column \"{}\"", ar.column()));
        if (o == "type") return sql_error_at("42P16", std::format("cannot alter inherited column \"{}\"", ar.column()), uint32_t(ar.column_pos()));   // N-R6: at it
        if (o == "rename") return sql_error("42P16", std::format("cannot rename inherited column \"{}\"", ar.column()));
        if (!ar.using_index().empty()) {   // S17
            LOGOS_TRY_VOID(not_in_use(p, *t, "ALTER TABLE"));
            return add_key_using_index(p, key);
        }
        return alter_partition(p, key, ctx);   // P1c1
    }
    if (!t) {
        if (const View* v = key.empty() ? nullptr : st.catalog().view(key); v && ar.alter_op() == "rename" && !ar.matview()) {
            return rename_view_column(p, key, *v, ar);
        }
        if (!key.empty()) {
            return sql_error("42809", std::format("\"{}\" is not a {}", shown, ar.of_view() ? "view" : ar.matview() ? "materialized view" : "table"));
        }
        if (ar.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    if (ar.matview() && !t->matview()) return sql_error("42809", std::format("\"{}\" is not a materialized view", shown));
    if (ar.of_view()) return sql_error("42809", std::format("\"{}\" is not a view", shown));
    LOGOS_TRY_VOID(not_in_use(p, *t, "ALTER TABLE"));
    if (ar.alter_op() == "set_statistics") {   // H-R7: no statistics kept; the column checked
        LOGOS_TRY_VOID(must_own(*p.engine, t->oid, t->matview() ? "materialized view" : "table", t->name));
        if (t->find(ar.column()) < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", ar.column(), t->name));
        }
        return {};
    }
    if (t->matview() && ar.alter_op() != "rename") {   // G11: its columns are its query's (ATSimplePermissions')
        const std::string& o = ar.alter_op();
        const std::string action = o == "add" ? "ADD COLUMN" : o == "drop" ? "DROP COLUMN" : o == "type" ? "ALTER COLUMN ... SET DATA TYPE"
            : o == "default" ? "ALTER COLUMN ... SET DEFAULT" : o == "add_constraint" ? "ADD CONSTRAINT"
            : o == "drop_constraint" ? "DROP CONSTRAINT" : o == "enable_trigger" ? "ENABLE TRIGGER"
            : o == "row_security" ? (ar.target() == "enable" ? "ENABLE ROW SECURITY" : ar.target() == "disable" ? "DISABLE ROW SECURITY"
                                     : ar.target() == "force" ? "FORCE ROW SECURITY" : "NO FORCE ROW SECURITY")
            : o == "identity_add" ? "ALTER COLUMN ... ADD IDENTITY" : o == "set_expression" ? "ALTER COLUMN ... SET EXPRESSION"
            : "ALTER TABLE";
        return sql_error_detail("42809", std::format("ALTER action {} cannot be performed on relation \"{}\"", action, t->name),
                                "This operation is not supported for materialized views.");
    }
    if (ar.alter_op() == "enable_trigger") return enable_trigger(p, key);
    if (ar.alter_op() == "set_reloptions" || ar.alter_op() == "reset_reloptions") {
        // SET | RESET (storage parameters): checked as CREATE TABLE's
        // WITH; kept (pg_class.reloptions, H-R7), they change nothing here.
        auto opts = ar_reloptions;
        if (t->part_spec && ar.alter_op() == "set_reloptions") {   // P1b
            return sql_error_detail_hint("42809", "cannot specify storage parameters for a partitioned table", "",
                                         "Specify storage parameters for its leaf partitions instead.");
        }
        LOGOS_TRY_VOID(check_reloptions(opts, 't', ar.alter_op() == "reset_reloptions"));
        auto nt = std::make_shared<Table>(*t);
        LOGOS_TRY_VOID(apply_alter(*nt, s, &st.catalog()));
        return st.redefine(key, nt);
    }
    if (ar.alter_op() == "row_security") {   // G16
        auto nt = std::make_shared<Table>(*t);
        LOGOS_TRY_VOID(apply_alter(*nt, s, &st.catalog()));
        return st.redefine(key, nt);
    }
    if (!ar.using_index().empty()) return add_key_using_index(p, key);   // S17
    if (ar.alter_op() == "add_constraint" || ar.alter_op() == "drop_constraint" || ar.alter_op() == "validate_constraint"
        || ar.alter_op() == "rename_constraint" || ar.alter_op() == "alter_constraint" || ar.alter_op() == "alter_constraint_inherit") {
        if (ar.alter_op() == "add_constraint" && ar.only() && t->part_spec && !ar_checks.empty()) {
            // N-R6: a CHECK of only a partitioned table with partitions (AddRelationNewConstraints').
            LOGOS_TRY(auto parts, partition_keys_of(st, *t));
            if (!parts.empty()) return sql_error("42P16", "constraint must be added to child tables too");
        }
        return alter_constraint(p, key, ctx);
    }
    if (ar.alter_op() == "add" && ar.column_if() && t->find(ar_columns.at(0).name) >= 0 && !is_system_column(ar_columns.at(0).name)) {
        notice(p, "42701", std::format("column \"{}\" of relation \"{}\" already exists, skipping", ar_columns.at(0).name, t->name));
        return {};
    }
    if (ar.alter_op() == "type") {
        const StmtP one = p.stmt;
        return alter_types(p, ctx, key, *t, types.empty() ? std::span(&one, 1) : types);
    }
    if (ar.alter_op() == "drop" && t->find(ar.column()) >= 0) { LOGOS_TRY_VOID(not_partition_key(st, *t, ar)); }
    if (ar.only() && t->part_spec) {
        // N-R6: ALTER TABLE ONLY of a partitioned table with partitions
        // (ATPrepCmd's and its executors' refusals: the tree's columns are one).
        LOGOS_TRY(auto parts, partition_keys_of(st, *t));
        if (!parts.empty()) {
            const std::string& o = ar.alter_op();
            const char* only_hint = "Do not specify the ONLY keyword.";
            if (o == "add") return sql_error("42P16", "column must be added to child tables too");
            if (o == "drop" && t->find(ar.column()) >= 0) {
                return sql_error_detail_hint("42P16", "cannot drop column from only the partitioned table when partitions exist", "", only_hint);
            }
            if (o == "rename" && t->find(ar.column()) >= 0) {
                return sql_error("42P16", std::format("inherited column \"{}\" must be renamed in child tables too", ar.column()));
            }
            if (o == "identity_add") return sql_error_detail_hint("42P16", "cannot add identity to a column of only the partitioned table", "", only_hint);
            if (o == "identity_set") return sql_error_detail_hint("42P16", "cannot change identity column of only the partitioned table", "", only_hint);
            if (o == "identity_drop") return sql_error_detail_hint("42P16", "cannot drop identity from a column of only the partitioned table", "", only_hint);
            if (o == "drop_expression") return sql_error("42P16", "ALTER TABLE / DROP EXPRESSION must be applied to child tables too");
        }
    }
    if (ar.alter_op() == "drop" && ar.column_if() && t->find(ar.column()) < 0) {
        notice(p, "00000", std::format("column \"{}\" of relation \"{}\" does not exist, skipping", ar.column(), t->name));
        return {};
    }
    if (ar.alter_op() == "identity_drop" && ar.column_if() && t->find(ar.column()) >= 0 && !t->cols[size_t(t->find(ar.column()))].identity) {
        notice(p, "00000", std::format("column \"{}\" of relation \"{}\" is not an identity column, skipping", ar.column(), t->name));
        return {};
    }
    // S12 (docs/sql-stored-expressions-design.md): what depends on the column, and on its partitions'
    // of the name: refused, or with CASCADE dropped before it.
    if (ar.alter_op() == "drop" && t->find(ar.column()) >= 0) {
        const std::string col(ar.column());
        const auto roots = column_and_partitions(st, *t, col);
        std::vector<std::string> dropped;
        LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, roots, ar.cascade(), &dropped));
        cascade_notice(p, dropped);
        t = st.catalog().table(key);
        // Its table's foreign keys of it go with it (PostgreSQL's automatic dependency).
        const int16_t attnum = attnum_of(*t, size_t(t->find(col)));
        std::vector<std::string> gone;
        for (const auto& fk: t->fkeys) {
            if (std::ranges::find(fk.cols, attnum) != fk.cols.end()) gone.push_back(fk.name);
        }
        for (const auto& n: gone) {
            LOGOS_TRY_VOID(fkey_clones_dropped(st, *t, n));   // P1c4a
            LOGOS_TRY_VOID(st.drop_fkey(key, n));
        }
        t = st.catalog().table(key);
    }
    // P1c1: the partitions' own options of a column dropped, their
    // CHECKs reading it (dropped with it); a default set or dropped is
    // every partition's (ATSimpleRecursion).
    if (t->part_spec && t->find(ar.column()) >= 0 && (ar.alter_op() == "drop" || ar.alter_op() == "default")) {
        const std::string col = t->cols[size_t(t->find(ar.column()))].name;
        const bool drop = ar.alter_op() == "drop";
        LOGOS_TRY_VOID(each_partition_own(st, t->oid, [&](const Table&, std::vector<ColumnDef>& cols, std::vector<CheckDef>& checks,
                                                          std::vector<PartKeySql>& keys) -> Expected<void> {
            for (auto& c: cols) {
                if (c.name == col) c.default_ = nullptr;
            }
            if (drop) {
                std::erase_if(cols, [&](const ColumnDef& c) { return c.name == col; });
                std::erase_if(checks, [&](const CheckDef& c) { return reads_column(*c.expr, col); });
                // P1c2b: its keys of the column (their indexes dropped with it).
                std::erase_if(keys, [&](const PartKeySql& k) { return std::ranges::contains(k.cols, col); });
            }
            return {};
        }));
        t = st.catalog().table(key);
    }
    auto nt = std::make_shared<Table>(*t);
    LOGOS_TRY_VOID(apply_alter(*nt, s, &st.catalog()));
    // SQ2: a serial column's sequence, a default's link; a dropped
    // column's sequences and links.
    if (ar.alter_op() == "add" && nt->cols.back().identity) {
        auto& col = nt->cols.back();
        LOGOS_TRY(auto key, make_serial_sequence(st, t->schema, t->name, col.name, col.type.id, nullptr, ar_columns.at(0).identity_opts));
        col.default_ = serial_default(st, *st.catalog().sequence(key));
        LOGOS_TRY_VOID(st.relink_sequence(key, t->oid, col.attnum, {}, true));
    }
    else if (ar.alter_op() == "add") {
        auto& col = nt->cols.back();
        if (const auto type = serial_type(ar_columns.at(0).type.name)) {
            LOGOS_TRY(auto key, make_serial_sequence(st, t->schema, t->name, col.name, *type, nullptr));
            col.default_ = serial_default(st, *st.catalog().sequence(key));
            LOGOS_TRY_VOID(st.relink_sequence(key, t->oid, col.attnum, {{t->oid, col.attnum}}));
        }
        else {
            LOGOS_TRY_VOID(link_default(st, t->oid, col.attnum, col.default_));
        }
    }
    else if (ar.alter_op() == "drop") {
        const int16_t attnum = attnum_of(*t, size_t(t->find(ar.column())));
        LOGOS_TRY_VOID(drop_owned(st, t->oid, attnum));
        LOGOS_TRY_VOID(unlink_defaults(st, t->oid, attnum));
    }
    else if (ar.alter_op() == "default") {
        const int i = t->find(ar.column());
        const int16_t attnum = attnum_of(*t, size_t(i));
        const auto& col = nt->cols[size_t(i)];
        if (col.default_) {
            if (expr_has_subquery(*col.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
            TextPool dpool;
            std::vector<SqlType> dpts;
            Binder db(st, dpool, dpts);
            // H-R2: no place in the statement (PostgreSQL's AddRelationNewConstraints
            // without the query's text).
            auto e = db.bind_scalar(*col.default_);
            if (!e) return Unexpected(placeless(std::move(e.error())));
            SqlType bare = unmodified(col.type);
            if (auto c = db.coerce_assign(*e, bare, col.name, true); !c) return Unexpected(placeless(std::move(c.error())));
        }
        LOGOS_TRY_VOID(unlink_defaults(st, t->oid, attnum));
        LOGOS_TRY_VOID(link_default(st, t->oid, attnum, col.default_));
        return st.redefine(key, nt);
    }
    else if (ar.alter_op().starts_with("identity_")) {
        // SQ3: the column's sequence made, changed or dropped.
        const int i = t->find(ar.column());
        const int16_t attnum = attnum_of(*t, size_t(i));
        auto& col = nt->cols[size_t(i)];
        if (ar.alter_op() == "identity_add") {
            LOGOS_TRY(auto qk, make_serial_sequence(st, t->schema, t->name, col.name, col.type.id, nullptr, ar_seq));
            col.default_ = serial_default(st, *st.catalog().sequence(qk));
            LOGOS_TRY_VOID(st.relink_sequence(qk, t->oid, attnum, {}, true));
        }
        else if (auto q = identity_sequence(st, t->oid, attnum)) {
            if (ar.alter_op() == "identity_drop") {
                LOGOS_TRY_VOID(st.drop_sequence(seq_key(*q)));
            }
            else if (!ar_seq.empty()) {
                LOGOS_TRY_VOID(change_sequence(st, seq_key(*q), *q, ar_seq));
            }
        }
        return st.redefine(key, nt);
    }
    else if (ar.alter_op() == "drop_expression") {
        // G4: the values kept, no longer computed.
        if (!t->cols[size_t(t->find(ar.column()))].generated) {
            notice(p, "00000", std::format("column \"{}\" of relation \"{}\" is not a generated column, skipping", ar.column(), t->name));
            return {};
        }
        return st.redefine(key, nt);
    }
    else if (ar.alter_op() == "set_not_null" || ar.alter_op() == "drop_not_null") {
        // G2: SET reads the column's values; no row is written.
        const auto i = size_t(t->find(ar.column()));
        if (t->cols[i].not_null == nt->cols[i].not_null) return {};
        if (nt->cols[i].not_null) {
            std::vector<uint8_t> used(t->cols.size(), uint8_t(0));
            used[i] = 1;
            bool null = false;
            Row failing;   // P1c1: a partitioned table's: its leaf named
            LOGOS_TRY_VOID(st.stream(*t, [&](int64_t, RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                null = r[i].null;
                if (null && t->part_spec) failing.assign(r.begin(), r.end());
                return !null;
            }, t->part_spec ? nullptr : &used));
            if (null) {
                return about(sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", ar.column(),
                                                            row_relation(st, *t, failing, ctx))),
                             rel_object(&st, *t, ar.column()));
            }
        }
        return st.redefine(key, nt);
    }

    Readers readers;
    if (ar.alter_op() != "add") { LOGOS_TRY(readers, Readers::of(st, key)); }
    // After the change: the readers it broke. RENAME is refused for
    // them (their SQL names the old column); DROP drops them with
    // CASCADE, else is refused. The statement's error undoes it.
    auto check_readers = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(rows_reread(st, *t));
        const auto views = readers.broken(st);
        if (views.empty()) return {};
        const auto* vv = st.catalog().view(views[0]);
        auto vt = vv ? nullptr : st.catalog().table(views[0]);
        struct { std::string name; } vn{vv ? vv->name : vt->name};
        const auto* v = &vn;
        if (ar.alter_op() == "rename") {
            return sql_error("0A000", std::format("cannot rename column {} of table {}: view {} reads it",
                                                  ar.column(), t->name, v->name));
        }
        if (!ar.cascade()) {
            // DETAIL: the readers of the column, then theirs (reportDependentObjects').
            std::vector<std::tuple<std::string, uint64_t, std::string>> firsts;
            for (const auto& vk: views) {
                uint64_t oid = 0;
                if (const auto* x = st.catalog().view(vk)) oid = x->oid;
                else if (auto y = st.catalog().table(vk)) oid = y->oid;
                firsts.emplace_back(vk, oid, std::format("{} depends on column {} of table {}", described(st, vk), ar.column(), t->name));
            }
            std::ranges::sort(firsts, {}, [](const auto& f) { return std::get<1>(f); });
            LOGOS_TRY(auto lines, readers_depth_first(st, std::move(firsts), {key}));
            std::string detail;
            for (const auto& l: lines) detail += (detail.empty() ? "" : "\n") + std::get<2>(l);
            return sql_error_detail_hint("2BP01", std::format("cannot drop column {} of table {} because other objects depend on it",
                                                              ar.column(), t->name),
                                         detail, "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        std::vector<std::string> dropped;
        std::vector<DepObject> roots;
        for (const auto& vk: views) {
            if (auto o = relation_object(st, vk)) roots.push_back(*o);
        }
        LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, roots, true, &dropped, true));
        cascade_notice(p, dropped);
        return {};
    };
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    for (size_t i = 0; i < nt->cols.size(); i++) {   // G4: PostgreSQL's checks of the expressions
        if (!nt->cols[i].generated) continue;
        auto g = b.bind_generated(*nt, i, true);
        if (!g) return Unexpected(placeless(std::move(g.error())));
    }
    // A check's error has no place in this statement (its text is the CREATE's).
    if (auto r = b.bind_checks(*nt); !r) return Unexpected(placeless(std::move(r.error())));
    unqualify_checks(*nt);
    if (ar.alter_op() == "rename") {
        // S5 (docs/sql-stored-expressions-design.md): the triggers' WHEN, its own and its
        // partitions' (P1c3: clones), as trees over their tables' attnums: read back
        // below over the new names (they were left naming the old one, the trigger
        // failing at its next firing).
        struct When {
            std::string key, trigger;
            l3::Tree tree;
        };
        std::vector<When> whens;
        std::vector<std::shared_ptr<const Table>> tree{t};
        for (size_t i = 0; i < tree.size(); i++) {
            for (const auto& tr: tree[i]->triggers) {
                if (tr.when.empty()) continue;
                LOGOS_TRY(auto w, l3::when_tree(tr.when_expr, *tree[i], &st.catalog().cat()));
                whens.push_back({rel_key(tree[i]->schema, tree[i]->name), tr.name, std::move(w)});
            }
            if (!tree[i]->part_spec) continue;
            const uint64_t up = tree[i]->oid;
            for (const auto& v: st.catalog().contents().tables) {
                if (v->part_parent == up) tree.push_back(v);
            }
        }
        // P1b, P1c1: its partitions' keys, own options and CHECKs with it.
        const ColumnRename renamed{std::string(ar.column()), std::string(ar.target())};
        LOGOS_TRY_VOID(st.redefine(key, nt, true, &renamed));
        for (const auto& w: whens) {
            auto cur = st.catalog().table(w.key);
            LOGOS_TRY(auto expr, l3::when_ast(w.tree.root(), *cur, &st.catalog().cat()));
            LOGOS_TRY(auto when, l3::stored_text(*expr));
            const auto tr = std::ranges::find(cur->triggers, w.trigger, &Trigger::name);
            if (tr == cur->triggers.end()) return sql_error("XX000", std::format("trigger {} of {} is not there after a rename", w.trigger, cur->name));
            if (when == tr->when) continue;   // not of the column
            Trigger n = *tr;
            n.when = std::move(when);
            n.when_expr = std::move(expr);
            n.when_fn = std::make_shared<TriggerWhen>();
            std::string sql = trigger_def(st, *cur, n);
            LOGOS_TRY_VOID(st.replace_trigger(w.key, w.trigger, std::move(n), std::move(sql)));
        }
        // S10: a field of its row (a function's result, a parameter), its partitions' too.
        for (const auto& x: tree) { LOGOS_TRY_VOID(st.rename_field_uses(x->oid, ar.column(), ar.target())); }
        // M3 Q3, Q4: the views, materialized views and policies reading it name it by its
        // new name; a view's columns' names are the tree's, as at its CREATE (PostgreSQL's
        // keep attnums).
        LOGOS_TRY_VOID(st.reread_views());
        return check_readers();
    }
    LOGOS_TRY(auto all, st.read(*t));
    const auto& rows = all.first;
    if (ar.alter_op() == "set_expression") {
        // G4: the rows' values computed again; S14: what reads them asked.
        const std::vector<size_t> set{size_t(nt->find(ar.column()))};
        const auto cs = column_and_partitions(st, *t, nt->cols[set[0]].name);
        const std::vector<DepObject> roots(cs.rbegin(), cs.rend());
        LOGOS_TRY(const auto checks, checks_reading(st, roots));
        LOGOS_TRY(const auto fkeys, fkeys_reading(st, roots, *nt));
        LOGOS_TRY(const auto computed, compile(b.bind_computed(*nt, set)));
        Rows out(types_of(*nt));
        Row r(nt->cols.size()), nr;
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, r);
            nr = r;
            LOGOS_TRY_VOID(rewritten_row(st, *t, r, *nt, set, computed, nr, ctx));
            LOGOS_TRY(uint32_t k, out.append(nr));
            (void)k;
        }
        LOGOS_TRY_VOID(keys_hold(*nt, set, out, ctx));
        LOGOS_TRY_VOID(st.rebuild(key, nt, out.size(), [&](size_t i, Row& row) { out.decode(i, row); }, all.second, true,
                                  [&](size_t i, Row& row) { rows.decode(i, row); }));
        LOGOS_TRY_VOID(check_readers());
        LOGOS_TRY_VOID(partition_keys_hold(st, roots, ctx));
        LOGOS_TRY_VOID(checks_hold(st, checks, ctx));
        return fkeys_hold(st, fkeys, ctx);
    }
    if (ar.alter_op() == "add") {
        const auto& col = nt->cols.back();
        BExprP def;
        if (col.default_) {
            if (expr_has_subquery(*col.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
            LOGOS_TRY(auto e, b.bind_scalar(*col.default_));
            // A default's words; its value now (PostgreSQL's missing
            // value: `smallint default 100000` fails on an empty table too).
            LOGOS_TRY_VOID(b.coerce_assign(e, col.type, col.name, true));
            LOGOS_TRY(e, b.coerce_assign(e, col.type, col.name));
            LOGOS_TRY(def, compile(std::move(e)));
        }
        // S14: its own values; then the CHECKs that come with it.
        const std::vector<size_t> added{nt->cols.size() - 1};
        LOGOS_TRY(const auto computed, compile(b.bind_computed(*nt, added)));
        std::vector<DepObject> checks;
        for (const auto& c: nt->checks) {
            if (std::ranges::find(t->checks, c.name, &Table::Check::name) == t->checks.end()) checks.push_back({DepObject::K::check, nt->oid, c.name});
        }
        if (!def && (rows.size() == 0 || !col.not_null) && computed.empty()) {
            LOGOS_TRY_VOID(st.redefine(key, nt));   // the rows read the new column as NULL
            LOGOS_TRY_VOID(rows_reread(st, *t));
            LOGOS_TRY_VOID(checks_hold(st, checks, ctx));
            return create_fkeys(st, key, ar_fkeys, true, ctx);   // FK1: ADD COLUMN ... REFERENCES
        }
        // The rows with the column's value: evaluated a row at a time.
        Rows out(types_of(*nt));
        Row r(t->cols.size()), nr(nt->cols.size());
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, r);
            std::copy(r.begin(), r.end(), nr.begin());
            nr.back() = Value::null_of(col.type.id);
            if (def) {
                LOGOS_TRY(nr.back(), eval(*def, RowRef{}, ctx));
            }
            LOGOS_TRY_VOID(rewritten_row(st, *t, r, *nt, added, computed, nr, ctx));
            LOGOS_TRY(uint32_t k, out.append(nr));
            (void)k;
        }
        LOGOS_TRY_VOID(st.rebuild(key, nt, out.size(), [&](size_t i, Row& row) { out.decode(i, row); }, all.second, false,
                                  [&](size_t i, Row& row) { rows.decode(i, row); }));
        LOGOS_TRY_VOID(rows_reread(st, *t));
        LOGOS_TRY_VOID(checks_hold(st, checks, ctx));
        return create_fkeys(st, key, ar_fkeys, true, ctx, ar.only());
    }
    // DROP: the rows without the column.
    std::vector<bool> kept(t->cols.size());
    for (size_t c = 0; c < t->cols.size(); c++) kept[c] = nt->find(t->cols[c].name) >= 0;
    Row r(t->cols.size());
    LOGOS_TRY_VOID(st.rebuild(key, nt, rows.size(), [&](size_t i, Row& row) {
        rows.decode(i, r);
        for (size_t c = 0, o = 0; c < r.size(); c++) {
            if (kept[c]) row[o++] = r[c];
        }
    }, all.second, false, [&](size_t i, Row& row) { rows.decode(i, row); }));
    return check_readers();
}

// TRUNCATE (run_ddl's).
Expected<void> run_truncate(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    std::vector<std::shared_ptr<Table>> ts;
    for (size_t i = 0; i < s.names().size(); i++) {
        const auto key = st.catalog().resolve(s.schemas()[i], s.names()[i]);
        auto t = st.catalog().table(key);
        bool only = i < s.only_names().size() && s.only_names()[i];
        if (only) {
            // An earlier name's partitions: this one already (ExecuteTruncate's relids).
            uint64_t self = t ? t->oid : 0;
            for (size_t j = 0; j < i && self; j++) {
                if (j < s.only_names().size() && s.only_names()[j]) continue;
                const auto ek = st.catalog().resolve(s.schemas()[j], s.names()[j]);
                uint64_t eo = 0;
                if (auto et = st.catalog().table(ek)) eo = et->oid;
                auto tree = eo ? partition_tree(st, eo) : Expected<std::shared_ptr<const PartTree>>(nullptr);
                if (tree && *tree) {
                    auto sub = partition_subtree(**tree, eo);
                    if (std::ranges::find(sub, self) != sub.end()) only = false;
                }
            }
        }
        if (t && t->part_spec && only) {
            return sql_error_detail_hint("42809", "cannot truncate only a partitioned table", "",
                                  "Do not specify the ONLY keyword, or use TRUNCATE ONLY on the partitions directly.");
        }
        if (!t) {
            // A view's or a catalog's (Q-R38: "does not exist").
            if (!key.empty() && st.catalog().external(key)) return catalog_write_denied(*p.engine, s.names()[i]);
            if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a table", s.names()[i]));
            return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schemas()[i], s.names()[i])));
        }
        if (t->matview()) return sql_error("42809", std::format("\"{}\" is not a table", s.names()[i]));   // G11
        LOGOS_TRY_VOID(check_any(*p.engine, t->oid, 'r', priv::truncate, "table", t->name));   // G7b2
        LOGOS_TRY_VOID(not_in_use(p, *t, "TRUNCATE"));
        ts.push_back(t);
    }
    // FK1: a table referenced by one not truncated: refused, or with
    // CASCADE that one truncated too (PostgreSQL's heap_truncate_check_FKs).
    for (size_t i = 0; i < ts.size(); i++) {
        // The children by OID (heap_truncate_find_FKs' order).
        auto refs = st.catalog().referencing(ts[i]->oid);
        std::ranges::sort(refs, {}, [](const auto& r) { return r.first->oid; });
        for (const auto& [child, fk]: refs) {
            if (std::ranges::any_of(ts, [&](const auto& x) { return x->oid == child->oid; })) continue;
            if (!s.cascade()) {
                return sql_error_detail_hint("0A000", "cannot truncate a table referenced in a foreign key constraint",
                                             std::format("Table \"{}\" references \"{}\".", child->name, ts[i]->name),
                                             std::format("Truncate table \"{}\" at the same time, or use TRUNCATE ... CASCADE.", child->name));
            }
            notice(p, "00000", std::format("truncate cascades to table \"{}\"", child->name));
            LOGOS_TRY_VOID(check_any(*p.engine, child->oid, 'r', priv::truncate, "table", child->name));   // G7b2
            ts.push_back(st.catalog().table(rel_key(child->schema, child->name)));
        }
    }
    // F5: BEFORE TRUNCATE triggers of every table, the truncations, then AFTER's (ExecuteTruncate's).
    // P1c3: a partitioned table's partitions too, each level's after
    // the one above (find_all_inheritors: by OID within a level).
    std::vector<std::shared_ptr<Table>> fired = ts;
    for (size_t i = 0; i < fired.size(); i++) {
        if (!fired[i]->part_spec) continue;
        LOGOS_TRY(auto parts, partition_keys_of(st, *fired[i]));
        std::vector<std::shared_ptr<Table>> kids;
        for (const auto& k: parts) {
            if (auto c = st.catalog().table(k)) kids.push_back(c);
        }
        std::ranges::sort(kids, {}, [&](const auto& c) { return st.catalog().pg_oid(c->oid); });
        for (auto& c: kids) {
            if (std::ranges::none_of(fired, [&](const auto& x) { return x->oid == c->oid; })) fired.push_back(c);
        }
    }
    for (auto& t: fired) {
        TriggerFire fire(p, ctx, *t, TrigTruncate);
        LOGOS_TRY_VOID(fire.statement('b'));
    }
    for (auto& t: ts) {
        LOGOS_TRY_VOID(st.truncate(*t));
        p.engine->truncated_in[t->oid] = p.engine->current_sub();
    }
    for (auto& t: fired) {
        TriggerFire fire(p, ctx, *t, TrigTruncate);
        LOGOS_TRY_VOID(fire.statement('a'));
    }
    // RESTART IDENTITY: the tables' sequences at their start, rolled
    // back with the transaction (PostgreSQL's new relfilenode, T1).
    if (s.restart_identity()) {
        for (const auto& q: st.catalog().contents().sequences) {
            if (std::ranges::none_of(ts, [&](const auto& t) { return t->oid == q->owner; })) continue;
            LOGOS_TRY_VOID(st.setval(*q, q->start, false, false));
        }
    }
    return {};
}

// DROP TABLE, DROP VIEW, DROP INDEX (run_ddl's).
Expected<void> run_drop_relation(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const NamedRef s(*p.stmt);   // B5b
    // The relations named, each of the statement's kind (a name not
    // there skipped under IF EXISTS).
    const char* kind = p.stmt->kind == SK::drop_table ? (s.matview() ? "materialized view" : "table") : p.stmt->kind == SK::drop_view ? "view" : "index";
    if (s.concurrently()) {   // P1c2a: DROP INDEX CONCURRENTLY (the plain drop here)
        if (st.in_transaction() || p.engine->implicit_block) {
            return sql_error("25001", "DROP INDEX CONCURRENTLY cannot run inside a transaction block");
        }
        if (s.names().size() != 1) return sql_error("0A000", "DROP INDEX CONCURRENTLY does not support dropping multiple objects");
        if (s.cascade()) return sql_error("0A000", "DROP INDEX CONCURRENTLY does not support CASCADE");
        const auto key = st.catalog().resolve(s.schemas()[0], s.names()[0]);
        if (const Index* ix = key.empty() ? nullptr : st.catalog().index(key)) {
            // (a temporary one's not concurrently: RemoveRelations)
            if (auto it = st.catalog().table(ix->table); it && it->part_spec && !SessionCatalog::is_temp_schema(st.catalog().schema_name(it->schema))) {
                return sql_error("42809", std::format("cannot drop partitioned index \"{}\" concurrently", ix->name));
            }
        }
    }
    std::vector<std::string> keys;
    for (size_t i = 0; i < s.names().size(); i++) {
        const auto key = st.catalog().resolve(s.schemas()[i], s.names()[i]);
        auto dt = st.catalog().table(key);
        const View* pv = st.catalog().view(key);
        const bool of_kind = p.stmt->kind == SK::drop_table ? (dt && dt->matview() == s.matview())   // G11
                           : p.stmt->kind == SK::drop_view ? bool(pv) : bool(st.catalog().index(key));
        const auto shown = SessionCatalog::shown(s.schemas()[i], s.names()[i]);
        if (key.empty() && p.stmt->kind == SK::drop_index) {
            // P1c2b: a key's index: its constraint's (an attached one's: its parent's).
            if (auto [t, u] = key_index_named(st, s.schemas()[i], s.names()[i]); u) {
                if (!u->parent.empty()) {
                    return sql_error_detail_hint("2BP01", std::format("cannot drop index {} because index {} requires it", u->name, u->parent), "",
                                                 std::format("You can drop index {} instead.", u->parent));
                }
                return sql_error_detail_hint("2BP01", std::format("cannot drop index {} because constraint {} on table {} requires it", u->name,
                                                                  u->name, t->name),
                                             "", std::format("You can drop constraint {} on table {} instead.", u->name, t->name));
            }
        }
        if (key.empty()) {
            const auto [what, code] = drop_missing(st, kind, s.schemas()[i], s.names()[i], p.stmt->kind == SK::drop_index ? "42704" : "42P01");
            if (s.if_exists()) {
                notice(p, "00000", std::format("{}, skipping", what));
                continue;
            }
            return sql_error(code, what);
        }
        if (!of_kind) {
            return sql_error_detail_hint("42809", std::format("\"{}\" is not a{} {}", shown, p.stmt->kind == SK::drop_index ? "n" : "", kind),
                                         "", drop_hint(st, key));
        }
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
    if (p.stmt->kind == SK::drop_index) {
        // P1c2a: an index attached to another goes with that one only.
        std::unordered_set<uint64_t> named;
        for (const auto& key: keys) {
            if (const Index* ix = st.catalog().index(key)) named.insert(ix->oid);
        }
        for (const auto& key: keys) {
            const Index* ix = st.catalog().index(key);
            if (!ix || !ix->parent || named.contains(ix->parent)) continue;
            const Index* up = index_of_rid(st, ix->parent);
            const std::string un = up ? up->name : std::string("?");
            return sql_error_detail_hint("2BP01", std::format("cannot drop index {} because index {} requires it", ix->name, un), "",
                                         std::format("You can drop index {} instead.", un));
        }
    }
    std::vector<DepObject> roots;
    for (const auto& key: keys) {
        if (auto t = st.catalog().table(key); t && p.stmt->kind == SK::drop_table) {
            LOGOS_TRY_VOID(not_in_use(p, *t, s.matview() ? "DROP MATERIALIZED VIEW" : "DROP TABLE"));
        }
        roots.push_back(*relation_object(st, key));
    }
    // Its partitions, sequences and row type go with a relation (S9b: drop_objects).
    std::vector<std::string> dropped;
    LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, roots, s.cascade(), &dropped));
    cascade_notice(p, dropped);
    return {};
}

// DROP SEQUENCE (run_ddl's).
Expected<void> run_drop_sequence(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const NamedRef s(*p.stmt);   // B5b
    std::vector<std::string> keys;
    for (size_t i = 0; i < s.names().size(); i++) {
        const auto key = st.catalog().resolve(s.schemas()[i], s.names()[i]);
        const auto shown = SessionCatalog::shown(s.schemas()[i], s.names()[i]);
        if (key.empty()) {
            const auto [what, code] = drop_missing(st, "sequence", s.schemas()[i], s.names()[i], "42P01");
            if (s.if_exists()) {
                notice(p, "00000", std::format("{}, skipping", what));
                continue;
            }
            return sql_error(code, what);
        }
        if (!st.catalog().sequence(key)) {
            return sql_error_detail_hint("42809", std::format("\"{}\" is not a sequence", shown), "", drop_hint(st, key));
        }
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
    std::vector<DepObject> roots;
    for (const auto& key: keys) roots.push_back(*relation_object(st, key));
    std::vector<std::string> dropped;
    LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, roots, s.cascade(), &dropped));
    cascade_notice(p, dropped);
    return {};
}

// CREATE SCHEMA (run_ddl's).
Expected<void> run_create_schema(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const NamedRef s(*p.stmt);   // B5b
    // H-R5: AUTHORIZATION's role owns it (CreateSchemaCommand: the
    // user must be able to SET ROLE it; no name: the role's).
    std::optional<std::pair<uint64_t, std::string>> auth;
    std::string sname = s.name();
    if (!s.target().empty()) {
        LOGOS_TRY(auto to, role_of_spec(*p.engine, s.target()));
        if (!can_set_role(st, current_who(*p.engine), to.first)) {
            return sql_error("42501", std::format("must be able to SET ROLE \"{}\"", to.second));
        }
        if (sname.empty()) sname = to.second;
        auth = to;
    }
    if (auth) {
        if (st.catalog().schema_oid(sname)) {
            if (s.if_not_exists()) {
                notice(p, "42P06", std::format("schema \"{}\" already exists, skipping", sname));
                return {};
            }
            return sql_error("42P06", std::format("schema \"{}\" already exists", sname));
        }
        if (sname.starts_with("pg_")) {
            return sql_error_detail("42939", std::format("unacceptable schema name \"{}\"", sname),
                                    "The prefix \"pg_\" is reserved for system schemas.");
        }
        LOGOS_TRY_VOID(st.create_schema(sname));
        auto o = st.catalog().schema_oid(sname);
        const uint64_t from = st.catalog().owner_of(*o);
        if (from != auth->first) {
            LOGOS_TRY_VOID(st.set_owner(*o, auth->first));
            LOGOS_TRY_VOID(acl_new_owner(st, *o, from, auth->first));
        }
        return schema_elements_run(p, ctx, sname);
    }
    if (st.catalog().schema_oid(s.name())) {
        if (s.if_not_exists()) {
            notice(p, "42P06", std::format("schema \"{}\" already exists, skipping", s.name()));
            return {};
        }
        return sql_error("42P06", std::format("schema \"{}\" already exists", s.name()));
    }
    if (s.name().starts_with("pg_")) {
        return sql_error_detail("42939", std::format("unacceptable schema name \"{}\"", s.name()),
                                "The prefix \"pg_\" is reserved for system schemas.");
    }
    LOGOS_TRY_VOID(st.create_schema(s.name()));
    return schema_elements_run(p, ctx, s.name());
}

// DROP SCHEMA (run_ddl's).
Expected<void> run_drop_schema(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const NamedRef s(*p.stmt);   // B5b
    for (const auto& name: s.names()) {
        const auto oid = st.catalog().schema_oid(name);
        if (!oid) {
            if (s.if_exists()) {
                notice(p, "00000", std::format("schema \"{}\" does not exist, skipping", name));
                continue;
            }
            return sql_error("3F000", std::format("schema \"{}\" does not exist", name));
        }
        if (*oid == PgCatalogOid) {
            return sql_error("2BP01", std::format("cannot drop schema {} because it is required by the database system", name));
        }
        // E1: an extension turned on in it goes with it (CASCADE).
        std::vector<std::shared_ptr<const Extension>> exts;
        for (auto& x: st.catalog().extensions()) {
            if (x->schema == *oid) exts.push_back(std::move(x));
        }
        if (!exts.empty() && !s.cascade()) {
            std::string detail;
            for (const auto& x: exts) detail += std::format("{}extension {} depends on schema {}", detail.empty() ? "" : "\n", x->name, name);
            return sql_error_detail_hint("2BP01", std::format("cannot drop schema {} because other objects depend on it", name), detail,
                                         "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        for (const auto& x: exts) {
            LOGOS_TRY_VOID(st.drop_extension(x->oid));
            notice(p, "00000", std::format("drop cascades to extension {}", x->name));
        }
        // FTS3: its text search objects (configurations, then dictionaries,
        // templates, parsers: the users before the used); another
        // schema's configuration of one of its dictionaries goes too.
        {
            std::vector<std::shared_ptr<const tsearch::Object>> tso;
            for (char k: {'c', 'd', 't', 'p'}) {
                for (auto& o: st.catalog().ts_objects(k)) {
                    if (o->schema == *oid) tso.push_back(std::move(o));
                }
            }
            if (!tso.empty()) {
                std::vector<std::shared_ptr<const tsearch::Object>> all;
                auto add = [&](std::shared_ptr<const tsearch::Object> o) {
                    if (std::ranges::none_of(all, [&](const auto& x) { return x->rid == o->rid; })) all.push_back(std::move(o));
                };
                for (const auto& o: tso) {
                    for (auto& u: ts_users(st, *o)) {
                        for (auto& uu: ts_users(st, *u)) add(std::move(uu));
                        add(std::move(u));
                    }
                    add(o);
                }
                if (!s.cascade()) {
                    std::string detail;
                    for (const auto& o: tso) {
                        detail += std::format("{}{} depends on schema {}", detail.empty() ? "" : "\n", ts_desc(st, *o), name);
                    }
                    // N-R3: and what names them in its expressions (findDependentObjects' lines).
                    for (const auto& o: all) {
                        for (const auto& [r, l]: ts_literal_dependents(st, *o)) detail += "\n" + l;
                    }
                    return sql_error_detail_hint("2BP01", std::format("cannot drop schema {} because other objects depend on it", name), detail,
                                                 "Use DROP ... CASCADE to drop the dependent objects too.");
                }
                for (const auto& o: all) {
                    if (auto lits = ts_literal_dependents(st, *o); !lits.empty()) {
                        std::string detail;
                        for (const auto& [r, l]: lits) detail += (detail.empty() ? "" : "\n") + l;
                        return sql_error_detail("0A000", std::format("DROP SCHEMA ... CASCADE of {} {} that other objects' expressions name is not supported",
                                                                     tsearch::kind_words(o->kind), o->name), detail);
                    }
                }
                std::ranges::stable_sort(all, {}, [](const auto& o) { return o->kind == 'c' ? 0 : o->kind == 'd' ? 1 : o->kind == 't' ? 2 : 3; });
                std::vector<std::string> gone;
                for (const auto& o: all) {
                    gone.push_back(ts_desc(st, *o));
                    LOGOS_TRY_VOID(st.drop_ts_object(o->rid));
                }
                cascade_notice(p, gone);
            }
        }
        // G15: its collations. They go after what uses them in it.
        std::vector<std::shared_ptr<const UserCollation>> colls;
        for (auto& c: st.catalog().user_collations()) {
            if (c->schema == *oid) colls.push_back(std::move(c));
        }
        const auto described_coll = [&](const UserCollation& c) {
            const auto& path = st.catalog().search_path();
            const bool visible = std::ranges::find(path, name) != path.end();
            return "collation " + (visible ? std::string() : sql_ident(name) + ".") + sql_ident(c.name);
        };
        if (!colls.empty() && !s.cascade()) {
            std::string detail;
            for (const auto& c: colls) detail += std::format("{}{} depends on schema {}", detail.empty() ? "" : "\n", described_coll(*c), name);
            return sql_error_detail_hint("2BP01", std::format("cannot drop schema {} because other objects depend on it", name), detail,
                                         "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        std::vector<std::string> dropped;
        LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, {DepObject{DepObject::K::schema, *oid, {}}}, s.cascade(), &dropped));
        for (const auto& c: colls) {
            LOGOS_TRY_VOID(drop_collation_users(p, ctx, *c, dropped));
            dropped.push_back(described_coll(*c));
            LOGOS_TRY_VOID(st.drop_collation(c->oid));
        }
        cascade_notice(p, dropped);
    }
    return {};
}

// RENAME (run_ddl's).
Expected<void> run_rename(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const NamedRef s(*p.stmt);   // B5b
    if (s.object_kind() == "type" || s.object_kind() == "domain") {
        // G3: a type's name is in its tables' SQL (not built yet).
        if (!st.catalog().user_type_named(s.schema(), s.name())) {
            return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(s.schema(), s.name())));
        }
        return sql_error("0A000", std::format("ALTER {} ... RENAME TO is not supported yet", s.object_kind() == "type" ? "TYPE" : "DOMAIN"));
    }
    // PostgreSQL's: ALTER TABLE and ALTER INDEX rename any relation,
    // ALTER VIEW only a view.
    const auto key = st.catalog().resolve(s.schema(), s.name());
    const auto shown = SessionCatalog::shown(s.schema(), s.name());
    if (key.empty()) {
        // S16: a key's index, renamed with its constraint.
        if (auto [t, u] = key_index_named(st, s.schema(), s.name()); u) {
            const auto& k = s.object_kind();
            if (k == "view" || k == "sequence" || k == "materialized view") return sql_error("42809", std::format("\"{}\" is not a {}", shown, k));
            LOGOS_TRY_VOID(must_own(*p.engine, t->oid, "index", u->name));
            return rename_key(st, rel_key(t->schema, t->name), std::string(u->name), std::string(s.target()));
        }
        if (s.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    if (s.object_kind() == "view" && !st.catalog().view(key)) {
        return sql_error("42809", std::format("\"{}\" is not a view", shown));
    }
    if (s.object_kind() == "materialized view") {   // G11
        auto mt = st.catalog().table(key);
        if (!mt || !mt->matview()) return sql_error("42809", std::format("\"{}\" is not a materialized view", shown));
    }
    if (s.object_kind() == "sequence" && !st.catalog().sequence(key)) {
        return sql_error("42809", std::format("\"{}\" is not a sequence", shown));
    }
    if (st.catalog().external(key)) {
        return sql_error("42809", std::format("\"{}\" is not a table", shown));
    }
    if (name_taken(st, key_schema(key), s.target())) {
        return sql_error("42P07", std::format("relation \"{}\" already exists", s.target()));
    }
    return st.rename(key, s.target());
}

// CREATE INDEX (run_ddl's).
Expected<void> run_create_index(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const Stmt& s = *p.stmt;
    const IndexRef ir(s);   // B5f
    const std::vector<std::string> ir_cols = ir.cols().strings();
    const std::vector<std::string> ir_opclasses = ir.opclasses().strings();
    const auto ir_opclass_params = ir.opclass_params();
    const auto ir_index_exprs = ir.index_exprs();
    const auto ir_index_options = ir.index_options();
    const auto ir_index_pos = ir.index_pos();
    const auto ir_index_order_written = ir.index_order_written();
    const auto ir_index_include = ir.index_include();
    const auto ir_index_include_pos = ir.index_include_pos();
    const auto ir_index_include_bad = ir.index_include_bad();
    const auto ir_reloptions = ir.reloptions();
    const auto ir_where = ir.where();
    if (ir.concurrently() && (st.in_transaction() || p.engine->implicit_block)) {
        return sql_error("25001", "CREATE INDEX CONCURRENTLY cannot run inside a transaction block");
    }
    const auto tkey = st.catalog().resolve(ir.table_schema(), ir.table());
    auto t = st.catalog().table(tkey);
    if (!t) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(ir.table_schema(), ir.table())));
    }
    if (ir.concurrently() && t->part_spec) {   // P1c2a
        return sql_error("0A000", std::format("cannot create index on partitioned table \"{}\" concurrently", t->name));
    }
    LOGOS_TRY_VOID(not_in_use(p, *t, "CREATE INDEX"));
    Index ix;
    ix.table = tkey;
    ix.unique = ir.unique();
    if (ir_cols.size() > MaxIndexColumns) {
        return sql_error("54011", std::format("cannot use more than {} columns in an index", MaxIndexColumns));
    }
    // G10: a column, or an expression's key (its column -1); the
    // options, the predicate, the storage parameters.
    std::vector<std::string> key_names;
    std::vector<SqlType> key_types;   // FTS4: a GIN index's key's
    for (size_t k = 0; k < ir_cols.size(); k++) {
        ExprH e = k < ir_index_exprs.size() ? ir_index_exprs[k] : ExprH();
        std::string col_name = ir_cols[k];
        // H-R7: an expression that is a column of the table is that
        // column's key (PostgreSQL's ComputeIndexAttrs: a Var).
        if (e && e->kind() == EK::column && !e->star() && (e->qual().empty() || e->qual() == t->name)) {
            col_name = e->text();
            e = nullptr;
        }
        if (e) {
            TextPool bp;
            std::vector<SqlType> pts;
            Binder b(st, bp, pts);
            LOGOS_TRY(auto x, b.bind_index_part(*e, *t, false, true, k < ir_index_pos.size() ? ir_index_pos[k] : Pos{}));
            if (x->get_type().id == TypeId::json || x->get_type().id == TypeId::jsonpath) {
                return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"btree\"",
                                                                  type_name(x->get_type())), {},
                                             "You must specify an operator class for the index or define a default operator class for the data type.");
            }
            if (ir.unique()) {
                LOGOS_TRY_VOID(deterministic_key("expr", x->get_type()));
            }
            LOGOS_TRY_VOID(pattern_opclass_ok(k < ir_opclasses.size() ? ir_opclasses[k] : std::string(), x->get_type()));
            key_types.push_back(x->get_type());
            ix.cols.push_back(-1);
            ix.exprs.push_back(e);
            // PostgreSQL's FigureIndexColname: a call's name, else "expr".
            key_names.push_back(index_key_label(*e));
            continue;
        }
        const auto& c = col_name;
        const int i = t->find(c);
        if (i < 0) {   // H-R7: at the column's place
            auto m = std::format("column \"{}\" does not exist", c);
            if (k < ir_index_pos.size() && ir_index_pos[k]) return sql_error_at("42703", std::move(m), ir_index_pos[k]);
            return sql_error("42703", std::move(m));
        }
        if (t->cols[size_t(i)].gen_kind == 'v') return sql_error("0A000", "indexes on virtual generated columns are not supported");   // H-R4
        if (ir.unique()) {
            LOGOS_TRY_VOID(deterministic_key(c, t->cols[size_t(i)].type));
        }
        LOGOS_TRY_VOID(pattern_opclass_ok(k < ir_opclasses.size() ? ir_opclasses[k] : std::string(), t->cols[size_t(i)].type));
        key_types.push_back(t->cols[size_t(i)].type);
        ix.cols.push_back(i);
        ix.exprs.push_back(nullptr);
        key_names.push_back(c);
    }
    // PB4: INCLUDE's columns (any type: not in the index's order), in its
    // name (ChooseIndexColumnNames'); with the keys at most 32.
    for (size_t k = 0; k < ir_index_include.size(); k++) {
        const auto& c = ir_index_include[k];
        const uint8_t bad = k < ir_index_include_bad.size() ? ir_index_include_bad[k] : 0;
        const Pos at = k < ir_index_include_pos.size() ? ir_index_include_pos[k] : Pos{};
        if (bad == 1) return sql_error_at("0A000", "expressions are not supported in included columns", at);
        const int i = t->find(c);
        if (i < 0) return sql_error_at("42703", std::format("column \"{}\" does not exist", c), at);
        if (bad) {
            static constexpr const char* what[] = {"", "", "a collation", "an operator class", "ASC/DESC options", "NULLS FIRST/LAST options"};
            return sql_error_at("42P17", std::format("including column does not support {}", what[bad]), at);
        }
        if (t->cols[size_t(i)].gen_kind == 'v') return sql_error("0A000", "indexes on virtual generated columns are not supported");
        ix.include.push_back(i);
        key_names.push_back(c);
    }
    if (ix.cols.size() + ix.include.size() > MaxIndexColumns) {
        return sql_error("54011", std::format("cannot use more than {} columns in an index", MaxIndexColumns));
    }
    if (ir.unique() && t->part_spec) {   // P1b
        LOGOS_TRY_VOID(check_part_unique(st, *t, nullptr, ix.cols, "UNIQUE"));
    }
    if (ir_where) {
        TextPool bp;
        std::vector<SqlType> pts;
        Binder b(st, bp, pts);
        LOGOS_TRY(auto x, b.bind_index_part(*ir_where, *t, true, true));
        (void)x;
        ix.where = ir_where;
    }
    ix.nulls_not_distinct = ir.nulls_not_distinct() && ir.unique();
    if (!ix.derived()) ix.exprs.clear();
    LOGOS_TRY_VOID(l3::check_index(*t, ix));
    ix.options = ir_index_options;
    if (std::ranges::all_of(ix.options, [](int16_t o) { return o == 0; })) ix.options.clear();
    ix.reloptions = ir_reloptions;
    // R2 (docs/sql-fts-extensions-design.md): USING gist (col gist_trgm_ops) is
    // built as gin_trgm_ops's inverted index (the same rows; ordered
    // distances <-> sort). Another gist opclass: gist's refusal below.
    // A gist index with an operator class: gist_trgm_ops's, another's 42704 below.
    // FTS4: a gist index of a tsvector (tsquery) column, tsvector_ops (tsquery_ops)
    // its default, built as GIN too.
    const bool ts_column = key_types.size() == 1 && (key_types[0].id == TypeId::tsvector || key_types[0].id == TypeId::tsquery);
    const bool trgm_gist = ir.object_kind() == "gist" && ((ir_opclasses.size() == 1 && !ir_opclasses[0].empty()) || ts_column);
    const bool gin = ir.object_kind() == "gin" || trgm_gist;
    if (!gin && std::ranges::any_of(ir_opclasses, [](const std::string& o) { return !o.empty(); })) {
        // N-R1: a btree or hash index's operator classes are the method's.
        if (ir.object_kind().empty() || ir.object_kind() == "btree" || ir.object_kind() == "hash") {
            const bool h = ir.object_kind() == "hash";
            for (const auto& o: ir_opclasses) {
                if (!o.empty() && !btree_hash_opclass(h, o)) {
                    return sql_error("42704", std::format("operator class \"{}\" does not exist for access method \"{}\"", o, h ? "hash" : "btree"));
                }
            }
        }
        ix.opclasses = ir_opclasses;   // H-R7: kept, shown
    }
    LOGOS_TRY_VOID(check_reloptions(ix.reloptions, gin ? 'g' : 'i'));
    // R2: an operator class's parameters: gist_trgm_ops's siglen, (FTS4) gist
    // tsvector_ops's, no other's; in order, as parseLocalRelOptions reads them.
    for (size_t k = 0; k < ir_opclass_params.size(); k++) {
        const auto& ps = ir_opclass_params[k];
        if (ps.empty()) continue;
        const std::string& written = k < ir_opclasses.size() ? ir_opclasses[k] : std::string();
        const std::string oc = written.substr(written.rfind('.') == std::string::npos ? 0 : written.rfind('.') + 1);
        if (!(trgm_gist && (oc == "gist_trgm_ops" || oc == "tsvector_ops"))) {
            // N-R1: generate_opclass_name under the build's restricted search
            // path (pg_catalog): pg_trgm's qualified by its schema.
            std::string shown = oc;
            if (auto x = st.catalog().extension("pg_trgm"); x && (oc == "gin_trgm_ops" || oc == "gist_trgm_ops")) {
                shown = st.catalog().schema_name(x->schema) + "." + oc;
            }
            return sql_error("22023", std::format("operator class {} has no options", shown));
        }
        bool seen = false;
        for (const auto& [name, value]: ps) {
            if (name != "siglen") return sql_error("22023", std::format("unrecognized parameter \"{}\"", name));
            if (seen) return sql_error("22023", std::format("parameter \"{}\" specified more than once", name));
            seen = true;
            int64_t v = 0;
            auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
            if (ec != std::errc{} || end != value.data() + value.size()) {
                return sql_error("22023", std::format("invalid value for integer option \"siglen\": {}", value));
            }
            if (v < 1 || v > 2024) {
                return sql_error_detail("22023", std::format("value {} out of bounds for option \"siglen\"", value),
                                        "Valid values are between \"1\" and \"2024\".");
            }
        }
    }
    if (!ix.include.empty() && (ir.object_kind() == "gin" || ir.object_kind() == "hash" || ir.object_kind() == "brin")) {
        // PB4: btree's, gist's and spgist's only (amcaninclude).
        return sql_error("0A000", std::format("access method \"{}\" does not support included columns", ir.object_kind()));
    }
    if (gin) {
        const char* am = trgm_gist ? "gist" : "gin";
        if (!ix.include.empty()) return sql_error("0A000", std::format("included columns of a {} index are not supported", am));   // PB4
        // GIN (docs/sql-gin-design.md, G2): one column of jsonb or an array.
        if (ix.unique) return sql_error("0A000", std::format("access method \"{}\" does not support unique indexes", am));
        if (ix.cols.size() != 1) {
            // PostgreSQL's order: each key's operator class first.
            for (size_t k = 0; k < key_types.size(); k++) {
                const std::string ock = k < ir_opclasses.size() ? ir_opclasses[k] : std::string();
                if (ock.empty() && !gin_opclass("", key_types[k].id)) {
                    return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"{}\"",
                                                                      type_name(key_types[k]), am), {},
                                                 "You must specify an operator class for the index or define a default operator class for the data type.");
                }
            }
            return sql_error("0A000", std::format("a {} index of more than one column is not supported", am));
        }
        // N-R4: ComputeIndexAttrs: a method without ordering refuses ASC / DESC
        // and NULLS FIRST / LAST, at the key.
        for (size_t k = 0; k < ir_index_order_written.size(); k++) {
            if (!ir_index_order_written[k]) continue;
            const Pos at = k < ir_index_pos.size() ? ir_index_pos[k] : Pos{};
            return sql_error_at("0A000", std::format("access method \"{}\" does not support {} options", am,
                                                     ir_index_order_written[k] & 1 ? "ASC/DESC" : "NULLS FIRST/LAST"), at);
        }
        // FTS4: on an expression (to_tsvector('english', body)), not with a predicate.
        if (ix.where || ix.nulls_not_distinct) {
            return sql_error("0A000", std::format("a {} index with a predicate is not supported", am));
        }
        struct { SqlType type; } col{key_types.at(0)};
        const std::string written = ir_opclasses.empty() ? std::string{} : ir_opclasses[0];
        // N-R1: ResolveOpClass by name: qualified, its schema's (pg_catalog's
        // or pg_trgm's extension's); bare, the search path's.
        std::string oc = written;
        bool visible = true;
        if (const auto dot = written.rfind('.'); dot != std::string::npos) {
            oc = written.substr(dot + 1);
            const std::string schema = written.substr(0, dot);
            // LookupExplicitNamespace: a schema that does not exist first.
            if (!st.catalog().schema_oid(schema)) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
            const auto x = st.catalog().extension("pg_trgm");
            const bool trgm_name = oc == "gin_trgm_ops" || oc == "gist_trgm_ops";
            visible = trgm_name ? x && st.catalog().schema_name(x->schema) == schema : schema == "pg_catalog";
        }
        else if (oc == "gin_trgm_ops" || oc == "gist_trgm_ops") {
            const auto x = st.catalog().extension("pg_trgm");
            visible = x && std::ranges::contains(st.catalog().function_schema_oids(), x->schema);
        }
        if (!visible) return sql_error("42704", std::format("operator class \"{}\" does not exist for access method \"{}\"", written, am));
        auto c = gin_opclass(oc, col.type.id);
        // pg_trgm's while the extension is on; gin_trgm_ops gin's, gist_trgm_ops gist's.
        // FTS4: tsvector_ops either's, tsquery_ops gist's.
        if (c == GinOpclass::trgm_ops ? !st.catalog().extension("pg_trgm") || (oc == "gist_trgm_ops") != trgm_gist
            : c == GinOpclass::tsvector_ops ? false
            : c == GinOpclass::tsquery_ops ? !trgm_gist
            : trgm_gist) {
            c.reset();
        }
        if (!c) {
            if (!oc.empty()) {   // named as written (ResolveOpClass's NameListToString)
                return sql_error("42704", std::format("operator class \"{}\" does not exist for access method \"{}\"", written, am));
            }
            return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"{}\"",
                                                              type_name(col.type), am), {},
                                         "You must specify an operator class for the index or define a default operator class for the data type.");
        }
        const bool fits = *c == GinOpclass::array_ops ? col.type.id == TypeId::array
                        : *c == GinOpclass::trgm_ops ? col.type.id == TypeId::text || col.type.id == TypeId::varchar
                        : *c == GinOpclass::tsvector_ops ? col.type.id == TypeId::tsvector
                        : *c == GinOpclass::tsquery_ops ? col.type.id == TypeId::tsquery
                        : col.type.id == TypeId::jsonb;
        if (!fits) {
            return sql_error("42804", std::format("operator class \"{}\" does not accept data type {}", written, type_name(col.type)));
        }
        ix.gin = true;
        ix.gist = trgm_gist;
        ix.opclass = oc;
        // An expression's index keeps its operator class written (its type is the
        // expression's: index_sql writes it, a load reads it).
        if (ix.derived() && ix.opclass.empty()) ix.opclass = std::string(gin_opclass_name(*c));
        if (!ir_opclass_params.empty()) ix.opclass_params = ir_opclass_params[0];
    }
    else {
        std::vector<int> plain;
        for (int c: ix.cols) {
            if (c >= 0) plain.push_back(c);
        }
        LOGOS_TRY_VOID(keyable(*t, plain));
    }
    if (!ir.object_kind().empty() && ir.object_kind() != "btree" && ir.object_kind() != "hash" && !gin) {
        // The engine's indexes are ordered B+trees: hash's is one too.
        const auto& m = ir.object_kind();
        if (m == "gist" || m == "spgist" || m == "brin") {
            return sql_error("0A000", std::format("access method \"{}\" is not supported", m));
        }
        return sql_error("42704", std::format("access method \"{}\" does not exist", m));
    }
    ix.name = ir.name().empty() ? index_name(*t, key_names, st) : ir.name();
    if (name_taken(st, t->schema, ix.name)) {
        if (ir.if_not_exists()) {
            notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", ix.name));
            return {};
        }
        return sql_error("42P07", std::format("relation \"{}\" already exists", ix.name));
    }
    ix.sql = s.text;
    // A GIN key's class named with its schema (public.gin_trgm_ops) is stored
    // resolved: the loader reads the class from this SQL.
    const bool qualified_class = ix.gin && !ir_opclasses.empty() && ir_opclasses[0] != ix.opclass;
    if (ir.name().empty() || ix.derived() || !ix.options.empty() || !ix.reloptions.empty() || qualified_class) {
        // The catalog's SQL names the index (G10: and its parts, as made again).
        ix.sql = index_sql(ix, *t, st.catalog().schema_name(t->schema));
    }
    if (ix.unique && !ix.derived()) {
        UniqueKey u{ix.name, ix.cols};
        RowSet set = key_set(*t, u);
        bool dup = false;
        std::string detail;
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t, RowRef r) -> Expected<bool> {
            if (auto k = key_of(u, r)) {
                LOGOS_TRY(bool fresh, set.insert(*k));
                if (!fresh) {
                    dup = true;
                    // PostgreSQL's DETAIL: the key's values (the row's views valid here).
                    Row full(t->cols.size());
                    for (size_t j = 0; j < u.cols.size(); j++) full[size_t(u.cols[j])] = (*k)[j];
                    detail = std::format("{} is duplicated.", fk_key_detail(*t, u.cols, full));
                    return false;
                }
            }
            return true;
        }));
        if (dup) {
            return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", ix.name), detail),
                         rel_object(&st, *t, {}, ix.name));
        }
    }
    if (t->part_spec) {
        // P1c2a: a partitioned index (no container), then its
        // partitions' (DefineIndex); ON ONLY: none, invalid when the
        // table has partitions.
        LOGOS_TRY(auto parts, partition_keys_of(st, *t));
        ix.valid = !(ir.only() && !parts.empty());
        const auto key = rel_key(t->schema, ix.name);
        LOGOS_TRY_VOID(st.create_index(std::move(ix)));
        if (ir.only()) return {};
        return index_partitions(st, *t, key);
    }
    return st.create_index(std::move(ix));
}

// V-a (docs/sql-datalog-views-design.md, 3): a Datalog program reads a column that is never NULL
// without a word, and no longer binds once the column may be. Then `what` is refused, and the
// error undoes the statement.
static Expected<void> programs_bind(Storage& st, const std::string& relation, std::string_view column, const std::string& what)
{
    std::vector<std::string> todo{relation};
    while (!todo.empty()) {
        const auto at = std::move(todo.back());
        todo.pop_back();
        LOGOS_TRY(auto deps, st.dependents(at));
        for (const auto& [reader, oid]: deps) {
            if (auto pt = st.catalog().table(reader); pt && pt->partition()) todo.push_back(reader);
            else if (!reader_shape(st, reader)) {
                return sql_error_detail_hint("2BP01", std::format("cannot {} because {} counts on it", what, described(st, reader)), "",
                                             std::format("Say in its program what a NULL means: \"{0} or <constant>\" puts the constant in its place, "
                                                         "\"{0} not null\" leaves such rows out.", column));
            }
        }
    }
    return {};
}

// QC1: a temporary relation among those that the definition's programs name without a word.
static std::optional<std::pair<std::string, std::string>> temp_read_by_programs(const Storage& st, const Resolutions& rec)
{
    for (const auto& [at, q]: rec.programs) {
        for (const auto& [schema, name]: query_relations(*q)) {
            const auto key = st.catalog().resolve(schema, name);
            const auto t = key.empty() ? nullptr : st.catalog().table(key);
            const View* const v = key.empty() || t ? nullptr : st.catalog().view(key);
            if (SessionCatalog::is_temp_id(t ? t->oid : v ? v->oid : 0)) return std::pair{std::string(t ? "table" : "view"), name};
        }
    }
    return std::nullopt;
}

// CREATE VIEW (run_ddl's).
Expected<void> run_create_view(Prepared& p, [[maybe_unused]] Ctx& ctx)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const Stmt& s = *p.stmt;
    const ViewRef vr(s);   // B5g1
    const std::vector<std::string> vr_cols = vr.cols();
    // A view reading a temporary relation is temporary (PostgreSQL's, with a NOTICE).
    bool temp = vr.temp();
    if (!temp) {
        LOGOS_TRY(auto read, st.temp_relation_read(s.text));
        if (read) {
            temp = true;
            notice(p, "00000", std::format("view \"{}\" will be a temporary view", std::string_view(vr.name())),
                   std::format("It depends on temporary {} {}.", read->first, read->second));
        }
    }
    uint64_t schema = 0;
    std::string key;
    const View* old = nullptr;
    auto place = [&]() -> Expected<void> {
        LOGOS_TRY(schema, creation_schema(st, vr, temp, temp && !vr.temp()));
        key = rel_key(schema, vr.name());
        old = vr.or_replace() ? st.catalog().view(key) : nullptr;
        if (!old && name_taken(st, schema, vr.name())) {
            if (vr.or_replace() && (st.catalog().table(key) || st.catalog().index(key))) {
                return sql_error("42809", std::format("\"{}\" is not a view", vr.name()));
            }
            return sql_error("42P07", std::format("relation \"{}\" already exists", vr.name()));
        }
        return {};
    };
    LOGOS_TRY_VOID(place());
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;   // G16: a view's definition reads no policy (applied when it is read)
    b.check_populated = false;   // H-R7: checked when the view is read
    // H-R1: PostgreSQL's DefineView check (before the query's analysis's).
    if (std::ranges::any_of(QueryRef(statement_query(s)).with(), [](const CteRef c) { return c.modifies(); })) {
        return sql_error("0A000", "views must not contain data-modifying statements in WITH");
    }
    Resolutions rec;   // M3 Q3: what its query names, for its tree
    b.resolutions = &rec;
    b.defines = std::string(vr.name());
    LOGOS_TRY(auto plan, compile(b.bind_query(*statement_query(s))));
    b.resolutions = nullptr;
    if (const auto read = temp ? std::nullopt : temp_read_by_programs(st, rec)) {
        temp = true;
        notice(p, "00000", std::format("view \"{}\" will be a temporary view", std::string_view(vr.name())),
               std::format("It depends on temporary {} {}.", read->first, read->second));
        LOGOS_TRY_VOID(place());
    }
    if (!temp && b.temp_function) {
        // X1: one calling a temporary function is temporary too.
        const Function& tf = *b.temp_function;
        temp = true;
        notice(p, "00000", std::format("view \"{}\" will be a temporary view", std::string_view(vr.name())),
               std::format("It depends on temporary {} {}.{}({}).", tf.kind == 'p' ? "procedure" : "function",
                           st.catalog().schema_name(tf.schema), tf.name, function_args_text(tf, false, false, false)));
        LOGOS_TRY_VOID(place());
    }
    if (vr_cols.size() > plan->names.size()) {
        return sql_error("42601", "CREATE VIEW specifies more column names than columns");
    }
    // A view's columns are a relation's: their names distinct (Q-R37;
    // CheckAttributeNamesTypes').
    for (size_t i = 0; i < plan->names.size(); i++) {
        const std::string& ni = i < vr_cols.size() ? vr_cols[i] : plan->names[i];
        for (size_t j = 0; j < i; j++) {
            if ((j < vr_cols.size() ? vr_cols[j] : plan->names[j]) == ni) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", ni));
            }
        }
    }
    // A view's columns are a relation's: no pseudo-type (Q-R28; CheckAttributeType's).
    for (size_t i = 0; i < plan->types.size(); i++) {
        const SqlType t = plan->types[i];
        if (t.id == TypeId::record || (t.id == TypeId::array && t.elem == TypeId::record)) {
            LOGOS_TRY_VOID(storable(i < vr_cols.size() ? vr_cols[i] : plan->names[i], t));
        }
    }
    // H-R5: its options (view_reloptions); P1a: WITH CHECK OPTION needs
    // an automatically updatable view (DefineView: the updatability
    // first, then the values).
    auto vopts = vr.reloptions();
    View v;
    v.name = std::string(vr.name());
    v.schema = schema;
    v.cols = vr_cols;
    v.query = statement_query(s);   // B3f2: its L2 query, the statement's document kept
    v.sql = s.text;
    {
        // M3 Q3: its query's tree.
        l3::Scope sc;
        sc.cat = &st.catalog().cat();
        sc.rec = &rec;
        const auto path = st.catalog().search_schema_oids();   // S8
        sc.path = &path;
        LOGOS_TRY(auto doc, l3::query_of(*statement_query(s), sc));
        v.def = std::make_shared<const logos::writ::WritCtr>(std::move(doc));
    }
    if (std::ranges::any_of(vopts, [](const auto& o) { return o.first == "check_option"; })) {
        if (const char* why = view_not_updatable(st, v, true)) {
            return sql_error_detail_hint("0A000", "WITH CHECK OPTION is supported only on automatically updatable views", "", why);
        }
    }
    LOGOS_TRY_VOID(check_reloptions(vopts, 'v'));
    // P1a: WITH CHECK OPTION after the query kept as its option.
    if (std::ranges::any_of(vopts, [](const auto& o) { return o.first == "check_option"; })) {
        LOGOS_TRY(v.sql, view_sql_with(st, v, vopts));
    }
    v.options = std::move(vopts);
    if (old) {
        // PostgreSQL's rule: the old columns stay, in their places, of
        // their names and types; new ones may follow.
        TextPool opool;
        std::vector<SqlType> opts;
        Binder ob(st, opool, opts);
        LOGOS_TRY(auto oplan, compile(ob.bind_query(*old->query)));
        auto names_of = [](const Plan& p, const std::vector<std::string>& cols) {
            auto n = p.names;
            for (size_t i = 0; i < cols.size() && i < n.size(); i++) n[i] = cols[i];
            return n;
        };
        const auto on = names_of(*oplan, old->cols), nn = names_of(*plan, vr_cols);
        if (nn.size() < on.size()) return sql_error("42P16", "cannot drop columns from view");
        for (size_t i = 0; i < on.size(); i++) {
            if (on[i] != nn[i]) {
                return sql_error_detail_hint("42P16", std::format("cannot change name of view column \"{}\" to \"{}\"", on[i], nn[i]), "",
                                             "Use ALTER VIEW ... RENAME COLUMN ... to change name of view column instead.");
            }
            if (oplan->types[i].id != plan->types[i].id || oplan->types[i].elem != plan->types[i].elem) {
                return sql_error("42P16", std::format("cannot change data type of view column \"{}\" from {} to {}", on[i],
                                                      type_name(oplan->types[i]), type_name(plan->types[i])));
            }
        }
        const bool never_null = is_program(*old->query) && !is_program(*v.query);
        const uint64_t oid = old->oid;
        LOGOS_TRY_VOID(st.replace_view(key, std::move(v)));
        if (nn.size() > on.size()) { LOGOS_TRY_VOID(st.reread_row(oid)); }   // S19
        if (never_null) {
            LOGOS_TRY_VOID(programs_bind(st, key, "<column>", std::format("replace the Datalog program of view \"{}\" by an SQL query, whose columns may be NULL,", vr.name())));
        }
        return {};
    }
    return st.create_view(std::move(v));
}

// ALTER TABLE (run_ddl's).
Expected<void> run_alter_table(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const AlterRef ar(*p.stmt);
    const auto key = st.catalog().resolve(ar.schema(), ar.name());
    const auto before = key.empty() ? nullptr : st.catalog().table(key);
    LOGOS_TRY_VOID(alter_table_action(p, ctx));
    // Whatever action it was that took a NOT NULL away.
    const auto after = before ? st.catalog().table(key) : nullptr;
    if (!after || after == before) return {};
    for (const auto& c: before->cols) {
        const int i = c.not_null ? after->find(c.name) : -1;
        if (i < 0 || after->cols[size_t(i)].not_null) continue;
        LOGOS_TRY_VOID(programs_bind(st, key, c.name, std::format("drop NOT NULL of column \"{}\" of table \"{}\"", c.name, before->name)));
    }
    return {};
}

namespace {
Expected<void> run_ddl_action(Prepared& p, Ctx& ctx);

// S14: several ALTER COLUMN .. TYPE actions of a statement, each allowed as one alone is.
Expected<void> run_alter_types(Prepared& p, Ctx& ctx, std::span<const StmtP> actions)
{
    for (const auto& a: actions) {
        p.stmt = a;
        LOGOS_TRY_VOID(ownership_checks(p));
        LOGOS_TRY_VOID(creation_checks(p));
    }
    p.stmt = actions[0];
    return alter_table_action(p, ctx, actions);
}
}

Expected<void> run_ddl(Prepared& p, Ctx& ctx)
{
    if (p.stmt->kind != SK::alter_table) return run_ddl_action(p, ctx);
    auto more = statements_of(*p.stmt);   // B6d: the item's
    if (more.empty()) return run_ddl_action(p, ctx);
    // G2: an ALTER TABLE's actions, each as a statement of its own (the statement's error
    // undoes them all), by PostgreSQL's passes; the first the statement (its item's
    // statements read here alone).
    const StmtP whole = p.stmt;
    std::vector<StmtP> actions{whole};
    actions.insert(actions.end(), more.begin(), more.end());
    std::ranges::stable_sort(actions, {}, [](const StmtP& a) { return alter_pass(*a); });
    Expected<void> r;
    for (size_t i = 0, n; r && i < actions.size(); i += n) {
        // S14: its ALTER COLUMN .. TYPE ones (a pass of their own) together.
        n = 1;
        if (AlterRef(*actions[i]).alter_op() == "type") {
            while (i + n < actions.size() && AlterRef(*actions[i + n]).alter_op() == "type") n++;
        }
        p.stmt = actions[i];
        r = n == 1 ? run_ddl_action(p, ctx) : run_alter_types(p, ctx, std::span(actions).subspan(i, n));
    }
    p.stmt = whole;
    return r;
}

namespace {
Expected<void> run_ddl_action(Prepared& p, Ctx& ctx)
{
    const Stmt& s = *p.stmt;
    LOGOS_TRY_VOID(ownership_checks(p));   // G7
    LOGOS_TRY_VOID(creation_checks(p));    // G7b2
    // The DDL's run (stmt_handler); a kind with none, or not DDL's, does nothing.
    const StmtHandler& h = stmt_handler(s.kind);
    return h.ddl && h.run ? h.run(p, ctx) : Expected<void>{};
}
}   // namespace

// CL5: the server's databases (their names and OIDs; no branches), else this one.
std::vector<std::pair<std::string, uint32_t>> server_databases(const Engine& e)
{
    std::vector<std::pair<std::string, uint32_t>> r;
    if (e.domains && e.domains->databases) {
        for (const auto& d: e.domains->databases()) {
            if (!d.branch) r.emplace_back(d.name, d.oid);
        }
    }
    if (r.empty()) r.emplace_back(database_name(*e.st), e.st->catalog().database_oid());
    return r;
}

std::optional<uint32_t> database_oid_named(const Engine& e, std::string_view name)
{
    for (const auto& [n, o]: server_databases(e)) {
        if (n == name) return o;
    }
    return std::nullopt;
}

std::string database_name_of_oid(const Engine& e, uint32_t oid)
{
    for (const auto& [n, o]: server_databases(e)) {
        if (o == oid) return n;
    }
    return std::to_string(oid);
}

// ALTER ROLE / ALTER DATABASE ... SET / RESET (CL5: shared): a list of
// "name=value" changed by `set` (a SET statement: no values a RESET; RESET
// ALL; FROM CURRENT the session's value).
Expected<void> change_config(const Engine& e, std::vector<std::string>& cfg, UtilRef set)
{
    const std::string key = lower_ascii(std::string(set.name()));
    auto drop = [&](std::string_view k) {
        std::erase_if(cfg, [&](const std::string& c) { return c.substr(0, c.find('=')) == k; });
    };
    if (key == "all" && set.values().empty()) {
        cfg.clear();
        return {};
    }
    const ParamDef* d = find_param(key);
    if (!d && key.find('.') == std::string::npos && key != "search_path") {
        return sql_error("42704", std::format("unrecognized configuration parameter \"{}\"", set.name()));
    }
    const std::string k = d ? lower_ascii(d->name) : key;
    drop(k);
    std::string v;
    if (set.local()) {   // FROM CURRENT
        LOGOS_TRY(v, show_setting(e, k));
    }
    else {
        if (set.values().empty()) return {};
        for (const TextRef x: set.values()) v += (v.empty() ? "" : ", ") + x;
    }
    if (d) { LOGOS_TRY(v, check_setting(*d, v, e.st ? &e.st->catalog().ts() : nullptr)); }
    cfg.push_back(k + "=" + v);
    return {};
}

// CL5: a database's attributes, the defaults when none are stored.
DbAttrs attrs_of(const Storage& st, uint32_t oid)
{
    auto a = st.catalog().db_attrs(oid);
    return a ? *a : DbAttrs{.datoid = oid};
}

std::optional<bool> bool_word(std::string v)
{
    for (char& c: v) c = char(std::tolower(uint8_t(c)));
    if (v == "true" || v == "on" || v == "1" || v == "yes" || v == "t" || v == "y") return true;
    if (v == "false" || v == "off" || v == "0" || v == "no" || v == "f" || v == "n") return false;
    return std::nullopt;
}

// CREATE and ALTER DATABASE's options of the attributes (CONNECTION LIMIT,
// ALLOW_CONNECTIONS, IS_TEMPLATE) into `a`; false: not one of them.
Expected<bool> attr_option(const DbOpt& o, DbAttrs& a)
{
    const bool dflt = o.kind == 'd';
    auto bad = [&] { return sql_error_at("22023", std::format("invalid value for option \"{}\"", o.name), o.pos); };
    if (o.name == "connection_limit") {
        if (dflt) { a.connlimit = -1; return true; }
        if (o.kind != 'n') return bad();
        int64_t n = 0;
        auto [ptr, ec] = std::from_chars(o.value.data(), o.value.data() + o.value.size(), n);
        if (ec != std::errc{} || ptr != o.value.data() + o.value.size() || n < -1 || n > INT32_MAX) {
            return sql_error_at("22023", std::format("invalid connection limit: {}", o.value), o.pos);
        }
        a.connlimit = int32_t(n);
        return true;
    }
    if (o.name == "allow_connections" || o.name == "is_template") {
        bool v = o.name == "allow_connections";
        if (!dflt) {
            if (o.kind == 0) v = true;
            else {
                auto b = bool_word(o.value);
                if (!b) return bad();
                v = *b;
            }
        }
        (o.name == "is_template" ? a.istemplate : a.allowconn) = v;
        return true;
    }
    return false;
}

// The owner (or a superuser), PostgreSQL's object_ownercheck of a database.
Expected<void> must_own_database(const Engine& e, const Storage& st, uint32_t oid, std::string_view name)
{
    const Who me = current_who(e);
    if (me.super || !st.catalog().has_roles()) return {};
    if (member_of(st, me.rid, st.catalog().owner_of(db_rid(oid)), 'u')) return {};
    return sql_error("42501", std::format("must be owner of database {}", name));
}

bool may_create_db(const Who& me) { return me.super || (me.role && me.role->createdb); }

// CREATE, DROP, ALTER DATABASE (docs/msqld-databases-design.md, D3): the
// options checked here, the rest the server's (ServerHooks). CL5: a
// database's attributes (owner, ACL, limits, settings) are the cluster's
// (Storage::db_attrs; without a cluster this database's own).
Expected<void> database_statement(Prepared& p);

namespace {
// In a transaction of its own, on what is in the catalog now: the server's work took time, and what the statement had read may be old.
Expected<void> write_attrs(Storage& st, DbAttrs a)
{
    LOGOS_TRY_VOID(st.end_statement(true, false));
    auto r = st.begin_statement(!st.catalog().has_cluster());
    if (r) r = st.start_on_cluster();
    // Its owner's DROP ROLE may have come between.
    if (r && a.owner && !is_predef_rid(a.owner) && !st.catalog().role_by_rid(a.owner)) r = sql_error("42704", "the owner's role was dropped by another session");
    if (r) r = st.set_db_attrs(std::move(a));
    auto e = st.end_statement(bool(r));
    auto b = st.begin_statement(false);
    if (!r) return r;
    return e ? std::move(b) : std::move(e);
}
}   // namespace

Expected<void> database_statement(Prepared& p)
{
    const NamedRef s(*p.stmt);   // B5b
    const auto s_db_opts = s.db_opts();
    auto& e = *p.engine;
    Storage& st = *e.st;
    const char* what = p.stmt->kind == SK::create_database ? "CREATE DATABASE" : p.stmt->kind == SK::drop_database ? "DROP DATABASE" : "ALTER DATABASE";
    const bool attrs_only = p.stmt->kind == SK::alter_database && (s.alter_op() == "set" || s.alter_op() == "options");
    if (!attrs_only && (st.in_transaction() || e.implicit_block)) {
        return sql_error("25001", std::format("{} cannot run inside a transaction block", what));
    }
    if (st.stands_by()) return st.standby_error(std::format("execute {}", what));
    const Who me = current_who(e);
    const bool roles = st.catalog().has_roles();
    std::string templ;
    std::string locale;               // L1: its LOCALE, LC_CTYPE or BUILTIN_LOCALE ("C", "C.UTF-8"; empty: none)
    DbAttrs made;                     // CREATE DATABASE's attributes
    std::optional<uint64_t> owner;    // its OWNER
    if (p.stmt->kind == SK::create_database) {
        if (roles && !may_create_db(me)) return sql_error("42501", "permission denied to create database");
        std::set<std::string> seen;
        for (const auto& o: s_db_opts) {
            auto bad = [&] { return sql_error_at("22023", std::format("invalid value for option \"{}\"", o.name), o.pos); };
            if (!seen.insert(o.name).second) {
                return sql_error_at("42601", "conflicting or redundant options", o.pos);
            }
            const bool dflt = o.kind == 'd' || o.kind == 0;
            auto text = [&] { std::string v = o.value; for (char& c: v) c = char(std::tolower(uint8_t(c))); return v; };
            LOGOS_TRY(bool attr, attr_option(o, made));
            if (attr) continue;
            if (o.name == "template") {
                if (!dflt) templ = o.value;
            }
            else if (o.name == "owner") {
                if (!dflt) {
                    LOGOS_TRY(auto x, role_of_spec(e, o.value));
                    if (roles && !can_set_role(st, me, x.first)) return sql_error("42501", std::format("must be able to SET ROLE \"{}\"", x.second));
                    owner = x.first;
                }
            }
            else if (o.name == "strategy" || o.name == "oid" || o.name == "icu_locale" || o.name == "icu_rules" ||
                     o.name == "collation_version") {
                // Taken: one strategy.
            }
            else if (o.name == "encoding") {
                const auto v = text();
                if (!dflt && v != "utf8" && v != "utf-8" && v != "unicode" && v != "6") {
                    return sql_error_detail_hint("0A000", std::format("encoding \"{}\" is not supported", o.value), "",
                                                 "A Memoria database is in UTF8.");
                }
            }
            else if (o.name == "locale" || o.name == "lc_collate" || o.name == "lc_ctype" || o.name == "builtin_locale") {
                // L1: C (ASCII's classes and case) or C.UTF-8 (Unicode's); the
                // order is code points' either way. The ctype is LC_CTYPE's, else
                // BUILTIN_LOCALE's, else LOCALE's.
                const auto v = text();
                if (!dflt && v != "c" && v != "posix" && v != "c.utf8" && v != "c.utf-8") {
                    return sql_error_detail_hint("0A000", std::format("{} \"{}\" is not supported", o.name, o.value),
                                                 "", "A Memoria database's locale is C or C.UTF-8.");
                }
                if (!dflt && o.name != "lc_collate") {
                    const bool strong = o.name == "lc_ctype" || (o.name == "builtin_locale" && !seen.contains("lc_ctype"));
                    if (strong || locale.empty()) locale = v == "c" || v == "posix" ? "C" : "C.UTF-8";
                }
            }
            else if (o.name == "locale_provider") {
                if (!dflt && text() != "libc" && text() != "builtin") {
                    return sql_error_at("0A000", std::format("locale provider \"{}\" is not supported", o.value), o.pos);
                }
            }
            else if (o.name == "tablespace") {
                if (!dflt && o.value != "pg_default") {
                    return sql_error_at("42704", std::format("tablespace \"{}\" does not exist", o.value), o.pos);
                }
            }
            else {
                (void)bad;
                return sql_error_at("42601", std::format("option \"{}\" not recognized", o.name), o.pos);
            }
        }
        // A template not marked IS_TEMPLATE: its owner's (createdb.c's "permission denied to copy").
        if (!templ.empty() && roles && !me.super) {
            if (auto t = database_oid_named(e, templ)) {
                if (!attrs_of(st, *t).istemplate && !member_of(st, me.rid, st.catalog().owner_of(db_rid(*t)), 'u')) {
                    return sql_error("42501", std::format("permission denied to copy database \"{}\"", templ));
                }
            }
        }
    }
    else if (p.stmt->kind == SK::drop_database) {
        for (const auto& w: s.values()) {
            if (w != "force") return sql_error("42601", std::format("unrecognized DROP DATABASE option \"{}\"", w));
        }
    }
    const auto* hooks = e.domains.get();
    const int32_t pid = e.session ? e.session->pid.load() : 0;
    auto none = [&] {
        return sql_error_detail_hint("0A000", std::format("{} needs a server of many databases", what),
                                     "This database is its program's, or its server's only one.",
                                     "Start msqld with --data DIR.");
    };
    // The server's statements (CREATE, DROP, RENAME): none without it.
    if (!attrs_only && !(p.stmt->kind == SK::alter_database && s.alter_op() == "tablespace")) {
        if (!hooks || !(p.stmt->kind == SK::create_database ? bool(hooks->create_database)
                        : p.stmt->kind == SK::drop_database ? bool(hooks->drop_database) : bool(hooks->rename_database))) {
            return none();
        }
    }
    // The database named (ALTER, DROP): its OID (RENAME's and DROP's unknown
    // name the server's to refuse).
    std::optional<uint32_t> target;
    if (p.stmt->kind != SK::create_database) target = database_oid_named(e, s.name());
    if ((attrs_only || s.alter_op() == "tablespace") && !target) return sql_error("3D000", std::format("database \"{}\" does not exist", s.name()));
    if (p.stmt->kind != SK::create_database && !attrs_only && !target && roles && !me.super) {
        // The server is not asked: a database that comes now has an owner who was not.
        if (hooks && hooks->closed_databases && std::ranges::contains(hooks->closed_databases(), std::string(s.name()))) {
            return sql_error_detail("42501", std::format("permission denied for database {}", s.name()), "It can't be opened now, so its owner is not known. Only a superuser may do this.");
        }
        if (p.stmt->kind != SK::drop_database || !s.if_exists()) return sql_error("3D000", std::format("database \"{}\" does not exist", s.name()));
        notice(p, "00000", std::format("database \"{}\" does not exist, skipping", s.name()));
        return {};
    }
    if (attrs_only) {
        LOGOS_TRY_VOID(must_own_database(e, st, *target, s.name()));
        DbAttrs a = attrs_of(st, *target);
        if (s.alter_op() == "set") {
            LOGOS_TRY_VOID(change_config(e, a.config, *inner_of(*p.stmt)));
        }
        else {
            std::set<std::string> seen;
            for (const auto& o: s_db_opts) {
                if (!seen.insert(o.name).second) return sql_error_at("42601", "conflicting or redundant options", o.pos);
                LOGOS_TRY(bool attr, attr_option(o, a));
                if (!attr) return sql_error_at("42601", std::format("option \"{}\" not recognized", o.name), o.pos);
            }
            if (!a.allowconn && *target == st.catalog().database_oid()) {
                return sql_error("55006", "cannot disallow connections for current database");
            }
        }
        return st.set_db_attrs(std::move(a));
    }
    if (p.stmt->kind == SK::alter_database && s.alter_op() == "tablespace") {
        LOGOS_TRY_VOID(must_own_database(e, st, *target, s.name()));
        if (s.target() != "pg_default") return sql_error("42704", std::format("tablespace \"{}\" does not exist", s.target()));
        return {};
    }
    StackSuspend suspend;   // the server's work may wait for other threads
    switch (p.stmt->kind) {
        case SK::create_database: {
            if (!hooks || !hooks->create_database) return none();
            // CL5: its attributes, every one written (an earlier database's of
            // its OID replaced); its owner the creator unless OWNER.
            made.owner = owner.value_or(me.rid);
            std::optional<uint32_t> owned;
            set_writer_timeouts(e);
            auto r = hooks->create_database(pid, s.name(), templ, locale, [&](uint32_t oid) -> Expected<void> {
                made.datoid = oid;
                LOGOS_TRY_VOID(write_attrs(st, made));
                owned = oid;
                return {};
            });
            if (!r && owned) (void)write_attrs(st, DbAttrs{.datoid = *owned});   // of no database; the next one of this OID has its own
            return r;
        }
        case SK::drop_database: {
            if (!hooks || !hooks->drop_database) return none();
            if (target) {
                LOGOS_TRY_VOID(must_own_database(e, st, *target, s.name()));
                if (attrs_of(st, *target).istemplate) return sql_error("55000", "cannot drop a template database");
            }
            LOGOS_TRY(bool was, hooks->drop_database(pid, s.name(), !s.values().empty()));
            if (!was) {
                if (!s.if_exists()) return sql_error("3D000", std::format("database \"{}\" does not exist", s.name()));
                notice(p, "00000", std::format("database \"{}\" does not exist, skipping", s.name()));
                return {};
            }
            // The database is gone, whatever comes of this. Attributes of no database hold nothing up (DROP ROLE).
            if (target) {
                set_writer_timeouts(e);
                if (auto r = write_attrs(st, DbAttrs{.datoid = *target}); !r) {
                    notice(p, sqlstate(r.error()), std::format("the attributes of database \"{}\" are left: {}", s.name(), sql_message(r.error())), {}, "WARNING");
                }
            }
            return {};
        }
        default:
            // RENAME: the owner's with CREATEDB (RenameDatabase).
            if (target) { LOGOS_TRY_VOID(must_own_database(e, st, *target, s.name())); }
            if (roles && !may_create_db(me)) return sql_error("42501", "permission denied to rename database");
            if (!hooks || !hooks->rename_database) return none();
            return hooks->rename_database(pid, s.name(), s.target());
    }
}
}   // namespace session_impl

}   // namespace memoria::sql

