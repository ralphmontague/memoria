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

// The session (docs/sql-architecture-design.md, M1): nested statements of functions, parameters, INSERT, UPDATE, DELETE, MERGE, COPY FROM.

#include "internal.hpp"
#include "../exec/row_planner.hpp"
#include "../ir/l2_write.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// What the binder keeps of the statement's reads of what its CTEs write, compiled.
static Expected<std::vector<std::pair<int, PlanP>>> compiled_snapshots(const Binder& b)
{
    std::vector<std::pair<int, PlanP>> r;
    for (const auto& [work, read]: b.snapshots) {
        LOGOS_TRY(auto p, compile(read));
        r.emplace_back(work, std::move(p));
    }
    return r;
}


// The relations whose rows a write of `key` ('i' INSERT, 'u' any UPDATE, 'd'
// DELETE) can change, by key: a view's table, a partition's whole tree, the
// tables whose foreign keys act (not what triggers write).
static Expected<void> add_written(Storage& st, const std::string& key, char cmd, std::set<std::string>& out)
{
    if (key.empty() || !out.insert(key).second) return {};
    const auto t = st.catalog().table(key);
    if (!t) {
        const auto tv = target_view_of(st, key, cmd);   // (none, or an error: the statement's own)
        return tv && *tv && (*tv)->table ? add_written(st, rel_key((*tv)->table->schema, (*tv)->table->name), cmd, out) : Expected<void>{};
    }
    std::vector<uint64_t> oids{t->oid};
    if (t->part_spec || t->partition()) {
        LOGOS_TRY(const auto tree, partition_tree(st, t->oid));
        if (tree) {
            oids = partition_subtree(*tree, tree->root->oid);
            oids.push_back(tree->root->oid);
        }
    }
    for (const uint64_t oid: oids) {
        if (const auto x = st.catalog().table_of_rid(oid)) out.insert(rel_key(x->schema, x->name));
        if (cmd == 'i') continue;
        for (const auto& [child, fk]: st.catalog().referencing(oid)) {
            const auto acts = [](char a) { return a != 'a' && a != 'r'; };
            if (acts(fk->on_delete) || (cmd == 'u' && acts(fk->on_update))) {
                LOGOS_TRY_VOID(add_written(st, rel_key(child->schema, child->name), 'u', out));
            }
        }
    }
    return {};
}

// A MERGE's action bound before any of them runs: what it reads of the
// target, read now (as work tables; run_cte_stmts gives them to its run).
static Expected<void> described(Prepared& p, const Binder& b, Ctx& ctx)
{
    if (!p.merge || !p.merge->reading) return {};
    p.snapshot_rows.clear();
    for (const auto& [id, tree]: b.snapshots) {
        LOGOS_TRY(const auto plan, compile(tree));
        auto rows = std::make_unique<Rows>(plan->types);
        LOGOS_TRY(bool ok, run(*plan, ctx, [&](RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(uint32_t n, rows->append(r));
            (void)n;
            return true;
        }));
        (void)ok;
        ctx.worktables[id] = Ctx::WorkTable{rows.get(), 0, rows->size()};
        p.snapshot_rows.push_back(std::move(rows));
    }
    return {};
}

// S6a: a DEFAULT's error placed (below).
Error default_error(Error e, const Table& t, const Column& col, Ctx& ctx);
Error set_error(Error e, const Table& t, int c, SetRefs sets, Ctx& ctx);

// A parameter's value for its type `t`: an untyped literal through the
// type's input, a value of another type cast; as it is when `t` is unknown.
Expected<Value> param_value(const Value& v, SqlType t, TextPool& pool)
{
    if (t.id == TypeId::unknown || (v.type == t.id && t.id != TypeId::array)) {
        return v;
    }
    if (v.null) {
        return Value::null_of(t.id);
    }
    if (v.type == TypeId::unknown) {
        return parse_value(v.s, t, pool);
    }
    return cast(v, t, pool);
}

// A DML statement binds when it runs: the values bound before (their types
// unknown then) converted to the types its binding inferred.
Expected<void> settle_params(Prepared& p)
{
    const size_t n = std::min(p.params.size(), p.param_types.size());
    for (size_t i = 0; i < n; i++) {
        const SqlType t = p.param_types[i];
        if (t.id == TypeId::unknown || (p.params[i].type == t.id && t.id != TypeId::array)) [[likely]] continue;
        LOGOS_TRY(p.params[i], param_value(p.params[i], t, p.param_pool));
    }
    return {};
}

// COPY's checks in DoCopy's and BeginCopyTo's order (docs/sql-copy-design.md):
// the server's files, the relation, the options, the columns; COPY TO's
// statement prepared (a table's: SELECT of its columns).
Expected<void> bind_copy(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const CopyRef c(s);   // B4e
    const bool from = c.from();
    const char* hint = "Anyone can COPY to stdout or from stdin. psql's \\copy command also works for anyone.";
    if (c.program() && c.stdio()) {
        auto e = sql_error("42601", "STDIN/STDOUT not allowed with PROGRAM");
        if (!c.program_stdio_pos()) return e;
        return Unexpected(with_position(std::move(e.error()), uint32_t(*c.program_stdio_pos())));
    }
    if (!from && c.where()) {
        return Unexpected(with_position(std::move(sql_error_detail_hint("42601", "WHERE clause not allowed with COPY TO", "",
                                                                         "Try the COPY (SELECT ... WHERE ...) TO variant.").error()),
                                        uint32_t(c.where_pos())));
    }
    if (c.program()) {
        return sql_error_fields("42501", "permission denied to COPY to or from an external program",
                                "Only roles with privileges of the \"pg_execute_server_program\" role may COPY to or from an external program.",
                                hint, "");
    }
    // CL7: a file's COPY: the engine's files allowed (a server's are not),
    // then a superuser's or the predefined role's member's (DoCopy's).
    const bool file_role = c.stdio() || !st.catalog().has_roles()
        || has_privs_of(st, current_who(*p.engine), from ? PgReadServerFiles : PgWriteServerFiles);
    if (!c.stdio() && (!p.engine->server_files || !file_role)) {
        return from ? sql_error_fields("42501", "permission denied to COPY from a file",
                                       "Only roles with privileges of the \"pg_read_server_files\" role may COPY from a file.", hint, "")
                    : sql_error_fields("42501", "permission denied to COPY to a file",
                                       "Only roles with privileges of the \"pg_write_server_files\" role may COPY to a file.", hint, "");
    }
    std::shared_ptr<Table> t;
    std::string rel_name;
    const std::string schema(c.schema()), name(c.name());
    if (!name.empty()) {
        const auto key = st.catalog().resolve(schema, name);
        t = st.catalog().table(key);
        if (!t && !st.catalog().view(key)) {
            return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema, name)));
        }
        if (t && t->matview() && from) {   // G11
            return sql_error("42809", std::format("cannot copy to materialized view \"{}\"", name));
        }
        if (!t) {
            if (from) {
                return sql_error_detail_hint("42809", std::format("cannot copy to view \"{}\"", name), "",
                                             "To enable copying to a view, provide an INSTEAD OF INSERT trigger.");
            }
            LOGOS_TRY(p.copy_opts, copy_options(c, from));
            return sql_error_detail_hint("42809", std::format("cannot copy from view \"{}\"", name), "",
                                         "Try the COPY (SELECT ...) TO variant.");
        }
    }
    LOGOS_TRY(p.copy_opts, copy_options(c, from));
    const auto& o = p.copy_opts;

    // CopyGetAttnums: the columns named, or all.
    p.copy_names.clear();
    if (t) {
        if (c.cols().empty()) {
            for (const auto& col: t->cols) {
                if (!col.generated) p.copy_names.push_back(col.name);   // G4: not a generated column's
            }
        }
        for (const std::string name: c.cols()) {
            if (t->find(name) < 0) {
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, rel_name.empty() ? t->name : rel_name));
            }
            if (t->cols[size_t(t->find(name))].generated) {
                return sql_error_detail("42P10", std::format("column \"{}\" is a generated column", name),
                                        "Generated columns cannot be used in COPY.");
            }
            if (std::ranges::find(p.copy_names, name) != p.copy_names.end()) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", name));
            }
            p.copy_names.push_back(name);
        }
    }
    // A FORCE option's columns: CopyGetAttnums' checks of the list (each a
    // column, once; Q-R21: a name twice was taken), then each among the COPY's.
    auto force_columns = [&](const std::vector<std::string>& list, std::string_view what) -> Expected<void> {
        for (size_t i = 0; i < list.size(); i++) {
            const auto& name = list[i];
            if (t ? t->find(name) < 0 : std::ranges::find(p.copy_names, name) == p.copy_names.end()) {
                if (!t) return sql_error("42703", std::format("column \"{}\" does not exist", name));
                return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, rel_name.empty() ? t->name : rel_name));
            }
            if (std::find(list.begin(), list.begin() + ptrdiff_t(i), name) != list.begin() + ptrdiff_t(i)) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", name));
            }
        }
        for (const auto& name: list) {
            if (std::ranges::find(p.copy_names, name) == p.copy_names.end()) {
                return sql_error("42P10", std::format("{} column \"{}\" not referenced by COPY", what, name));
            }
        }
        return {};
    };
    if (from) {
        LOGOS_TRY_VOID(force_columns(o.force_notnull, "FORCE_NOT_NULL"));
        LOGOS_TRY_VOID(force_columns(o.force_null, "FORCE_NULL"));
        return {};
    }

    // COPY TO's statement: the query, or SELECT of the table's columns.
    auto inner = std::make_shared<Prepared>();
    inner->engine = p.engine;
    if (t) {
        std::string q = "SELECT ";
        for (size_t i = 0; i < p.copy_names.size(); i++) q += (i ? ", " : "") + sql_ident(p.copy_names[i]);
        q += " FROM " + (schema.empty() ? std::string() : sql_ident(schema) + ".") + sql_ident(name);
        LOGOS_TRY(auto stmts, parse_sql(q));
        inner->stmt = stmts[0];
        inner->text = q;
    }
    else {
        const StmtP in = inner_of(s);   // B6d: the item's
        const SK k = in->kind;
        if ((k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge) && DmlRef(*in).returning().empty()) {
            return sql_error("0A000", "COPY query must have a RETURNING clause");
        }
        if (k != SK::select && k != SK::insert && k != SK::update && k != SK::delete_ && k != SK::merge) {
            return sql_error("0A000", "COPY query must not be a utility command");
        }
        inner->stmt = in;
        inner->text = p.text;
    }
    LOGOS_TRY_VOID(rebind(*inner));
    // COPY takes no parameters (PostgreSQL's analysis: 42P02 at the first;
    // Q-R21: an unbound one ran as NULL).
    if (!inner->param_types.empty()) {
        const std::string mark = std::format("${}", inner->param_types.size());
        auto e = sql_error("42P02", std::format("there is no parameter {}", mark));
        for (size_t at = p.text.find(mark); at != std::string::npos; at = p.text.find(mark, at + 1)) {
            const size_t end = at + mark.size();
            if (end < p.text.size() && std::isdigit(static_cast<unsigned char>(p.text[end]))) continue;
            return Unexpected(with_position(std::move(e.error()), uint32_t(at)));
        }
        return e;
    }
    if (!t) {
        describe_dml(*inner);
        p.copy_names = inner->names;
    }
    LOGOS_TRY_VOID(force_columns(o.force_quote, "FORCE_QUOTE"));
    p.copy_inner = std::move(inner);
    return {};
}

// EXECUTE name(args)'s arguments (EXPLAIN EXECUTE's, CREATE TABLE AS
// EXECUTE's): bound as the target's parameters' types, PostgreSQL's
// assignment coercion; in p's plan pool and parameters.
Expected<std::vector<BExprP>> bind_exec_args(Prepared& p, Exprs args, std::string_view name, Prepared& target)
{
    describe_dml(target);
    if (args.size() != target.param_types.size()) {
        return sql_error_detail("42601", std::format("wrong number of parameters for prepared statement \"{}\"", name),
                                std::format("Expected {} parameters but got {}.", target.param_types.size(), args.size()));
    }
    Binder b(*p.engine->st, p.plan_pool, p.param_types);
    std::vector<BExprP> out;
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(auto e, b.bind_scalar(args[i]));
        const SqlType to = target.param_types[i];
        const SqlType from = e->get_type();
        if (to.id != TypeId::unknown && !(from == to)) {
            auto c = b.coerce_assign(e, to, "");
            // An untyped literal's error is its text's (invalid input syntax).
            // So is a value's out of the type's range (22003; Q-R12: 42804).
            if (!c && (from.id == TypeId::unknown || sqlstate(c.error()).starts_with("22"))) {
                LOGOS_TRY(e, std::move(c));
            }
            if (!c) {
                return sql_error("42804", std::format("parameter ${} of type {} cannot be coerced to the expected type {}", i + 1,
                                                      type_name(from), type_name(to)));
            }
            e = *c;
        }
        LOGOS_TRY(auto x, compile(std::move(e)));
        out.push_back(std::move(x));
    }
    return out;
}

Expected<void> bind(Prepared& p)
{
    auto& st = *p.engine->st;
    // N-R2: binding's notices are the statement's next run's (restored for a nested one).
    p.parse_notices.clear();
    struct BindNotices {
        Storage& st;
        std::vector<Notice>* prev;
        ~BindNotices() { st.catalog().bind_notices = prev; }
    } bind_notices{st, std::exchange(st.catalog().bind_notices, &p.parse_notices)};
    p.plan_pool.clear();
    p.plan.reset();
    p.runs = 0;
    p.jit_tried = false;
    p.names.clear();
    p.types.clear();
    p.param_types = p.declared;
    p.version = st.version();
    p.writes_sequences = false;
    p.asks_services.clear();
    p.locks_rows = p.listens = false;
    p.perms.clear();
    p.snapshots.clear();
    const Stmt& s = *p.stmt;
    const QueryH sq = statement_query(s);   // B6c: the item's (SELECT's, DECLARE's, EXPLAIN's)
    if (s.kind == SK::select && std::ranges::any_of(QueryRef(sq).with(), [](const CteRef c) { return c.modifies(); })) {
        // G6: data-modifying CTEs: the query bound without its WITH, which the
        // statement's CTEs give.
        LOGOS_TRY_VOID(prepare_ctes(p, ctes_of(sq->with()), sq->recursive(), sq.doc()));
        auto main = std::make_shared<ast::Query>(*query_ast(*sq, sq.doc()));   // its copy, WITH cleared
        main->with.clear();
        p.cte_main = written_query(*main);   // B6e2: read as L2, kept with the plan
        if (!p.cte_main) return sql_error("XX000", "a query without its WITH is not held by L2");
        Binder b(st, p.plan_pool, p.param_types);
        b.collect_relations = p.uses;
        b.own_text = true;
        b.outer_ctes(*p.ctes, p.ctes_visible);
        LOGOS_TRY(p.plan, compile(b.bind_query(*p.cte_main)));
        p.names = p.plan->names;
        p.types = p.plan->types;
        p.writes_sequences = b.writes_sequences;
        p.asks_services = b.asks_services;
        p.locks_rows = b.locks_rows;
        p.perms = std::move(b.perms);
        LOGOS_TRY(p.snapshots, compiled_snapshots(b));
    }
    else if (s.kind == SK::select) {
        Binder b(st, p.plan_pool, p.param_types);
        b.collect_relations = p.uses;
        b.resolutions = p.resolutions;
        b.may_listen = !p.of_function;
        LOGOS_TRY(p.plan, compile(b.bind_query(*sq)));
        p.listens = b.listens;
        if (p.listens) [[unlikely]] { LOGOS_TRY_VOID(listens_alone(*p.plan)); }
        p.names = p.plan->names;
        p.types = p.plan->types;
        p.writes_sequences = b.writes_sequences;
        p.asks_services = b.asks_services;
        p.locks_rows = b.locks_rows;
        p.perms = std::move(b.perms);
    }
    else if (s.kind == SK::declare_cursor) {
        // Its query, run when it runs; it returns no rows itself.
        Binder b(st, p.plan_pool, p.param_types);
        LOGOS_TRY(p.plan, compile(b.bind_query(*sq)));
        p.writes_sequences = b.writes_sequences;
        p.asks_services = b.asks_services;
        p.locks_rows = b.locks_rows;
        p.perms = std::move(b.perms);
    }
    else if (s.kind == SK::execute) {
        // Its statement's columns; its arguments bound as the statement's
        // parameters' types, PostgreSQL's assignment coercion.
        const UtilRef u(s);   // B5a
        LOGOS_TRY(auto target, find_prepared(*p.engine, std::string(u.name())));
        LOGOS_TRY(p.exec_args, bind_exec_args(p, u.args(), u.name(), *target));
        p.exec_target = std::move(target);
        p.names = p.exec_target->names;
        p.types = p.exec_target->types;
    }
    else if (s.kind == SK::copy) {
        LOGOS_TRY_VOID(bind_copy(p));
    }
    else if (s.kind == SK::fetch && !UtilRef(s).fetch().move) {
        // Its cursor's columns (a protocol's Describe): the cursor must be there.
        LOGOS_TRY(Cursor* c, find_cursor(*p.engine, std::string(UtilRef(s).name())));
        p.names = c->names;
        p.types = c->types;
    }
    else if (s.kind == SK::explain) {
        const UtilRef u(s);   // B5a
        for (const TextRef o: u.values()) {
            if (o.starts_with("format=") && o != "format=text") {
                return sql_error("0A000", std::format("EXPLAIN (FORMAT {}) is not supported: the engine's plan is text", o.substr(7)));
            }
        }
        // The plan's lines as the rows of a VALUES.
        PlanP q;
        if (!u.exec_name().empty()) {
            // G13: EXPLAIN EXECUTE: the prepared statement's plan, its arguments checked.
            LOGOS_TRY(auto target, find_prepared(*p.engine, std::string(u.exec_name())));
            LOGOS_TRY(auto args, bind_exec_args(p, u.args(), u.exec_name(), *target));
            (void)args;
            if (!target->plan || target->stmt->kind != SK::select) {
                return sql_error("0A000", std::format("EXPLAIN EXECUTE of prepared statement \"{}\": it is not a query", u.exec_name()));
            }
            if (target->version != st.version()) {
                LOGOS_TRY_VOID(rebind(*target));
            }
            q = target->plan;
            p.perms = target->perms;
        }
        else {
            Binder b(st, p.plan_pool, p.param_types);
            // H-R7: an unpopulated materialized view is the executor's error
            // (ExecCheckRelationsScannable): EXPLAIN's plan has none.
            b.check_populated = false;
            b.may_listen = true;
            LOGOS_TRY(q, compile(b.bind_query(*sq)));
            if (b.listens) [[unlikely]] { LOGOS_TRY_VOID(listens_alone(*q)); }
            p.perms = std::move(b.perms);
        }
        auto v = std::make_shared<Plan>();
        v->kind = PK::values;
        v->types = {SqlType{TypeId::text}};
        v->names = {"QUERY PLAN"};
        for (auto& line: explain(*q)) {
            auto c = std::make_shared<BExpr>();
            c->kind = BK::constant;
            c->type = SqlType{TypeId::text};
            c->val = Value::of_text(TypeId::text, p.plan_pool.keep(std::move(line)));
            v->rows.push_back({c});
        }
        p.plan = v;
        p.names = v->names;
        p.types = v->types;
        p.param_types = p.declared;
    }
    else if (s.kind == SK::show || s.kind == SK::wait_for) {
        const bool waits = s.kind == SK::wait_for;
        const std::string name(waits ? "status" : UtilRef(s).name());   // B5a
        std::string text = p.waited;
        if (!waits) { LOGOS_TRY(text, show_setting(*p.engine, name)); }
        auto v = std::make_shared<Plan>();
        v->kind = PK::values;
        v->types = {SqlType{TypeId::text}};
        const ParamDef* def = waits ? nullptr : find_param(name);
        v->names = {def ? std::string(def->name) : name};
        auto c = std::make_shared<BExpr>();
        c->kind = BK::constant;
        c->type = SqlType{TypeId::text};
        c->val = Value::of_text(TypeId::text, p.plan_pool.keep(std::move(text)));
        v->rows.push_back({c});
        p.plan = v;
        p.names = v->names;
        p.types = v->types;
    }
    // A DML statement binds when it runs; asked before (a protocol's
    // Describe), it is bound to describe it (describe_dml).
    if (p.uses) p.uses->append_range(p.perms);
    p.described = !(s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge || s.kind == SK::call);
    return {};
}

// A DML statement's parameters' types and RETURNING's columns before it
// runs: bound as it would run, stopping before its reads and writes. An
// error is left to its run.
void describe_dml(Prepared& p)
{
    if (p.described) return;
    // A Bind's (param_count()) outside a step: the recursions' depth measured
    // from here, the thread's statement lock taken (P4: without it the binder
    // measured from another fiber's statement suspended in the store, and a
    // DML statement's parameters were lost to a 54001; P3.2's load found it).
    StackAnchor anchor;
    p.described = true;
    Ctx ctx{p.engine->st.get(), p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    ctx.notices = &p.notices;
    if (p.stmt->kind == SK::call) {
        // A procedure's OUT arguments: its result's columns, known before it runs.
        Binder b(*p.engine->st, p.plan_pool, p.param_types);
        if (auto c = b.bind_call(*UtilRef(*p.stmt).call())) call_shape(*(*c)->get_ufn(), p.names, p.types);
        p.plan_pool.clear();
        return;
    }
    p.describing = true;
    auto r = run_dml(p, ctx);
    p.describing = false;
    p.plan_pool.clear();
    (void)r;
}

// G6: the statement's top-level WITH. A data-modifying CTE's statement
// prepared and described (bound as it would run: its RETURNING's columns),
// each seeing the CTEs before it; their work tables' IDs negative.
// `doc` keeps an L2 statement's document (its WITH queries' statements are of it).
Expected<void> prepare_ctes(Prepared& p, std::vector<CteRef> with, bool recursive, const std::shared_ptr<const void>& doc)
{
    p.ctes.reset();
    p.cte_stmts.clear();
    p.cte_writes = false;
    if (with.empty()) return {};
    for (size_t i = 0; i < with.size(); i++) {
        for (size_t j = 0; j < i; j++) {
            if (with[j].name() == with[i].name()) {
                return sql_error_at("42712", std::format("WITH query name \"{}\" specified more than once", with[i].name()), uint32_t(with[i].pos()));
            }
        }
    }
    auto c = std::make_shared<Binder::StmtCtes>();
    c->with = with;
    c->recursive = recursive;
    for (const CteRef x: with) {
        if (const DmlRef d = x.stmt(); d && !x.name().starts_with('\x01')) {
            const char cmd = d.kind() == SK::insert && !d.on_conflict() ? 'i' : d.kind() == SK::delete_ ? 'd' : 'u';
            LOGOS_TRY_VOID(add_written(*p.engine->st, p.engine->st->catalog().resolve(d.schema(), d.name()), cmd, c->written));
        }
    }
    c->dml.resize(with.size());
    p.ctes = c;
    p.ctes_visible = with.size();
    p.cte_stmts.resize(with.size());
    for (size_t i = 0; i < with.size(); i++) {
        const DmlRef stmt = with[i].stmt();
        if (!stmt || with[i].name().starts_with('\x01')) continue;   // a MERGE's join (run_merge)
        p.cte_writes = true;
        auto np = std::make_shared<Prepared>();
        np->engine = p.engine;
        // B6b: a parse's draft written (a MERGE's join, a draft of an item, is skipped above)
        np->stmt = dml_stmt(stmt, doc);
        np->text = p.text;
        np->declared = p.param_types;
        np->param_types = p.param_types;
        np->params = p.params;
        np->ctes = c;
        np->ctes_visible = i;
        np->described = false;
        {
            StackAnchor anchor;
            np->described = true;
            Ctx ctx{p.engine->st.get(), np->run_pool, np->params, {}, {}, {}};
            EngineSession session(*p.engine);
            ctx.session = &session;
            ctx.notices = &np->notices;
            np->describing = true;
            np->uses = p.uses;
            auto r = run_dml(*np, ctx);
            np->describing = false;
            np->plan_pool.clear();
            LOGOS_TRY_VOID(std::move(r));
        }
        // Parameters its statement inferred: the statement's too.
        if (np->param_types.size() > p.param_types.size()) p.param_types.resize(np->param_types.size());
        for (size_t k = 0; k < np->param_types.size(); k++) {
            if (p.param_types[k].id == TypeId::unknown) p.param_types[k] = np->param_types[k];
        }
        auto& d = c->dml[i];
        d.id = -1 - int(i);
        d.returning = !stmt.returning().empty();
        d.types = np->types;
        d.names = np->names;
        np->declared = p.param_types;
        p.cte_stmts[i] = std::move(np);
    }
    return {};
}

// G6: the data-modifying CTEs' statements run, in their order, before the
// statement; each one's rows its work table (PostgreSQL runs them to their
// end whether read or not). Their reads see the writes before them (not
// PostgreSQL's one snapshot: docs/sql-pg-gaps-design.md G6).
Expected<StmtRowsScope> run_cte_stmts(Prepared& p, Ctx& ctx)
{
    // H-R1: the statement's reads of what its CTEs write, read first (a
    // MERGE's action's: read when it was bound).
    if (!p.merge) p.snapshot_rows.clear();
    for (size_t i = 0; i < p.snapshot_rows.size(); i++) {
        ctx.worktables[p.snapshots[i].first] = Ctx::WorkTable{p.snapshot_rows[i].get(), 0, p.snapshot_rows[i]->size()};
    }
    for (size_t i = p.snapshot_rows.size(); i < p.snapshots.size(); i++) {
        const auto& [id, plan] = p.snapshots[i];
        auto rows = std::make_unique<Rows>(plan->types);
        LOGOS_TRY(bool ok, run(*plan, ctx, [&](RowRef r) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, rows->append(r));
            (void)n;
            return true;
        }));
        (void)ok;
        ctx.worktables[id] = Ctx::WorkTable{rows.get(), 0, rows->size()};
        p.snapshot_rows.push_back(std::move(rows));
    }
    // The tables two of its parts write: their rows before it.
    p.stmt_rows.reset();
    if (p.ctes && (p.cte_writes || p.parts > 1)) {
        std::map<std::string, int> writers;
        for (const auto& np: p.cte_stmts) {
            if (np) writers[p.engine->st->catalog().resolve(DmlRef(*np->stmt).schema(), DmlRef(*np->stmt).name())]++;
        }
        const DmlRef s(*p.stmt);
        const auto k = s.kind();
        if (k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge) {
            writers[p.engine->st->catalog().resolve(s.schema(), s.name())] += p.parts;
        }
        for (const auto& [key, n]: writers) {
            auto t = n > 1 && !key.empty() ? p.engine->st->catalog().table(key) : nullptr;
            if (!t) continue;
            if (!p.stmt_rows) p.stmt_rows = std::make_unique<Engine::StmtRows>();
            auto& ids = p.stmt_rows->before[key];
            std::vector<uint8_t> none(t->cols.size(), uint8_t(0));
            LOGOS_TRY_VOID(p.engine->st->stream(*t, [&](int64_t id, RowRef) -> Expected<bool> {
                ids.insert(id);
                return true;
            }, &none));
        }
    }
    StmtRowsScope scope;
    if (p.stmt_rows) scope = StmtRowsScope(p.engine, p.stmt_rows.get());
    for (size_t i = 0; i < p.cte_stmts.size(); i++) {
        auto& np = p.cte_stmts[i];
        if (!np) continue;
        LOGOS_TRY_VOID(run_fn_statement(*np, p.params, ctx, 0, nullptr));
        ctx.worktables[p.ctes->dml[i].id] = Ctx::WorkTable{&np->rows, 0, np->rows.size()};
    }
    return scope;
}

// A DML statement's RETURNING (docs 6.6): its rows the statement's result.
struct Returner {
    std::vector<BExprP> exprs;
    bool on{};
    // H-R1: a MERGE's INSERT: each row's source columns after it, in order.
    const Rows* extra{};
    size_t extra_at{};

    Expected<void> init(Prepared& p, Binder& b, const Table& t, DmlRef s)
    {
        if (s.returning().empty()) return {};
        LOGOS_TRY(auto r, b.bind_returning(s.returning(), t, s.alias()));
        LOGOS_TRY(exprs, compile(r.exprs));
        on = true;
        p.names = r.names;
        p.types = r.types;
        LOGOS_TRY_VOID(check_shape(p));
        p.rows = Rows(r.types);
        return {};
    }

    Expected<void> add(Prepared& p, RowRef row, Ctx& ctx)
    {
        if (!on) return {};
        Row out(exprs.size());
        Row cat;
        if (extra) {
            cat.assign(row.begin(), row.end());
            Row x(extra->arity());
            extra->decode(extra_at++, x);
            cat.insert(cat.end(), x.begin(), x.end());
            row = RowRef(cat);
        }
        for (size_t i = 0; i < exprs.size(); i++) {
            LOGOS_TRY(out[i], eval(*exprs[i], row, ctx));
        }
        LOGOS_TRY(uint32_t n, p.rows.append(out));
        (void)n;
        return {};
    }
};

// SQ3: a value given for a GENERATED ALWAYS identity column (PostgreSQL's
// rewriteTargetListIU).
Unexpected insert_into_always(const Column& col)
{
    if (col.generated) {
        return sql_error_detail("428C9", std::format("cannot insert a non-DEFAULT value into column \"{}\"", col.name),
                                std::format("Column \"{}\" is a generated column.", col.name));
    }
    return sql_error_detail_hint("428C9", std::format("cannot insert a non-DEFAULT value into column \"{}\"", col.name),
                                 std::format("Column \"{}\" is an identity column defined as GENERATED ALWAYS.", col.name),
                                 "Use OVERRIDING SYSTEM VALUE to override.");
}

// An UPDATE's (ON CONFLICT DO UPDATE's) value for it other than DEFAULT.
Unexpected update_always(const Column& col)
{
    if (col.generated) {
        return sql_error_detail("428C9", std::format("column \"{}\" can only be updated to DEFAULT", col.name),
                                std::format("Column \"{}\" is a generated column.", col.name));
    }
    return sql_error_detail("428C9", std::format("column \"{}\" can only be updated to DEFAULT", col.name),
                            std::format("Column \"{}\" is an identity column defined as GENERATED ALWAYS.", col.name));
}

// ON CONFLICT DO UPDATE's SET and WHERE bound over the table and `excluded`.
// Also when the statement is described: their parameters are the
// statement's (Prisma's upsert: $8.. in SET and WHERE, after the VALUES').
Expected<void> bind_conflict_update(Binder& b, const Table& t, DmlRef s,
                                    std::vector<std::pair<int, BExprP>>& sets, BExprP& where)
{
    const ConflictRef oc = s.on_conflict();
    for (const auto& [name, e]: oc.sets()) {
        const int i = t.find(name);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, t.name));
        }
        for (const auto& x: sets) {
            if (x.first == i) return sql_error("42601", std::format("multiple assignments to same column \"{}\"", name));
        }
        if (e->kind() == EK::default_) {
            LOGOS_TRY(auto d, column_default(b, t.cols[size_t(i)]));
            LOGOS_TRY(auto be, compile(std::move(d)));
            sets.emplace_back(i, be);
            continue;
        }
        if (t.cols[size_t(i)].identity == 'a' || t.cols[size_t(i)].generated) return update_always(t.cols[size_t(i)]);
        // SET c[i] = v, c.f = v: c is the target's column, not excluded's
        // (the assignment's base qualified; G12).
        ExprH se = e;
        if (e->kind() == EK::func && (e->op() == "\x01array_set" || e->op() == "\x01field_set")) {
            // M4 B2c3b: a new path down to the base (the statement's tree is not changed).
            const std::string q = s.alias().empty() ? t.name : s.alias();
            auto base = [&](this auto& self, const ExprH& x) -> ExprH {
                const bool set = x->kind() == EK::func && (x->op() == "\x01array_set" || x->op() == "\x01field_set");
                if (set && !x->args().empty()) {
                    ast::Expr v = node_value(*x, x.doc());
                    v.args[0] = self(x.operand(x->args()[0]));
                    return make_node(std::move(v));
                }
                if (x->kind() != EK::column || !x->qual().empty()) return x;
                ast::Expr v = node_value(*x, x.doc());
                v.qual = q;
                return make_node(std::move(v));
            };
            se = base(e);
        }
        LOGOS_TRY(auto v, b.bind_over_tables(*se, t, s.alias(), "excluded"));
        LOGOS_TRY(v, b.coerce_assign(v, t.cols[size_t(i)].type, name));
        LOGOS_TRY(auto be, compile(std::move(v)));
        sets.emplace_back(i, be);
    }
    if (oc.where()) {
        LOGOS_TRY(auto cond, b.bind_over_tables(*oc.where(), t, s.alias(), "excluded"));
        LOGOS_TRY(where, compile(std::move(cond)));
        if (where->type.id != TypeId::boolean) {
            return sql_error_at("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(where->type)), leftmost_pos(*oc.where()));
        }
    }
    return {};
}

// H-R7: an ON CONFLICT inference's WHERE implies a partial index's predicate
// (the planner's predicate_implied_by in its plain cases): each conjunct of
// the predicate one of the WHERE's, or implied by one as `column op constant`
// of the same column (a > 4 implies a > 3).
void conjuncts(ExprRef e, std::vector<ExprRef>& r)
{
    if (e.kind() == EK::binary && e.op() == "and") {
        conjuncts(e.args()[0], r);
        conjuncts(e.args()[1], r);
        return;
    }
    r.push_back(e);
}

struct ColumnBound {
    std::string col, op;
    double c{};
};

std::optional<ColumnBound> column_bound(ExprRef e)
{
    static constexpr std::string_view ops[] = {"<", "<=", "=", ">=", ">"};
    if (e.kind() != EK::binary || std::ranges::find(ops, std::string_view(e.op())) == std::end(ops)) return std::nullopt;
    ExprRef l = e.args()[0];
    ExprRef r = e.args()[1];
    std::string op(e.op());
    if (l.kind() != EK::column) {   // 3 < a: a > 3
        std::swap(l, r);
        op = op == "<" ? ">" : op == "<=" ? ">=" : op == ">" ? "<" : op == ">=" ? "<=" : op;
    }
    if (l.kind() != EK::column || !l.qual().empty()) return std::nullopt;
    double sign = 1;
    if (r.kind() == EK::unary && r.op() == "-") {
        sign = -1;
        r = r.args()[0];
    }
    if (r.kind() != EK::literal || (r.lit() != Lit::integer && r.lit() != Lit::decimal)) return std::nullopt;
    return ColumnBound{l.text(), op, sign * std::strtod(std::string(r.text()).c_str(), nullptr)};
}

bool bound_implies(const ColumnBound& t, const ColumnBound& p)
{
    if (t.col != p.col) return false;
    auto lower = [](const std::string& o) { return o == ">" || o == ">="; };
    auto upper = [](const std::string& o) { return o == "<" || o == "<="; };
    if (p.op == "=") return t.op == "=" && t.c == p.c;
    if (lower(p.op)) {
        if (!(lower(t.op) || t.op == "=")) return false;
        // t: x > tc or x >= tc or x = tc; p: x > pc or x >= pc
        if (p.op == ">=") return t.c >= p.c;
        return t.op == ">" ? t.c >= p.c : t.c > p.c;
    }
    if (upper(p.op)) {
        if (!(upper(t.op) || t.op == "=")) return false;
        if (p.op == "<=") return t.c <= p.c;
        return t.op == "<" ? t.c <= p.c : t.c < p.c;
    }
    return false;
}

bool predicate_implied(ExprRef where, ExprRef pred, const Table& t)
{
    if (!where) return false;
    std::vector<ExprRef> ts, ps;
    conjuncts(where, ts);
    conjuncts(pred, ps);
    // The conjuncts as trees over the table (D5): equal trees, one condition. (`where`'s names
    // with their schemas, as the stored predicate's are: S8.)
    const l3::Scope scope{&t};
    std::vector<std::optional<l3::Tree>> tt;
    for (ExprRef x: ts) {
        auto r = l3::of(x, scope);
        tt.push_back(r ? std::optional<l3::Tree>(std::move(*r)) : std::nullopt);
    }
    for (ExprRef p: ps) {
        auto pt = l3::of(p, scope);
        const auto pb = column_bound(p);
        bool ok = false;
        for (size_t i = 0; i < ts.size(); i++) {
            if (pt && tt[i] && l3::equal(*tt[i], *pt)) ok = true;
            else if (pb) {
                if (auto tb = column_bound(ts[i]); tb && bound_implies(*tb, *pb)) ok = true;
            }
            if (ok) break;
        }
        if (!ok) return false;
    }
    return true;
}

// S15 (docs/sql-stored-expressions-design.md): what ON CONFLICT's target names is there and binds
// (PostgreSQL's transformOnConflictClause); `rel` the relation as the statement names it, a view too.
// Which index it is (insert_on_conflict's) is asked when it runs.
Expected<void> conflict_target_binds(Binder& b, const Table& t, const std::string& rel, ConflictRef oc)
{
    if (!oc.constraint().empty()) {
        const auto name = oc.constraint();
        const bool there = std::ranges::contains(t.checks, name, &Table::Check::name) || std::ranges::contains(t.fkeys, name, &ForeignKey::name)
            || std::ranges::any_of(t.uniques, [&](const UniqueKey& u) { return u.name == name && !u.index; })
            || std::ranges::any_of(t.cols, [&](const Column& c) { return c.not_null && c.nn_name == name; });
        if (there) return {};
        return sql_error("42704", std::format("constraint \"{}\" for table \"{}\" does not exist", name, rel));
    }
    if (oc.cols().empty() && oc.update()) {
        return sql_error_detail_hint("42601", "ON CONFLICT DO UPDATE requires inference specification or constraint name", {},
                                     "For example, ON CONFLICT (column_name).");
    }
    for (size_t k = 0; k < oc.cols().size(); k++) {
        const ExprRef x = k < oc.exprs().size() ? ExprRef(oc.exprs()[k]) : ExprRef();
        if (!x) {
            if (t.find(oc.cols()[k]) < 0) return sql_error("42703", std::format("column \"{}\" does not exist", oc.cols()[k]));
        }
        else if (x.kind() == EK::column && x.qual().empty()) {
            if (t.find(x.text()) < 0) return sql_error_at("42703", std::format("column \"{}\" does not exist", x.text()), x.pos());
        }
        else {
            LOGOS_TRY(auto bx, b.bind_index_part(x, t, false, true, x.pos()));
            (void)bx;
        }
    }
    if (oc.index_where()) {
        LOGOS_TRY(auto bw, b.bind_index_part(*oc.index_where(), t, true, true));
        (void)bw;
    }
    return {};
}

// INSERT ... ON CONFLICT (docs 6.6): the proposed rows one at a time against
// the table's state, the statement's writes included.
// F5: a row's BEFORE INSERT triggers, its checks, then its conflict, as
// ExecInsert's; `fi` and `fu` the INSERT's and DO UPDATE's triggers.
Expected<void> insert_on_conflict(Prepared& p, Ctx& ctx, Binder& b, Table& t, const Rows& rows, Returner& ret,
                                  const RowChecks& checks, TriggerFire& fi, TriggerFire* fu, DmlRef s,
                                  const RowChecks& view_conflict, PartFire* pf,
                                  const std::vector<std::pair<int, BExprP>>& sets, const BExprP& where)
{
    auto& st = *p.engine->st;
    const ConflictRef oc = s.on_conflict();
    const size_t nk = st.keys_given(t) ? 0 : t.uniques.size();   // (keys given as the rows are written are in nobody's way)
    const size_t w = t.cols.size();
    // G16: DO UPDATE's existing row passes the UPDATE and SELECT policies'
    // USING (before WHERE), its new row UPDATE's checks, not INSERT's.
    RowChecks conflict_checks, update_checks;
    const bool rls = oc.update() && t.rls;
    if (rls) {
        LOGOS_TRY_VOID(add_checks(conflict_checks, b.rls_checks(t, 'w', true, '\x04')));
        for (const auto& c: checks) {
            if (!c.first.starts_with('\x03')) update_checks.push_back(c);
        }
        LOGOS_TRY_VOID(add_checks(update_checks, b.rls_checks(t, 'w', true)));
    }
    const RowChecks& new_checks = rls ? update_checks : checks;

    std::vector<bool> arbiter(nk, false);

    bool every_arbiter = false;   // P1c2b: DO NOTHING without a target: a leaf's keys' conflicts too
    // P1c2b: an invalid key of a partitioned table no arbiter (infer_arbiter_indexes: indisvalid).
    auto usable = [&](size_t u) {
        const UniqueKey& k = t.uniques[u];
        if (!k.index) return !k.invalid;
        const Index* ix = st.catalog().index(rel_key(t.schema, k.name));
        return !ix || ix->valid;
    };
    // H-R7: the derived UNIQUE indexes (expressions, predicates) arbiters too,
    // as PostgreSQL's infer_arbiter_indexes': all with no target, those whose
    // keys and predicate the target names.
    const auto derived = st.derived_unique_indexes(t);
    std::vector<const Index*> derived_arbiters;
    if (!oc.constraint().empty()) {
        bool found = false;
        // A constraint's name (conflict_target_binds'): a key's, another has no index.
        for (size_t u = 0; u < nk; u++) {
            if (t.uniques[u].name == oc.constraint() && !st.catalog().index(rel_key(t.schema, oc.constraint()))) arbiter[u] = found = true;
        }
        if (!found) return sql_error("42809", "constraint in ON CONFLICT clause has no associated index");
    }
    else if (!oc.cols().empty()) {
        std::vector<int> cols;
        std::vector<l3::Tree> exprs;   // the expressions' trees over the table (D5)
        const l3::Scope scope{&t};
        for (size_t k = 0; k < oc.cols().size(); k++) {
            const ExprRef x = k < oc.exprs().size() ? ExprRef(oc.exprs()[k]) : ExprRef();
            if (!x || (x.kind() == EK::column && x.qual().empty())) {
                cols.push_back(t.find(x ? x.text() : oc.cols()[k]));
                continue;
            }
            LOGOS_TRY(auto tx, l3::of(*with_schemas(st, borrowed(x), t), scope));   // S8
            exprs.push_back(std::move(tx));
        }
        std::ranges::sort(cols);
        cols.erase(std::unique(cols.begin(), cols.end()), cols.end());
        const ExprH where = oc.index_where() ? with_schemas(st, borrowed(oc.index_where()), t) : ExprH();   // S8
        bool found = false;
        if (exprs.empty()) {   // a key without a predicate fits any inference WHERE
            for (size_t u = 0; u < nk; u++) {
                auto uc = t.uniques[u].cols;
                std::ranges::sort(uc);
                if (uc == cols && usable(u)) arbiter[u] = found = true;
            }
        }
        for (const Index* ix: derived) {
            std::vector<int> ic;
            for (size_t k = 0; k < ix->cols.size(); k++) {
                ExprRef e = k < ix->exprs.size() ? ExprRef(ix->exprs[k]) : ExprRef();
                if (!e) ic.push_back(ix->cols[k]);
            }
            std::ranges::sort(ic);
            ic.erase(std::unique(ic.begin(), ic.end()), ic.end());
            if (ic != cols) continue;
            // Its expressions the target's, each list as a set.
            std::vector<l3::Tree> ie;
            for (size_t k = 0; k < ix->cols.size(); k++) {
                ExprRef e = k < ix->exprs.size() ? ExprRef(ix->exprs[k]) : ExprRef();
                if (!e) continue;
                LOGOS_TRY(auto te, l3::of(e, scope));
                ie.push_back(std::move(te));
            }
            if (!l3::same_set(ie, exprs)) continue;
            // Its predicate implied by the inference's: the same (the planner's
            // predicate_implied_by, its plain case).
            if (ix->where && !predicate_implied(where, *ix->where, t)) continue;
            derived_arbiters.push_back(ix);
            found = true;
        }
        if (!found) {
            return sql_error("42P10", "there is no unique or exclusion constraint matching the ON CONFLICT specification");
        }
    }
    else {
        arbiter.assign(nk, !t.part_spec);   // (P1c2b: a partitioned table's: its leaves' keys, below)
        derived_arbiters = derived;
        every_arbiter = true;
    }

    // The keys without an index (C10): a set of the table's, a row id per one
    // (-1: a key no longer there).
    std::vector<RowSet> keys;
    std::vector<std::vector<std::optional<int64_t>>> key_ids(nk);
    bool scan_needed = false;
    for (size_t u = 0; u < nk; u++) {
        keys.push_back(key_set(t, t.uniques[u]));
        scan_needed |= !key_indexed(t, t.uniques[u]);
    }
    auto note = [&](RowRef row, int64_t id) -> Expected<void> {
        for (size_t u = 0; u < nk; u++) {
            if (key_indexed(t, t.uniques[u])) continue;
            if (auto k = key_of(t.uniques[u], row)) {
                LOGOS_TRY(auto fi, keys[u].find_or_insert(*k));
                if (key_ids[u].size() <= fi.first) key_ids[u].resize(fi.first + 1);
                key_ids[u][fi.first] = id;
            }
        }
        return {};
    };
    auto forget = [&](RowRef row) {
        for (size_t u = 0; u < nk; u++) {
            if (key_indexed(t, t.uniques[u])) continue;
            if (auto k = key_of(t.uniques[u], row)) {
                const int64_t i = keys[u].find(*k);
                if (i >= 0) key_ids[u][size_t(i)].reset();
            }
        }
    };
    if (scan_needed) {
        LOGOS_TRY_VOID(st.stream(t, [&](int64_t id, RowRef r) -> Expected<bool> {
            LOGOS_TRY_VOID(note(r, id));
            return true;
        }));
    }
    // The row id of the row whose key u equals row's, or none.
    using MaybeId = std::optional<int64_t>;
    auto in_way = [&](size_t u, RowRef row) -> Expected<MaybeId> {
        auto k = key_of(t.uniques[u], row);
        if (!k) return MaybeId{};
        if (key_indexed(t, t.uniques[u])) {
            LOGOS_TRY(auto ids, key_rows(st, t, t.uniques[u], *k, ctx));
            return ids.empty() ? MaybeId{} : MaybeId{ids[0]};
        }
        const int64_t i = keys[u].find(*k);
        return i < 0 || size_t(i) >= key_ids[u].size() ? MaybeId{} : key_ids[u][size_t(i)];
    };

    // H-R7: the row whose key in a derived arbiter equals row's (its
    // predicate true, its keys not NULL), or none.
    Row dvals;
    auto in_way_derived = [&](const Index& ix, const Row& row) -> Expected<MaybeId> {
        TextPool kp;
        LOGOS_TRY(bool has_entry, index_keys(st, t, ix, row, dvals, kp));
        if (!has_entry) return MaybeId{};
        if (ix.nulls_not_distinct) {
            LOGOS_TRY(auto ids, st.lookup_nulls_equal(ix.ctr, dvals));
            return ids.empty() ? MaybeId{} : MaybeId{ids[0]};
        }
        for (const auto& v: dvals) {
            if (v.null) return MaybeId{};
        }
        LOGOS_TRY(auto ids, st.lookup(ix.ctr, dvals));
        return ids.empty() ? MaybeId{} : MaybeId{ids[0]};
    };

    std::unordered_set<int64_t> touched;
    // P1c2b: a partitioned table's rows' leaves' keys (its index: a row at a time).
    std::optional<LeafKeys> leaf_keys;
    if (t.part_spec) {
        LOGOS_TRY(auto lk, LeafKeys::of(st, t));
        if (lk.keyed) {
            lk.by_rows = false;
            leaf_keys.emplace(std::move(lk));
        }
    }
    // FK1: the rows written, checked when all are (insert_rows).
    const bool fk_child = !t.fkeys.empty(), fk_parent = fk_referenced(st, t);   // (P1c4b: a tree's levels)
    std::optional<Rows> fk_ins, fk_old, fk_new;
    if (fk_child || fk_parent) {
        fk_ins.emplace(types_of(t));
        fk_old.emplace(types_of(t));
        fk_new.emplace(types_of(t));
    }
    // F5: the AFTER ROW events in their order (true: an insert, its row in
    // ins; false: an update, in upd_old and upd_new).
    const bool bi = fi.any('b', true) || (pf && pf->any('b', TrigInsert));
    const bool bu = (fu && fu->any('b', true)) || (pf && pf->any('b', TrigUpdate));
    const bool after = fi.any('a', true) || (fu && fu->any('a', true));   // (P1c3: a partitioned table's: pf's)
    Rows ins(types_of(t)), upd_old(types_of(t)), upd_new(types_of(t));
    std::vector<bool> events;
    Row row(w), old(w), nr(w), both(2 * w);
    for (size_t i = 0; i < rows.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        rows.decode(i, row);
        uint64_t row_leaf = 0;   // P1c3
        if (bi && pf) {
            LOGOS_TRY(auto lf, row_route(st, t, row, ctx));
            if (lf.table) {
                row_leaf = lf.table->oid;
                LOGOS_TRY(bool keep, pf->before_row(row_leaf, TrigInsert, nullptr, &row));
                if (!keep) continue;
            }
        }
        else if (bi) {
            LOGOS_TRY(bool keep, fi.before_row(nullptr, &row));
            if (!keep) continue;
        }
        {
            PartRoute route;
            if (row_leaf) ctx.route_out = &route;
            auto c = check_row(t, row, checks, ctx);
            ctx.route_out = nullptr;
            LOGOS_TRY_VOID(std::move(c));
            if (row_leaf && route.table && route.table->oid != row_leaf) {   // P1c3: moved by a leaf's own BEFORE trigger
                auto lt = st.catalog().table_of_rid(row_leaf);
                return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", lt ? lt->name : std::string()),
                                        failing_row(row));
            }
        }
        MaybeId found_way;
        for (size_t u = 0; u < nk && !found_way; u++) {
            if (arbiter[u]) {
                LOGOS_TRY(found_way, in_way(u, row));
            }
        }
        for (size_t d = 0; d < derived_arbiters.size() && !found_way; d++) {
            LOGOS_TRY(found_way, in_way_derived(*derived_arbiters[d], row));
        }
        if (!found_way) {
            for (size_t u = 0; u < nk; u++) {
                if (arbiter[u] || t.part_spec) continue;   // (P1c2b: a partitioned table's: its leaves')
                LOGOS_TRY(MaybeId x, in_way(u, row));
                if (x) return duplicate_in(storage_of(ctx.st), t, t.uniques[u], row, ctx);
            }
            if (leaf_keys) {   // P1c2b
                auto ok = leaf_keys->check(row, ctx);
                if (!ok) {
                    if (every_arbiter && sqlstate(ok.error()) == "23505") continue;
                    return std::unexpected(std::move(ok.error()));
                }
            }
            LOGOS_TRY(const int64_t id, row_insert(st, t, row, ctx));
            LOGOS_TRY_VOID(note(row, id));
            if (fk_child) {
                LOGOS_TRY(uint32_t k, fk_ins->append(row));
                (void)k;
            }
            touched.insert(id);
            p.changes++;
            LOGOS_TRY_VOID(ret.add(p, row, ctx));
            if (pf) { LOGOS_TRY_VOID(pf->after_row(pf->leaf_of_tag(part_tag(id)), TrigInsert, nullptr, &row)); }   // P1c3
            if (after) {
                LOGOS_TRY(uint32_t k, ins.append(row));
                (void)k;
                events.push_back(true);
            }
            continue;
        }
        if (!oc.update()) continue;
        int64_t way = *found_way;
        if (touched.contains(way)) {
            return sql_error("21000", "ON CONFLICT DO UPDATE command cannot affect row a second time");
        }
        LOGOS_TRY(auto found, st.read(t, std::span<const int64_t>(&way, 1)));
        found.first.decode(0, old);
        std::copy(old.begin(), old.end(), both.begin());
        std::copy(row.begin(), row.end(), both.begin() + ptrdiff_t(w));
        if (rls) { LOGOS_TRY_VOID(rls_check_row(t, old, conflict_checks, ctx)); }
        for (const auto& [name, e]: view_conflict) {   // P1a: the views' WHEREs see it
            LOGOS_TRY(auto v, eval(*e, old, ctx));
            if (v.null || !v.b) return sql_error("55000", std::format("conflicting row is not visible through view \"{}\"", name.substr(1)));
        }
        if (where) {
            LOGOS_TRY(bool hit, eval_pred(*where, both, ctx));
            if (!hit) continue;
        }
        nr = old;
        for (const auto& [c, e]: sets) {
            auto v = eval(*e, both, ctx);
            if (!v) [[unlikely]] return Unexpected(set_error(std::move(v.error()), t, c, oc.sets(), ctx));
            nr[size_t(c)] = std::move(*v);
        }
        const uint64_t way_leaf = pf ? pf->leaf_of_tag(part_tag(way)) : 0;   // P1c3
        if (bu && pf) {
            LOGOS_TRY(bool keep, pf->before_row(way_leaf, TrigUpdate, &old, &nr));
            if (!keep) continue;
        }
        else if (bu) {
            LOGOS_TRY(bool keep, fu->before_row(&old, &nr));
            if (!keep) continue;
        }
        if (t.part_spec) {
            // ExecCrossPartitionUpdate's refusal under INSERT (P1c3).
            PartRoute route;
            ctx.route_out = &route;
            auto c = check_row(t, nr, new_checks, ctx);
            ctx.route_out = nullptr;
            LOGOS_TRY_VOID(std::move(c));
            if (route.table && part_tag(way) && route.tag != part_tag(way)) {
                return sql_error_detail("0A000", "invalid ON UPDATE specification",
                                        "The result tuple would appear in a different partition than the original tuple.");
            }
        }
        else {
            LOGOS_TRY_VOID(check_row(t, nr, new_checks, ctx));
        }
        for (size_t u = 0; u < nk && !t.part_spec; u++) {   // (P1c2b: a partitioned table's: its leaves')
            LOGOS_TRY(MaybeId x, in_way(u, nr));
            if (x && *x != way) return duplicate_in(storage_of(ctx.st), t, t.uniques[u], nr, ctx);
        }
        if (leaf_keys) {   // P1c2b
            const std::unordered_set<int64_t> self{way};
            LOGOS_TRY_VOID(leaf_keys->check(nr, ctx, nullptr, &self));
        }
        LOGOS_TRY(way, row_update(st, t, way, nr, old, ctx));
        forget(old);
        LOGOS_TRY_VOID(note(nr, way));
        if (fk_child || fk_parent) {
            LOGOS_TRY(uint32_t k, fk_old->append(old));
            LOGOS_TRY(k, fk_new->append(nr));
            (void)k;
        }
        touched.insert(way);
        p.changes++;
        LOGOS_TRY_VOID(ret.add(p, nr, ctx));
        if (pf) { LOGOS_TRY_VOID(pf->after_row(way_leaf, TrigUpdate, &old, &nr)); }   // P1c3
        if (after) {
            LOGOS_TRY(uint32_t k, upd_old.append(old));
            LOGOS_TRY(k, upd_new.append(nr));
            (void)k;
            events.push_back(false);
        }
    }
    if (fk_child) {
        LOGOS_TRY_VOID(fk_check_children(st, t, *fk_ins, nullptr, ctx));
        LOGOS_TRY_VOID(fk_check_children(st, t, *fk_new, &*fk_old, ctx));
    }
    if (fk_parent) {
        LOGOS_TRY_VOID(fk_check_parent(st, t, *fk_old, &*fk_new, ctx, &p));
    }
    // F5: AFTER ROW, the events in order.
    size_t ni = 0, nu = 0;
    for (const bool insert: events) {
        Rows o(types_of(t)), n(types_of(t));
        if (insert) {
            ins.decode(ni++, row);
            LOGOS_TRY(uint32_t k, n.append(row));
            (void)k;
            LOGOS_TRY_VOID(fi.after_rows(nullptr, &n));
            continue;
        }
        upd_old.decode(nu, old);
        upd_new.decode(nu++, nr);
        LOGOS_TRY(uint32_t k, o.append(old));
        LOGOS_TRY(k, n.append(nr));
        (void)k;
        LOGOS_TRY_VOID(fu->after_rows(&o, &n));
    }
    if (pf) { LOGOS_TRY_VOID(pf->fire_after()); }   // P1c3
    return {};
}

// A column's default for a write to the binder's target (P1e: a partition's
// its table's: its own or its parents').
Expected<ExprH> target_default(Binder&, const Column& col)
{
    return col.default_;
}

// S6a (docs/sql-stored-expressions-design.md, D7): an error of col's DEFAULT placed in
// its source, the column in CONTEXT (the evaluation's error path only).
[[gnu::noinline, gnu::cold]] Error default_error(Error e, const Table& t, const Column& col, Ctx& ctx)
{
    if (!col.default_ || !ctx.st || col.identity) return e;   // (an identity's nextval: no text of the user's)
    return placed_in_source(std::move(e), *ctx.st, col.default_, RowRef{}, ctx,
                            std::format("default value of column \"{}\" of relation \"{}\"", col.name, t.name),
                            [&](Binder& b, ExprRef x) -> Expected<BExprP> {
                                LOGOS_TRY(auto d, b.bind_scalar(x));
                                LOGOS_TRY(d, b.coerce_assign(d, col.type, col.name));
                                return compile(std::move(d));
                            });
}

// S6a: an error of SET's value for column c: its default's when the SET is DEFAULT.
[[gnu::noinline, gnu::cold]] Error set_error(Error e, const Table& t, int c, SetRefs sets, Ctx& ctx)
{
    if (c < 0 || size_t(c) >= t.cols.size()) return e;
    for (const auto& [name, x]: sets) {
        if (x && x->kind() == EK::default_ && t.find(name) == c) return default_error(std::move(e), t, t.cols[size_t(c)], ctx);
    }
    return e;
}

// A column's bound DEFAULT evaluated, its error placed (COPY's).
[[gnu::noinline]] Expected<Value> eval_default(const BExpr& d, const Table& t, size_t col, Ctx& ctx)
{
    auto v = eval(d, RowRef{}, ctx);
    if (!v) [[unlikely]] return Unexpected(default_error(std::move(v.error()), t, t.cols[col], ctx));
    return v;
}

// DEFAULT for a column: its default, or a null of its type.
Expected<SExpr> column_default(Binder& b, const Column& col)
{
    LOGOS_TRY(auto d, target_default(b, col));
    if (d) {
        LOGOS_TRY(auto e, b.bind_scalar(*d));
        return b.coerce_assign(e, col.type, col.name);
    }
    return b.value_of(Value::null_of(col.type.id), col.type);
}

// INSERT's rows after their defaults and checks (COPY FROM's too: docs/sql-copy-design.md):
// the unique keys against each other and the table, RETURNING, the writes. An
// error of a row goes through `at_row` (COPY's CONTEXT of its line).
Expected<void> insert_rows(Prepared& p, Ctx& ctx, Table& t, Rows& rows, Returner& ret,
                           const std::function<Error(Error&&, size_t)>& at_row, Error* failed = nullptr,
                           const std::vector<uint32_t>* tags = nullptr, bool keys = true)
{
    // P1e: a partitioned target's rows' leaves (check_row's routes), one each.
    if (tags && tags->size() != rows.size()) tags = nullptr;
    auto& st = *p.engine->st;
    Row row(t.cols.size());
    auto placed = [&](Unexpected e, size_t i) -> Unexpected {
        if (!at_row) return e;
        return Unexpected(at_row(std::move(e.error()), i));
    };
    if (t.part_spec) [[unlikely]] {
        // P1c2b: a partitioned table's: its rows' leaves' keys.
        LOGOS_TRY(auto lk, LeafKeys::of(st, t));
        if (lk.keyed) {
            Row scratch;
            for (size_t i = 0; i < rows.size(); i++) {
                if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                rows.decode(i, row);
                PartRoute given;
                if (tags) {
                    const uint32_t tag = (*tags)[i];
                    if (tag && tag <= lk.tree->leaves.size()) {
                        if (auto r = lk.tree->rels.find(lk.tree->leaves[tag - 1]); r != lk.tree->rels.end()) {
                            given = PartRoute{r->second.table, r->second.tag, !lk.tree->orders.empty()};   // (rel_row: the row itself when one order)
                        }
                    }
                }
                auto ok = lk.check(row, ctx, given.table ? &given : nullptr);
                if (!ok) return placed(Unexpected(std::move(ok.error())), i);
            }
        }
    }
    else if (!t.uniques.empty() && !st.keys_given(t)) {
        // A key with an index: the rows of the statement, then the index;
        // without one (C10): the table's keys by a scan.
        std::vector<RowSet> sets;
        for (const auto& u: t.uniques) sets.push_back(key_set(t, u));
        bool scan_needed = false;
        for (const auto& u: t.uniques) scan_needed |= !key_indexed(t, u);
        if (scan_needed) {
            LOGOS_TRY_VOID(st.stream(t, [&](int64_t, RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                for (size_t u = 0; u < t.uniques.size(); u++) {
                    if (key_indexed(t, t.uniques[u])) continue;
                    if (auto k = key_of(t.uniques[u], r)) {
                        LOGOS_TRY(bool fresh, sets[u].insert(*k));
                        (void)fresh;
                    }
                }
                return true;
            }));
        }
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, row);
            for (size_t u = 0; u < t.uniques.size(); u++) {
                const auto& uk = t.uniques[u];
                if (auto k = key_of(uk, row)) {
                    LOGOS_TRY(bool fresh, sets[u].insert(*k));
                    if (!fresh) return placed(duplicate_in(storage_of(ctx.st), t, uk, row, ctx), i);
                    if (key_indexed(t, uk)) {
                        LOGOS_TRY(auto ids, key_rows(st, t, uk, *k, ctx));
                        if (!ids.empty()) return placed(duplicate_in(storage_of(ctx.st), t, uk, row, ctx), i);
                    }
                }
            }
        }
    }
    // A later row's CHECK failed: these rows' keys were checked first.
    if (failed) return std::unexpected(std::move(*failed));
    // RETURNING before the writes (Q-R4): its subqueries read the table as
    // the statement found it.
    if (ret.on) {
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, row);
            LOGOS_TRY_VOID(ret.add(p, row, ctx));
        }
    }
    // Many rows: as batches (C15); a few: a row at a time (a batch's runs cost
    // a find each, docs/ctr-api-design.md 7.4).
    // P-R4: between rows and batches (never inside the store's operation)
    // the statement polls its interrupt and yields at its slice: a long
    // write ignored statement_timeout and a cancel, its thread's other
    // sessions waited for it.
    // H-R7: a derived UNIQUE index's error (the store's, at the entry) names
    // its row (COPY's CONTEXT line): a row at a time then.
    if (rows.size() >= 64 && (!at_row || st.derived_unique_indexes(t).empty())) {
        constexpr size_t Batch = 1024;
        for (size_t from = 0; from < rows.size(); from += Batch) {
            LOGOS_TRY_VOID(ctx.poll_interrupt());
            const size_t n = std::min(Batch, rows.size() - from);
            LOGOS_TRY_VOID(rows_append(st, t, n, [&](size_t i, Row& r) { rows.decode(from + i, r); }, ctx, tags ? tags->data() + from : nullptr));
        }
    }
    else {
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, row);
            auto id = row_insert(st, t, row, ctx);   // (a few rows: routed here)
            if (!id) [[unlikely]] return placed(Unexpected(std::move(id.error())), i);
        }
    }
    p.changes = int64_t(rows.size());
    // FK1: the rows' foreign keys, once all are written (a row may
    // reference one the statement wrote: PostgreSQL's AFTER triggers).
    // (`keys` false: the caller's.)
    if (!keys) return {};
    return fk_check_children(st, t, rows, nullptr, ctx);
}

// errcode_for_file_access: an errno's SQLSTATE (Q-R21: EROFS, EPERM, EISDIR
// were 58030).
std::string_view file_access_state(int err) noexcept
{
    switch (err) {
        case EPERM: case EACCES: case EROFS: return "42501";
        case ENOENT: return "58P01";
        case EEXIST: return "58P02";
        case ENOTDIR: case EISDIR: case ENOTEMPTY: return "42809";
        case ENOSPC: return "53100";
        case ENFILE: case EMFILE: return "53000";
        case EIO: return "58030";
        default: return "XX000";
    }
}

Expected<void> open_copy_file(Prepared& p, bool from, std::shared_ptr<CopyFile>& file)
{
    const std::string name(CopyRef(*p.stmt).file());
    if (!from && !name.starts_with('/')) return sql_error("42602", "relative path not allowed for COPY to file");
    file = std::make_shared<CopyFile>();
    const mode_t old = from ? 0 : ::umask(S_IWGRP | S_IWOTH);
    file->f = std::fopen(name.c_str(), from ? "rb" : "wb");
    const int err = errno;
    if (!from) ::umask(old);
    if (!file->f) {
        const std::string state(file_access_state(err));
        const std::string hint = err == ENOENT || err == EACCES
            ? std::format("COPY {} instructs the PostgreSQL server process to {} a file. You may want a client-side facility such as psql's \\copy.",
                          from ? "FROM" : "TO", from ? "read" : "write")
            : std::string();
        return sql_error_detail_hint(state, std::format("could not open file \"{}\" for {}: {}", name, from ? "reading" : "writing",
                                                        std::strerror(err)),
                                     "", hint);
    }
    struct stat sb{};
    if (::fstat(::fileno(file->f), &sb) == 0 && S_ISDIR(sb.st_mode)) {
        return sql_error("42809", std::format("\"{}\" is a directory", name));
    }
    if (from) {
        auto buf = std::make_shared<std::string>();
        p.copy_io.in = [file, buf]() -> Expected<std::optional<std::string_view>> {
            buf->resize(65536);
            const size_t got = std::fread(buf->data(), 1, buf->size(), file->f);
            if (got == 0) {
                if (std::ferror(file->f)) {
                    const int e = errno;
                    return sql_error(file_access_state(e), std::format("could not read from COPY file: {}", std::strerror(e)));
                }
                return std::optional<std::string_view>();
            }
            return std::optional<std::string_view>(std::string_view(*buf).substr(0, got));
        };
    }
    else {
        p.copy_io.out = [file](std::string_view b) -> Expected<void> {
            if (std::fwrite(b.data(), 1, b.size(), file->f) != b.size()) {
                const int e = errno;
                return sql_error(file_access_state(e), std::format("could not write to COPY file: {}", std::strerror(e)));
            }
            return {};
        };
    }
    return {};
}

// COPY FROM (copyfrom.c, copyfromparse.c; docs/sql-copy-design.md): the
// stream's lines as rows of the table, then INSERT's keys and writes.
Expected<void> run_copy_from(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const CopyRef s(*p.stmt);   // B4e
    std::shared_ptr<CopyFile> file;
    if (!s.stdio()) {
        LOGOS_TRY_VOID(open_copy_file(p, true, file));
    }
    // The file's stream is this run's only.
    struct Unset {
        Prepared& p;
        bool on;
        ~Unset()
        {
            if (on) p.copy_io.in = {};
        }
    } unset{p, bool(file)};
    if (!p.copy_io.in) {
        return sql_error("0A000", "COPY FROM STDIN needs a stream: the client gave none (Statement::copy_streams)");
    }
    // The client's stream may switch fibers (msqld's waits on its socket):
    // another session's statement measures its stack from its own anchor.
    auto in = [&p]() -> Expected<std::optional<std::string_view>> {
        StackSuspend suspend;
        return p.copy_io.in();
    };
    auto t = st.catalog().table(st.catalog().resolve(std::string(s.schema()), std::string(s.name())));
    std::shared_ptr<TargetView> tv;
    if (!t) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(std::string(s.schema()), std::string(s.name()))));
    const auto& o = p.copy_opts;
    // FREEZE (copyfrom.c): rows no other transaction could have seen, so only
    // into a table created or truncated in the current subtransaction. The
    // rows are written as any others: what it promises holds.
    if (o.freeze) {
        // An open cursor could see the rows (copyfrom.c's ThereAreNoReadyPortals;
        // Q-R30: taken).
        if (p.engine->cursors && !p.engine->cursors->by_name.empty()) {
            for (;;) {
                auto c = in();
                if (!c || !*c) break;
            }
            return sql_error("25000", "cannot perform COPY FREEZE because of prior transaction activity");
        }
        auto in_current = [&](const std::map<uint64_t, uint64_t>& m) {
            const auto f = m.find(t->oid);
            return f != m.end() && f->second == p.engine->current_sub();
        };
        if (!in_current(p.engine->created_in) && !in_current(p.engine->truncated_in)) {
            // After CopyInResponse in PostgreSQL: the client's data is read
            // and dropped.
            for (;;) {
                auto c = in();
                if (!c || !*c) break;
            }
            return sql_error("55000", "cannot perform COPY FREEZE because the table was not created or truncated in the current subtransaction");
        }
    }
    const bool csv = o.format == CopyFormat::csv;
    std::vector<int> target;
    for (const auto& name: p.copy_names) target.push_back(t->find(name));
    const size_t n = target.size();
    if (st.catalog().has_roles()) {
        // G7b2: INSERT of the columns given.
        PermNeed need;
        need.rid = tv ? tv->levels[0].view->oid : t->oid;
        need.what = "table";
        need.name = tv ? tv->levels[0].view->name : t->name;
        need.table = t;
        need.privs = priv::insert;
        for (int i: target) {
            if (i >= 0) need.inserted.push_back(attnum_of(*t, size_t(i)));
        }
        LOGOS_TRY_VOID(check_perms(*p.engine, {need}));
    }
    if (t->rls) {   // G16: DoCopy's
        LOGOS_TRY(bool on, rls_applies_for(*p.engine, t->oid, std::nullopt));
        if (on) return sql_error_detail_hint("0A000", "COPY FROM not supported with row-level security", "", "Use INSERT statements instead.");
    }

    Binder b(st, p.plan_pool, p.param_types);
    b.target_view = tv;
    LOGOS_TRY(auto checks, compile(b.bind_checks(*t)));
    if (tv) { LOGOS_TRY_VOID(view_checks(b, *tv, checks)); }
    // H-R3: a domain's (an array of one's) checks at its column's input
    // (PostgreSQL's domain_in: the error's CONTEXT the column's).
    std::vector<BExprP> domain_in(t->cols.size());
    for (size_t i = 0; i < t->cols.size(); i++) {
        const auto& col = t->cols[i];
        const uint64_t d = col.domain ? col.domain : col.domain_elem;
        auto u = d ? st.catalog().user_type_by_rid(d) : nullptr;
        if (!u) continue;
        LOGOS_TRY(auto v, b.domain_checked(b.row_slot(0, col.type), *u, col.domain ? 0 : 1));
        LOGOS_TRY(domain_in[i], compile(std::move(v)));
    }
    // The defaults BeginCopyFrom prepares: the columns not copied take theirs,
    // with the DEFAULT option a copied one's marker too; a copied column's is
    // not bound otherwise (its error, e.g. a value too long, does not stop it).
    std::vector<BExprP> defaults(t->cols.size());
    std::vector<bool> copied(t->cols.size());
    for (int i: target) copied[size_t(i)] = true;
    for (size_t i = 0; i < t->cols.size(); i++) {
        LOGOS_TRY(auto d, target_default(b, t->cols[i]));   // P1c1: a partition's
        if (d && (!copied[i] || p.copy_opts.default_print)) {
            LOGOS_TRY(auto e, column_default(b, t->cols[i]));
            LOGOS_TRY(defaults[i], compile(std::move(e)));
        }
    }
    BExprP where;
    if (const ExprH w = s.where()) {
        // transformExpr's EXPR_KIND_COPY_WHERE (Q-R21: a subquery ran).
        if (ExprRef q = first_subquery(*w)) {
            return sql_error_at("0A000", "cannot use subquery in COPY FROM WHERE condition", uint32_t(q.pos()));
        }
        LOGOS_TRY(auto cond, b.bind_over_table(*w, *t, "", nullptr, "COPY FROM WHERE conditions"));
        LOGOS_TRY(where, compile(std::move(cond)));
        if (where->type.id != TypeId::boolean) {
            return sql_error_at("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(where->type)), leftmost_pos(*w));
        }
    }
    std::vector<bool> force_notnull(n, o.force_notnull_all), force_null(n, o.force_null_all);
    for (size_t k = 0; k < n; k++) {
        const auto& name = p.copy_names[k];
        if (std::ranges::find(o.force_notnull, name) != o.force_notnull.end()) force_notnull[k] = true;
        if (std::ranges::find(o.force_null, name) != o.force_null.end()) force_null[k] = true;
    }

    CopyReader rd(o, in);
    const std::string& rel = tv ? tv->levels[0].view->name : t->name;   // P1b: a partition's name
    // CopyFromErrorCallback's CONTEXT: a column's value, or the line.
    const std::string* att = nullptr;
    std::optional<std::string_view> attval;
    const bool binary = o.format == CopyFormat::binary;
    auto context = [&]() -> std::string {
        if (binary) {
            // The binary format's: no value, no line.
            if (att) return std::format("COPY {}, line {}, column {}", rel, rd.lineno, *att);
            return std::format("COPY {}, line {}", rel, rd.lineno);
        }
        if (att && attval) return std::format("COPY {}, line {}, column {}: \"{}\"", rel, rd.lineno, *att, copy_printout(*attval));
        if (att) return std::format("COPY {}, line {}, column {}: null input", rel, rd.lineno, *att);
        if (rd.line_valid) return std::format("COPY {}, line {}: \"{}\"", rel, rd.lineno, copy_printout(rd.line));
        return std::format("COPY {}, line {}", rel, rd.lineno);
    };
    auto placed = [&](Error&& e) { return Unexpected(with_context(std::move(e), context())); };
#define COPY_TRY(var, expr)                                     \
    auto var##_r = (expr);                                      \
    if (!var##_r) return placed(std::move(var##_r.error()));    \
    auto var = std::move(*var##_r)

    // The header: lines skipped; MATCH's names checked.
    if (o.header != 0) {
        const int skip = o.header == CopyHeaderMatch ? 1 : o.header;
        bool done = false;
        for (int i = 0; i < skip && !done; i++) {
            rd.lineno++;
            COPY_TRY(d, rd.read_line());
            done = d;
        }
        if (o.header == CopyHeaderMatch) {
            COPY_TRY(fields, rd.split(n));
            if (fields != n) {
                return placed(std::move(sql_error("22P04", std::format("wrong number of fields in header line: got {}, expected {}", fields, n))
                                            .error()));
            }
            for (size_t k = 0; k < n; k++) {
                const auto f = rd.field(k);
                if (!f) {
                    return placed(std::move(sql_error("22P04", std::format("column name mismatch in header line field {}: got null value "
                                                                           "(\"{}\"), expected \"{}\"", k + 1, o.null_print, p.copy_names[k]))
                                                .error()));
                }
                if (*f != p.copy_names[k]) {
                    return placed(std::move(sql_error("22P04", std::format("column name mismatch in header line field {}: got \"{}\", "
                                                                           "expected \"{}\"", k + 1, *f, p.copy_names[k]))
                                                .error()));
                }
            }
        }
        if (done) {
            LOGOS_TRY_VOID(rd.drain());
            p.changes = 0;
            return {};
        }
    }

    // F5: the table's INSERT triggers (CopyFrom's).
    TriggerFire fire(p, ctx, *t, TrigInsert);
    LOGOS_TRY_VOID(fire.statement('b'));
    std::optional<PartFire> pf;   // P1c3: a partitioned table's: its rows' leaves' row triggers
    if (t->part_spec) {
        pf.emplace(p, ctx, *t);
        LOGOS_TRY_VOID(pf->init(TrigInsert));
        if (pf->leaves.empty()) pf.reset();
    }
    const bool br = fire.any('b', true) || (pf && pf->any('b', TrigInsert));
    Rows rows(types_of(*t));
    Row row(t->cols.size());
    std::vector<uint64_t> linenos;
    PartRoute route;              // P1e: a partitioned target's row's leaf (check_row's)
    std::vector<uint32_t> tags;   // the rows' (insert_rows')
    TextPool row_pool;
    int64_t skipped = 0;

    // FORMAT binary (ReceiveCopyBinaryHeader, CopyFromBinaryOneRow,
    // CopyReadBinaryAttribute): the header, then a tuple at a time.
    std::string raw;
    std::vector<std::string> keeps(n);
    auto bad_binary = [](std::string m) { return sql_error("22P04", std::move(m)); };
    if (binary) {
        static constexpr std::string_view Signature{"PGCOPY\n\377\r\n\0", 11};
        raw.clear();
        LOGOS_TRY(size_t got, rd.read_raw(11, raw));
        if (got != 11 || raw != Signature) return bad_binary("COPY file signature not recognized");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(4, raw));
        if (got != 4) return bad_binary("invalid COPY file header (missing flags)");
        int32_t flags = BeReader(raw).i32();
        if (flags & (1 << 16)) return bad_binary("invalid COPY file header (WITH OIDS)");
        flags &= ~(1 << 16);
        if ((flags >> 16) != 0) return bad_binary("unrecognized critical flags in COPY file header");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(4, raw));
        const int32_t ext = got == 4 ? BeReader(raw).i32() : -1;
        if (ext < 0) return bad_binary("invalid COPY file header (missing length)");
        raw.clear();
        LOGOS_TRY(got, rd.read_raw(size_t(ext), raw));
        if (got != size_t(ext)) return bad_binary("invalid COPY file header (wrong length)");
    }
    auto binary_row = [&]() -> Expected<bool> {
        raw.clear();
        LOGOS_TRY(size_t got, rd.read_raw(2, raw));
        if (got != 2) return false;
        const int16_t count = BeReader(raw).i16();
        if (count == -1) {
            raw.clear();
            LOGOS_TRY(size_t more, rd.read_raw(1, raw));
            if (more > 0) return bad_binary("received copy data after EOF marker");
            return false;
        }
        if (size_t(count) != n || count < 0) {
            return bad_binary(std::format("row field count is {}, expected {}", count, n));
        }
        row_pool.clear();
        for (size_t k = 0; k < n; k++) {
            const auto& col = t->cols[size_t(target[k])];
            att = &col.name;
            raw.clear();
            LOGOS_TRY(got, rd.read_raw(4, raw));
            if (got != 4) return bad_binary("unexpected EOF in COPY data");
            const int32_t size = BeReader(raw).i32();
            Value& out = row[size_t(target[k])];
            if (size == -1) {
                out = Value::null_of(col.type.id);
                continue;
            }
            if (size < 0) return bad_binary("invalid field size");
            raw.clear();
            LOGOS_TRY(got, rd.read_raw(size_t(size), raw));
            if (got != size_t(size)) return bad_binary("unexpected EOF in COPY data");
            // A fixed-size type's bytes: fewer is pq_getmsg*'s error, more
            // ReceiveFunctionCall's.
            const size_t fixed = binary_fixed_size(pg_type_oid(col.type));
            if (fixed && raw.size() < fixed) return sql_error("08P01", "insufficient data left in message");
            if (fixed && raw.size() > fixed) return sql_error("22P03", "incorrect binary data format");
            LOGOS_TRY(Value v, from_binary(pg_type_oid(col.type), raw, keeps[k]));
            if (v.type != col.type.id || col.type.mod >= 0) {
                LOGOS_TRY(v, cast(v, col.type, row_pool, true));
            }
            out = v;
        }
        att = nullptr;
        return true;
    };

    while (true) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        rd.lineno++;
        bool done = false, skip = false;
        if (binary) {
            COPY_TRY(more, binary_row());
            if (!more) break;
        }
        else {
            COPY_TRY(line_done, rd.read_line());
            done = line_done;
            if (done && rd.line.empty()) break;
            COPY_TRY(fields, rd.split(n));
            for (size_t k = 0; k < std::min(fields, n); k++) {
                if (rd.is_default(k) && !defaults[size_t(target[k])]) {
                    return placed(std::move(sql_error_detail("22P04", "unexpected default marker in COPY data",
                                                             std::format("Column \"{}\" has no default value.", p.copy_names[k]))
                                                .error()));
                }
            }
            if (n > 0 && fields > n) return placed(std::move(sql_error("22P04", "extra data after last expected column").error()));
            row_pool.clear();
            bool nulled = false;   // ON_ERROR set_null set a column of the row
            for (size_t k = 0; k < n; k++) {
                const auto& col = t->cols[size_t(target[k])];
                if (k >= fields) {
                    return placed(std::move(sql_error("22P04", std::format("missing data for column \"{}\"", col.name)).error()));
                }
                std::optional<std::string_view> v = rd.field(k);
                if (csv) {
                    if (!v && force_notnull[k]) v = o.null_print;
                    else if (v && force_null[k] && *v == o.null_print) v = std::nullopt;
                }
                att = &col.name;
                attval = v;
                Value& out = row[size_t(target[k])];
                if (rd.is_default(k)) {
                    COPY_TRY(dv, eval_default(*defaults[size_t(target[k])], *t, size_t(target[k]), ctx));
                    out = dv;
                }
                else if (!v) {
                    out = Value::null_of(col.type.id);
                }
                else {
                    // varchar(n)'s and char(n)'s input function: an overlong value an
                    // error (parse_value's cut is an explicit cast's).
                    const bool sized = (col.type.id == TypeId::varchar || col.type.id == TypeId::bpchar) && col.type.mod >= 0;
                    auto parsed = parse_value(*v, sized ? unmodified(col.type) : col.type, row_pool);
                    if (parsed && sized) parsed = cast(*parsed, col.type, row_pool, true);
                    if (!parsed) {
                        if (o.on_error == CopyOnError::stop) return placed(std::move(parsed.error()));
                        if (o.on_error == CopyOnError::set_null) {
                            // A row counted once, each column's NOTICE (Q-R21:
                            // counted a column).
                            out = Value::null_of(col.type.id);
                            if (!nulled) skipped++;
                            nulled = true;
                            if (o.log_verbosity == CopyVerbosity::verbose) {
                                p.notices.push_back(Notice{"NOTICE", "00000",
                                                           std::format("setting to null due to data type incompatibility at line {} for column \"{}\": \"{}\"",
                                                                       rd.lineno, col.name, copy_printout(*v)),
                                                           {}, std::format("COPY {}", rel)});
                            }
                        }
                        else {
                            skipped++;
                            if (o.log_verbosity == CopyVerbosity::verbose) {
                                p.notices.push_back(Notice{"NOTICE", "00000",
                                                           std::format("skipping row due to data type incompatibility at line {} for column \"{}\": \"{}\"",
                                                                       rd.lineno, col.name, copy_printout(*v)),
                                                           {}, std::format("COPY {}", rel)});
                            }
                            skip = true;
                            break;
                        }
                    }
                    else {
                        out = *parsed;
                    }
                }
                if (const auto& dc = domain_in[size_t(target[k])]; dc && !rd.is_default(k)) {
                    const Value one[1] = {out};
                    if (auto r = eval(*dc, RowRef(one), ctx); !r) return placed(std::move(r.error()));
                }
                att = nullptr;
                attval.reset();
            }
            att = nullptr;
            attval.reset();
        }
        if (skip) {
            if (o.reject_limit > 0 && skipped > o.reject_limit) {
                return placed(std::move(sql_error("22P02", std::format("skipped more than REJECT_LIMIT ({}) rows due to data type "
                                                                       "incompatibility", o.reject_limit)).error()));
            }
            continue;
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (copied[i]) continue;
            if (defaults[i]) {
                COPY_TRY(dv, eval_default(*defaults[i], *t, i, ctx));
                row[i] = dv;
            }
            else {
                row[i] = Value::null_of(t->cols[i].type.id);
            }
        }
        if (where) {
            COPY_TRY(keep, eval(*where, row, ctx));
            if (keep.null || !keep.b) continue;
        }
        uint64_t row_leaf = 0;
        if (br && pf) {   // P1c3: routed first, its leaf's BEFORE ROW
            auto lf = row_route(st, *t, row, ctx);
            if (!lf) return placed(std::move(lf.error()));
            if (lf->table) {
                row_leaf = lf->table->oid;
                auto go = pf->before_row(row_leaf, TrigInsert, nullptr, &row);
                if (!go) return placed(std::move(go.error()));
                if (!*go) continue;
            }
        }
        else if (br) {
            auto go = fire.before_row(nullptr, &row);
            if (!go) return placed(std::move(go.error()));
            if (!*go) continue;
        }
        if (t->part_spec) [[unlikely]] {
            ctx.route_out = &route;
            if (row_leaf && pf->keys_kept(row_leaf, row)) ctx.route_leaf = row_leaf;   // P1c3: routed already
        }
        auto c = check_row(*t, row, checks, ctx);
        if (t->part_spec) [[unlikely]] {
            ctx.route_out = nullptr;
            ctx.route_leaf = 0;
        }
        if (c && row_leaf && route.table && route.table->oid != row_leaf) {   // P1c3
            auto lt = st.catalog().table_of_rid(row_leaf);
            c = sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", lt ? lt->name : std::string()),
                                 failing_row(row));
        }
        if (!c) return placed(std::move(c.error()));
        LOGOS_TRY(uint32_t at, rows.append(row));
        (void)at;
        if (t->part_spec) tags.push_back(route.tag);
        linenos.push_back(rd.lineno);
        if (done) break;
    }
#undef COPY_TRY
    LOGOS_TRY_VOID(rd.drain());
    Returner ret;
    rd.line_valid = false;
    LOGOS_TRY_VOID(insert_rows(p, ctx, *t, rows, ret, [&](Error&& e, size_t i) {
        return with_context(std::move(e), std::format("COPY {}, line {}", rel, linenos[i]));
    }, nullptr, t->part_spec ? &tags : nullptr));
    if (pf) { LOGOS_TRY_VOID(pf->after_inserted(rows, tags)); }   // P1c3: the leaves' AFTER ROW
    LOGOS_TRY_VOID(fire.after_rows(nullptr, &rows));
    LOGOS_TRY_VOID(fire.statement('a'));
    if (skipped > 0 && o.log_verbosity != CopyVerbosity::silent) {
        const bool ignore = o.on_error == CopyOnError::ignore;
        std::string m = ignore ? std::format("{} {} skipped due to data type incompatibility", skipped,
                                             skipped == 1 ? "row was" : "rows were")
                               : std::format("in {} {}, columns were set to null due to data type incompatibility", skipped,
                                             skipped == 1 ? "row" : "rows");
        p.notices.push_back(Notice{"NOTICE", "00000", std::move(m), {}, {}});
    }
    return {};
}

// A data-changing statement's target that is no table (Q-R38: all were 42P01
// "does not exist"): a view's 55000 (no view is updatable here), a system
// catalog's 42501, another relation's 42809.
// G11: a materialized view written (CheckValidResultRel's).
Unexpected no_matview_change(const Table& t)
{
    return sql_error("42809", std::format("cannot change materialized view \"{}\"", t.name));
}

// A system catalog: a non-superuser's privileges have no INSERT, UPDATE,
// DELETE or TRUNCATE on it (pg_class_aclmask; H-R15: its message was the
// superuser's).
Unexpected catalog_write_denied(Engine& e, std::string_view name)
{
    if (e.st->catalog().has_roles() && !current_who(e).super) return sql_error("42501", std::format("permission denied for table {}", name));
    return sql_error("42501", std::format("permission denied: \"{}\" is a system catalog", name));
}

Unexpected no_dml_target(Engine& e, DmlRef s)
{
    const Storage& st = *e.st;
    const auto key = st.catalog().resolve(s.schema(), s.name());
    const char* verb = s.kind() == SK::insert ? "insert into" : s.kind() == SK::update ? "update" : s.kind() == SK::delete_ ? "delete from" : "truncate";
    if (!key.empty() && st.catalog().view(key)) {
        return sql_error_detail_hint("55000", std::format("cannot {} view \"{}\"", verb, s.name()), "Views are not automatically updatable here.", "");
    }
    if (!key.empty() && st.catalog().external(key)) return catalog_write_denied(e, s.name());
    if (!key.empty() && st.catalog().sequence(key) && s.kind() != SK::truncate) {
        return sql_error("42809", std::format("cannot change sequence \"{}\"", s.name()));
    }
    if (!key.empty()) return sql_error("42809", std::format("\"{}\" is not a table", s.name()));
    // The target's name placed (parserOpenTable's); TRUNCATE's is not.
    if (s.kind() != SK::truncate && s.name_pos()) {
        return sql_error_at("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schema(), s.name())), uint32_t(s.name_pos()));
    }
    return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schema(), s.name())));
}

// F5: a trigger function called as another (plpgsql_compile's, its CONTEXT).
Unexpected not_as_trigger(const Function& f)
{
    auto e = sql_error("0A000", "trigger functions can only be called as triggers");
    if (f.language != "plpgsql") return e;
    return Unexpected(with_context(std::move(e.error()), std::format("compilation of PL/pgSQL function \"{}\" near line 1", f.name)));
}

// F5: a view as the target of a DML statement through its INSTEAD OF row
// triggers of `event`; none for no view or no such trigger.
Expected<std::shared_ptr<Table>> instead_target(Storage& st, std::string_view key, int event)
{
    if (key.empty()) return std::shared_ptr<Table>();
    LOGOS_TRY(auto v, view_table(st, key));
    if (!v) return v;
    for (const auto& tr: v->triggers) {
        if (tr.timing == 'i' && (tr.events & event)) return v;
    }
    return std::shared_ptr<Table>();
}

// M4 B4d: a statement a maker made (a writer's input) written by a deep writer: a document
// of its own, its borrowed operands copied. B6b: L2 holds every statement a maker makes (a
// statement without its item is not read): one it does not is a programming error.
StmtP written(DraftP s)
{
    auto w = L2Writer::deep(L2Writer::fresh(1024));
    if (!w.document()) std::terminate();   // out of memory
    auto m = w.dml(*s);
    if (!m) std::terminate();   // (see above)
    auto r = std::make_shared<Stmt>();
    r->kind = s->kind;
    r->pos = s->pos;
    r->text = std::move(s->text);
    r->item = StmtH{m->idl_map().borrow(), w.document()};
    return r;
}

Expected<void> run_insert(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const DmlRef s(*p.stmt);
    if (!s.with().empty()) { LOGOS_TRY_VOID(prepare_ctes(p, ctes_of(s.with()), s.with_recursive(), p.stmt->item.doc)); }   // G6
    const auto key = st.catalog().resolve(s.schema(), s.name());
    auto t = st.catalog().table(key);
    bool instead = false;   // F5: a view's, its INSTEAD OF triggers' rows
    std::shared_ptr<TargetView> tv;   // P1a: an automatically updatable view's, its table's rows
    if (!t) {
        LOGOS_TRY(t, instead_target(st, key, TrigInsert));
        if (!t) {
            LOGOS_TRY(tv, target_view_of(st, key, 'i'));
            if (!tv) return no_dml_target(*p.engine, s);
            t = std::const_pointer_cast<Table>(tv->table);
            instead = tv->instead;
        }
        else {
            instead = true;
        }
        if (s.on_conflict() && instead) return sql_error("0A000", "INSERT ... ON CONFLICT into a view is not supported");
    }
    // P1a: the columns named are the view's.
    const Table& shape = tv ? *tv->shape : *t;
    // P1a: ON CONFLICT's column names the table's (its arbiters', DO UPDATE SET's).
    std::shared_ptr<Stmt> conflict_stmt;
    std::vector<int> conflict_set_cols;   // the view's columns SET
    if (tv && s.on_conflict()) {
        auto oc = conflict_value(s.on_conflict());   // rewritten: a writer's input
        if (oc->index_where || std::ranges::any_of(oc->exprs, [](const auto& e) { return bool(e); })) {
            return sql_error("0A000", "ON CONFLICT with index expressions or a predicate on a view is not supported");
        }
        for (auto& c: oc->cols) {
            const int i = shape.find(c);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" does not exist", c));
            if (tv->base[size_t(i)] < 0) return sql_error("42P10", "there is no unique or exclusion constraint matching the ON CONFLICT specification");
            c = t->cols[size_t(tv->base[size_t(i)])].name;
        }
        for (auto& [n, e]: oc->sets) {
            const int i = shape.find(n);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", n, shape.name));
            LOGOS_TRY(auto m, tv->written({i}));
            conflict_set_cols.push_back(i);
            n = t->cols[size_t(m[0])].name;
        }
        auto d = dml_value(s);
        d->on_conflict = std::move(oc);
        if (d->alias.empty()) d->alias = shape.name;
        conflict_stmt = written(std::move(d));
    }
    const DmlRef cs = conflict_stmt ? DmlRef(*conflict_stmt) : s;   // ON CONFLICT's
    if (t->matview()) return no_matview_change(*t);   // G11
    std::vector<int> target;
    // H-R3: a column's fields assigned by several items (checkInsertTargets:
    // partial assignments of one column, not a whole one): an item's base the
    // column's item before it (-1: none).
    std::vector<int> partial_of;
    auto has_fields = [&](size_t k) {   // H-R3: c.f; H-R8: a[i] too (an item of a column given again)
        return (k < s.col_fields().size() && !s.col_fields()[k].empty()) || (k < s.col_subs().size() && !s.col_subs()[k].empty());
    };
    auto col_at = [&](size_t k) { return k < s.col_pos().size() ? uint32_t(s.col_pos()[k]) : 0u; };
    if (s.cols().empty()) {
        for (size_t i = 0; i < shape.cols.size(); i++) target.push_back(int(i));
    }
    else {
        for (size_t k = 0; k < s.cols().size(); k++) {
            const auto& c = s.cols()[k];
            const int i = shape.find(c);
            if (i < 0) {
                return sql_error_at("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c, shape.name), col_at(k));
            }
            partial_of.push_back(-1);
            if (auto prev = std::find(target.rbegin(), target.rend(), i); prev != target.rend()) {
                const size_t f = size_t(target.rend() - prev - 1);
                if (!has_fields(k) || !has_fields(f)) {
                    return sql_error_at("42701", std::format("column \"{}\" specified more than once", c), col_at(k));
                }
                partial_of.back() = int(f);
            }
            target.push_back(i);
        }
    }

    TextPool& pool = p.plan_pool;
    Binder b(st, pool, p.param_types);
    b.collect_relations = p.uses;
    b.own_text = true;
    if (p.ctes) b.outer_ctes(*p.ctes, p.ctes_visible);
    b.note_target(s.name(), s.alias(), key);
    b.target_view = tv;
    // H-R3: a field's assignment, its errors at the target's item.
    auto assign_fields = [&](size_t k, const Column& col, SExpr base, SExpr v) -> Expected<SExpr> {
        auto r = b.bind_field_assignment(col.type, std::move(base), s.col_fields()[k], 0, std::move(v), col.name);
        if (!r && col_at(k)) return Unexpected(with_position(std::move(r.error()), col_at(k)));
        return r;
    };
    const QueryRef q = s.query();
    Returner ret;
    if (p.merge) b.read_before = &p.merge->target;
    // H-R1: a MERGE's INSERT: the query's last columns its source's, for RETURNING.
    const size_t pass = s.merge_pass();
    PlanP plan;
    if (pass) {
        LOGOS_TRY(plan, compile(b.bind_query(q)));
        Binder::ExtraRel x;
        x.alias = s.merge_pass_qual();
        x.schema = s.merge_pass_schema();
        for (size_t i = plan->types.size() - pass; i < plan->types.size(); i++) {
            x.cols.push_back(plan->names[i]);
            x.types.push_back(plan->types[i]);
        }
        b.returning_extra = std::move(x);
    }
    b.target_read = std::make_shared<std::vector<uint8_t>>(shape.cols.size(), uint8_t(0));   // G7b2: RETURNING's
    std::set<std::string> conflict_written;
    if (s.on_conflict()) { LOGOS_TRY_VOID(add_written(st, rel_key(t->schema, t->name), 'u', conflict_written)); }
    {
        // (ON CONFLICT's rows are written one after another, each with its RETURNING.)
        const auto outer = b.read_before;
        if (s.on_conflict()) b.read_before = &conflict_written;
        auto bound = ret.init(p, b, *t, s);
        b.read_before = outer;
        LOGOS_TRY_VOID(std::move(bound));
    }
    auto target_read = std::exchange(b.target_read, nullptr);
    LOGOS_TRY(auto checks, compile(b.bind_checks(*t)));
    if (tv) { LOGOS_TRY_VOID(view_checks(b, *tv, checks)); }
    // G16: the new rows pass the INSERT policies, and the SELECT ones when RETURNING reads them.
    LOGOS_TRY_VOID(add_checks(checks, b.rls_checks(*t, 'a', !s.returning().empty()
                                       || (s.on_conflict() && (s.on_conflict().update() || !s.on_conflict().cols().empty() || !s.on_conflict().constraint().empty())))));

    // The rows: a VALUES list is bound against the columns' types, a query
    // is converted by assignment.
    std::vector<std::vector<BExprP>> value_rows;
    const bool plain_values = q.is_values() && q.order().empty() && !q.limit() && !q.offset() && q.with().empty();
    // Without a column list: the first N columns, N the rows' width
    // (PostgreSQL's; more than the table has is an error below).
    if (s.cols().empty()) {
        size_t width = target.size();
        if (plain_values && !q.values().empty()) {
            width = q.values()[0].size();
        }
        else if (!plain_values) {
            if (!plan) { LOGOS_TRY(plan, compile(b.bind_query(q))); }
            width = plan->types.size() - pass;
        }
        if (width < target.size()) target.resize(width);
    }
    // P1a: the view's columns given, their table's (PostgreSQL's 0A000 for one of none).
    const std::vector<int> view_target = target;
    if (tv) {
        LOGOS_TRY(target, tv->written(target));
        // Two view columns of one table column (rewriteTargetList's).
        for (size_t i = 0; i < target.size(); i++) {
            for (size_t j = 0; j < i; j++) {
                if (target[i] == target[j] && view_target[i] != view_target[j]) {
                    return sql_error("42601", std::format("multiple assignments to same column \"{}\"", t->cols[size_t(target[i])].name));
                }
            }
        }
    }
    if (plain_values) {
        for (const Exprs row: q.values()) {
            if (row.size() != q.values()[0].size()) {
                return sql_error("42601", "VALUES lists must all be the same length");
            }
            if (row.size() > target.size()) {   // at the first one more (transformInsertRow's)
                return sql_error_at("42601", "INSERT has more expressions than target columns", uint32_t(row[target.size()].pos()));
            }
            if (row.size() < target.size()) {
                return sql_error_at("42601", "INSERT has more target columns than expressions", col_at(row.size()));
            }
            std::vector<SExpr> r;
            for (size_t i = 0; i < row.size(); i++) {
                const auto& col = t->cols[size_t(target[i])];
                if (row[i].kind() == EK::default_) {
                    LOGOS_TRY(auto e, column_default(b, col));
                    r.push_back(e);
                    continue;
                }
                if ((col.identity == 'a' && !s.overriding()) || col.generated) return insert_into_always(col);
                if (col.identity && s.overriding() == 'u') {
                    // OVERRIDING USER VALUE: the sequence's (the value bound, not used).
                    LOGOS_TRY(auto e, column_default(b, col));
                    r.push_back(e);
                    continue;
                }
                LOGOS_TRY(auto e, b.bind_scalar(row[i]));
                if (i < s.col_subs().size() && !s.col_subs()[i].empty()) {   // G12: t(a[i])
                    LOGOS_TRY(e, b.bind_array_assignment(col.type, e, s.col_subs()[i], col.name,
                                                         partial_of[i] >= 0 ? r[size_t(partial_of[i])] : nullptr));
                }
                else if (has_fields(i)) {   // H-R3: t(c.f)
                    LOGOS_TRY(e, assign_fields(i, col, partial_of[i] >= 0 ? r[size_t(partial_of[i])] : nullptr, e));
                }
                else {
                    LOGOS_TRY(e, b.coerce_assign(e, col.type, col.name));
                    if (row[i].kind() == EK::literal && row[i].lit() == Lit::string && col.domain_elem) {
                        // H-R3: an array of a domain's literal: array_in's domain_in at the parse.
                        LOGOS_TRY_VOID(b.literal_domain_check(e, col.domain_elem, true, row[i].pos()));
                    }
                }
                r.push_back(e);
            }
            LOGOS_TRY(auto xs, compile(std::move(r)));
            value_rows.push_back(std::move(xs));
        }
    }
    else {
        if (!plan) {
            LOGOS_TRY(plan, compile(b.bind_query(q)));
        }
        if (plan->types.size() - pass > target.size()) {
            return sql_error("42601", "INSERT has more expressions than target columns");
        }
        // SQ3: a query's rows into an ALWAYS identity column; OVERRIDING
        // USER VALUE's columns their sequences' (below, as not given).
        for (size_t i = 0; i < std::min(target.size(), plan->types.size() - pass); i++) {
            const auto& col = t->cols[size_t(target[i])];
            if ((col.identity == 'a' && !s.overriding()) || col.generated) return insert_into_always(col);
        }
        if (plan->types.size() - pass < target.size()) {
            return sql_error("42601", "INSERT has more target columns than expressions");
        }
        auto pr = std::make_shared<Plan>();
        pr->kind = PK::project;
        pr->in = plan;
        std::vector<SExpr> exprs;
        for (size_t i = 0; i < target.size(); i++) {
            const SExpr c = b.row_slot(int(i), plan->types[i]);
            const auto& col = t->cols[size_t(target[i])];
            SExpr e;
            if (i < s.col_subs().size() && !s.col_subs()[i].empty()) {   // G12: t(a[i])
                LOGOS_TRY(e, b.bind_array_assignment(col.type, c, s.col_subs()[i], col.name,
                                                     partial_of[i] >= 0 ? exprs[size_t(partial_of[i])] : nullptr));
            }
            else if (has_fields(i)) {   // H-R3: t(c.f)
                LOGOS_TRY(e, assign_fields(i, col, partial_of[i] >= 0 ? exprs[size_t(partial_of[i])] : nullptr, c));
            }
            else {
                LOGOS_TRY(e, b.coerce_assign(c, col.type, col.name));
            }
            exprs.push_back(e);
            pr->types.push_back(col.type);
            pr->names.push_back(col.name);
        }
        for (size_t j = plan->types.size() - pass; j < plan->types.size(); j++) {
            exprs.push_back(b.row_slot(int(j), plan->types[j]));
            pr->types.push_back(plan->types[j]);
            pr->names.push_back(plan->names[j]);
        }
        LOGOS_TRY(pr->exprs, compile(std::move(exprs)));
        plan = pr;
    }

    // Defaults of the columns not given; OVERRIDING USER VALUE's identity
    // columns of a query's rows (SQ3: the given value dropped).
    std::vector<BExprP> defaults(t->cols.size());
    std::vector<uint8_t> overridden(t->cols.size());
    for (size_t i = 0; i < t->cols.size(); i++) {
        const auto& col = t->cols[i];
        if (!plain_values && s.overriding() == 'u' && col.identity) overridden[i] = 1;
        if (!overridden[i] && std::find(target.begin(), target.end(), int(i)) != target.end()) continue;
        LOGOS_TRY(auto d, target_default(b, col));   // P1c1: a partition's
        if (d) {
            LOGOS_TRY(auto e, b.bind_scalar(*d));
            LOGOS_TRY(e, b.coerce_assign(e, col.type, col.name));
            LOGOS_TRY(defaults[i], compile(std::move(e)));
        }
    }
    // DO UPDATE's SET and WHERE. The rows are written one after another: what
    // they read of the table is of before the first. H-R5: the columns they
    // read (the target's and excluded's) need SELECT, as PostgreSQL's.
    std::vector<std::pair<int, BExprP>> conflict_sets;
    BExprP conflict_where;
    if (s.on_conflict()) { LOGOS_TRY_VOID(conflict_target_binds(b, *t, shape.name, cs.on_conflict())); }   // S15
    if (s.on_conflict() && s.on_conflict().update()) {
        const auto outer = std::exchange(b.read_before, &conflict_written);
        b.target_read = target_read;
        auto bound = bind_conflict_update(b, *t, cs, conflict_sets, conflict_where);
        b.target_read = nullptr;
        b.read_before = outer;
        LOGOS_TRY_VOID(std::move(bound));
    }
    if (p.describing && !p.uses) return described(p, b, ctx);
    if (st.catalog().has_roles() || p.uses) {
        // G7b2: INSERT of the columns given (ON CONFLICT DO UPDATE: UPDATE of
        // its SET's; RETURNING: SELECT of its columns), the source's.
        PermNeed n;
        n.rid = tv ? tv->shape->oid : t->oid;
        n.what = instead || tv ? "view" : "table";
        n.name = shape.name;
        n.table = tv ? tv->shape : t;
        n.privs = priv::insert;
        if (tv) {
            for (int i: view_target) n.inserted.push_back(attnum_of(shape, size_t(i)));
        }
        else {
            for (int i: target) n.inserted.push_back(attnum_of(*t, size_t(i)));
        }
        if (s.on_conflict() && s.on_conflict().update()) {
            n.privs |= priv::update;
            if (tv) {
                for (int i: conflict_set_cols) n.updated.push_back(attnum_of(shape, size_t(i)));
            }
            else {
                for (const auto& [c, e]: s.on_conflict().sets()) {
                    if (const int i = t->find(c); i >= 0) n.updated.push_back(attnum_of(*t, size_t(i)));
                }
            }
        }
        if (std::ranges::any_of(*target_read, [](uint8_t x) { return x != 0; })) {
            n.privs |= priv::select;
            n.read = target_read;
        }
        if (tv) {
            LOGOS_TRY(auto reads, b.target_view_reads());
            LOGOS_TRY_VOID(view_perm_needs(st, *tv, std::move(n), std::move(reads), b.perms));
        }
        else b.perms.insert(b.perms.begin(), std::move(n));   // (the target's first, as PostgreSQL's)
        if (p.uses) {
            p.uses->append_range(b.perms);
            return {};
        }
        LOGOS_TRY_VOID(check_perms(*p.engine, b.perms));
    }
    LOGOS_TRY_VOID(settle_params(p));
    LOGOS_TRY(p.snapshots, compiled_snapshots(b));   // H-R1
    LOGOS_TRY(auto rows_scope, run_cte_stmts(p, ctx));
    (void)rows_scope;

    // F5: the table's triggers. ON CONFLICT's statement fires INSERT's
    // statement triggers (and DO UPDATE's UPDATE's); its rows' triggers
    // fire in insert_on_conflict.
    const auto own_fire = std::make_shared<TriggerFire>(p, ctx, *t, TrigInsert);
    TriggerFire& fire = *own_fire;
    std::optional<TriggerFire> fire_upd;
    if (s.on_conflict() && s.on_conflict().update()) {
        std::vector<int> all_cols(t->cols.size());
        for (size_t i = 0; i < all_cols.size(); i++) all_cols[i] = int(i);
        fire_upd.emplace(p, ctx, *t, TrigUpdate, std::move(all_cols));
    }
    if (!p.merge) { LOGOS_TRY_VOID(fire.statement('b')); }
    if (fire_upd) {
        LOGOS_TRY_VOID(fire_upd->statement('b'));
    }
    // P1c3: a partitioned table's rows: their leaves' row triggers.
    std::shared_ptr<PartFire> pf;
    if (t->part_spec && !instead) {
        std::vector<int> all_cols;
        if (fire_upd) all_cols = fire_upd->set_cols;
        pf = std::make_shared<PartFire>(p, ctx, *t, std::move(all_cols));
        LOGOS_TRY_VOID(pf->init(fire_upd ? uint8_t(TrigInsert | TrigUpdate) : uint8_t(TrigInsert)));
        if (pf->leaves.empty()) pf.reset();
    }
    const bool br = ((fire.any('b', true) || (pf && pf->any('b', TrigInsert))) && !s.on_conflict()) || instead;
    uint64_t row_leaf = 0;   // P1c3: the row's leaf its BEFORE triggers ran in

    // The new rows, then the checks, then the writes.
    std::optional<Error> failed;
    Rows rows(types_of(*t));
    Row row(t->cols.size());
    std::vector<SqlType> pass_types;
    if (pass) pass_types.assign(plan->types.end() - long(pass), plan->types.end());
    Rows extras(pass_types);   // H-R1: each kept row's source columns (a MERGE's INSERT)
    PartRoute route;              // P1e: a partitioned target's row's leaf (check_row's)
    std::vector<uint32_t> tags;   // the kept rows' (insert_rows')
    auto keep_row = [&](RowRef given) -> Expected<void> {
        LOGOS_TRY(uint32_t n, rows.append(row));
        (void)n;
        if (pass) {
            LOGOS_TRY(uint32_t m, extras.append(given.subspan(target.size(), pass)));
            (void)m;
        }
        return {};
    };
    // S6a: a default's error, placed after make_row returns it (its loop as before).
    int default_failed = -1;
    auto placed_default = [&](Error&& e) -> Unexpected {
        if (default_failed < 0) return Unexpected(std::move(e));
        return Unexpected(default_error(std::move(e), *t, t->cols[size_t(default_failed)], ctx));
    };
    auto make_row = [&](RowRef given) -> Expected<bool> {
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (defaults[i]) {
                auto v = eval(*defaults[i], RowRef{}, ctx);
                if (!v) [[unlikely]] {
                    default_failed = int(i);
                    return Unexpected(std::move(v.error()));
                }
                row[i] = std::move(*v);
            }
            else {
                row[i] = Value::null_of(t->cols[i].type.id);
            }
        }
        for (size_t i = 0; i < target.size(); i++) {
            if (!overridden[size_t(target[i])]) row[size_t(target[i])] = given[i];
        }
        if (instead) {
            // F5: the view's INSTEAD OF triggers write it; the row they return the statement's.
            LOGOS_TRY(bool keep, fire.before_row(nullptr, &row, 'i'));
            if (keep) {
                if (tv) { LOGOS_TRY_VOID(view_check_row(row, checks, ctx)); }   // P1a: a view's above it
                LOGOS_TRY_VOID(keep_row(given));
            }
            return true;
        }
        // F5: BEFORE ROW triggers, before the row's constraints (ExecBRInsertTriggers).
        // P1c3: a partitioned table's: the row's leaf's (routed first: ExecFindPartition).
        if (br) {
            if (pf) [[unlikely]] {
                row_leaf = 0;
                LOGOS_TRY(auto lf, row_route(st, *t, row, ctx));
                if (lf.table) {
                    row_leaf = lf.table->oid;
                    LOGOS_TRY(bool keep, pf->before_row(row_leaf, TrigInsert, nullptr, &row));
                    if (!keep) return true;
                }
            }
            else {
                LOGOS_TRY(bool keep, fire.before_row(nullptr, &row));
                if (!keep) return true;
            }
        }
        // A row's CHECK or NOT NULL failing: the rows before it go on to their
        // keys first, PostgreSQL's row at a time (Q-R38: this error came
        // before an earlier row's 23505). (ON CONFLICT's: insert_on_conflict's.)
        if (s.on_conflict()) {
            LOGOS_TRY_VOID(keep_row(given));
            return true;
        }
        if (t->part_spec) [[unlikely]] ctx.route_out = &route;
        if (pf && row_leaf && pf->keys_kept(row_leaf, row)) [[unlikely]] ctx.route_leaf = row_leaf;   // P1c3: routed already
        auto c = check_row(*t, row, checks, ctx);
        if (t->part_spec) [[unlikely]] ctx.route_out = nullptr;
        if (row_leaf) [[unlikely]] {
            ctx.route_leaf = 0;
            if (c && route.table && route.table->oid != row_leaf) {
                // P1c3: a leaf's own BEFORE trigger moved it (ExecInsert's ExecPartitionCheck).
                auto lt = st.catalog().table_of_rid(row_leaf);
                c = sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", lt ? lt->name : std::string()),
                                     failing_row(row));
            }
        }
        if (!c) {
            failed = std::move(c.error());
            return false;
        }
        LOGOS_TRY_VOID(keep_row(given));
        if (t->part_spec) tags.push_back(route.tag);
        return true;
    };
    if (plain_values) {
        Row given;
        for (size_t ri = 0; ri < value_rows.size(); ri++) {
            const auto& r = value_rows[ri];
            given.clear();
            for (size_t j = 0; j < r.size(); j++) {
                auto v = eval(*r[j], RowRef{}, ctx);
                if (!v) [[unlikely]] {
                    // S6a: a DEFAULT item's error, its column's default's.
                    if (ri < q.values().size() && j < q.values()[ri].size() && j < target.size() && q.values()[ri][j].kind() == EK::default_) {
                        return Unexpected(default_error(std::move(v.error()), *t, t->cols[size_t(target[j])], ctx));
                    }
                    return Unexpected(std::move(v.error()));
                }
                given.push_back(std::move(*v));
            }
            auto ok = make_row(given);
            if (!ok) [[unlikely]] return placed_default(std::move(ok.error()));
            if (!*ok) break;
        }
    }
    else if (br) {
        // The query's rows first: a trigger's statements run outside its scan.
        Rows given(plan->types);
        LOGOS_TRY(bool ok, run(*plan, ctx, [&](RowRef r) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, given.append(r));
            (void)n;
            return true;
        }));
        (void)ok;
        Row g(plan->types.size());
        for (size_t i = 0; i < given.size(); i++) {
            given.decode(i, g);
            auto mr = make_row(g);
            if (!mr) [[unlikely]] return placed_default(std::move(mr.error()));
            const bool more = *mr;
            if (!more) break;
        }
    }
    else {
        auto rr = run(*plan, ctx, make_row);
        if (!rr) [[unlikely]] return placed_default(std::move(rr.error()));
        const bool ok = *rr;
        (void)ok;
    }
    if (instead) {
        Row r(t->cols.size());
        for (size_t i = 0; i < rows.size(); i++) {
            rows.decode(i, r);
            LOGOS_TRY_VOID(ret.add(p, r, ctx));
        }
        p.changes = int64_t(rows.size());
        return fire.statement('a');
    }
    if (s.on_conflict()) {
        RowChecks view_conflict;   // P1a: PostgreSQL 19's WCO_VIEW_CONFLICT_CHECK, the innermost first
        if (tv && s.on_conflict().update()) {
            LOGOS_TRY(auto qs, b.target_view_quals());
            for (size_t l = qs.size(); l-- > 0;) {
                if (!qs[l]) continue;
                LOGOS_TRY(auto e, compile(qs[l]));
                view_conflict.emplace_back("\x07" + tv->levels[l].view->name, std::move(e));
            }
        }
        LOGOS_TRY_VOID(insert_on_conflict(p, ctx, b, *t, rows, ret, checks, fire, fire_upd ? &*fire_upd : nullptr, cs, view_conflict, pf ? &*pf : nullptr, conflict_sets, conflict_where));
        if (failed) return std::unexpected(std::move(*failed));
        if (fire_upd) {
            LOGOS_TRY_VOID(fire_upd->statement('a'));
        }
        return fire.statement('a');
    }

    if (pass) ret.extra = &extras;
    LOGOS_TRY_VOID(insert_rows(p, ctx, *t, rows, ret, {}, failed ? &*failed : nullptr, t->part_spec ? &tags : nullptr, !p.merge));
    p.changes = int64_t(rows.size());
    if (p.merge) {
        const auto news = std::make_shared<Rows>(std::move(rows));
        if (!t->fkeys.empty()) p.merge->keys.push_back([&st, &ctx, t, news] { return fk_check_children(st, *t, *news, nullptr, ctx); });
        p.merge->rows.push_back([own_fire, pf, t, news, tags = std::move(tags)]() -> Expected<void> {
            if (pf) { LOGOS_TRY_VOID(pf->after_inserted(*news, tags)); }
            return own_fire->after_rows(nullptr, &*news);
        });
        return {};
    }
    if (pf) { LOGOS_TRY_VOID(pf->after_inserted(rows, tags)); }   // P1c3: the leaves' AFTER ROW
    LOGOS_TRY_VOID(fire.after_rows(nullptr, &rows));
    return fire.statement('a');
}

// F5: an UPDATE or DELETE of a view by its INSTEAD OF triggers: the view's
// rows WHERE hits, each given to them; the rows they return the statement's.
Expected<void> instead_update_delete(Prepared& p, Ctx& ctx, Binder& b, const Table& t, const BExprP& where,
                                     const std::vector<std::pair<int, BExprP>>& sets, Returner& ret, TriggerFire& fire,
                                     const RowChecks& checks)
{
    const DmlRef s(*p.stmt);
    const View* v = p.engine->st->catalog().view(rel_key(t.schema, t.name));
    LOGOS_TRY(auto plan, compile(b.bind_query(*v->query)));
    Rows all(types_of(t));
    LOGOS_TRY(bool ok, run(*plan, ctx, [&](RowRef r) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, all.append(r));
        (void)n;
        return true;
    }));
    (void)ok;
    Rows done(types_of(t));
    Row r(t.cols.size()), nr(t.cols.size());
    for (size_t i = 0; i < all.size(); i++) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        all.decode(i, r);
        if (where) {
            LOGOS_TRY(bool hit, eval_pred(*where, r, ctx));
            if (!hit) continue;
        }
        if (s.kind() == SK::delete_) {
            LOGOS_TRY(bool go, fire.before_row(&r, nullptr, 'i'));
            if (!go) continue;
            LOGOS_TRY(uint32_t n, done.append(r));
            (void)n;
            continue;
        }
        nr = r;
        for (const auto& [c, e]: sets) {
            LOGOS_TRY(nr[size_t(c)], eval(*e, r, ctx));
        }
        LOGOS_TRY(bool go, fire.before_row(&r, &nr, 'i'));
        if (!go) continue;
        LOGOS_TRY_VOID(view_check_row(nr, checks, ctx));   // P1a: a view's above it
        LOGOS_TRY(uint32_t n, done.append(nr));
        (void)n;
    }
    for (size_t i = 0; i < done.size(); i++) {
        done.decode(i, r);
        LOGOS_TRY_VOID(ret.add(p, r, ctx));
    }
    p.changes = int64_t(done.size());
    return fire.statement('a');
}

// F5: the rows a statement writes as it read them: a BEFORE ROW trigger's
// statements changed or removed one (PostgreSQL's TM_SelfModified by a
// later command): 27000.
Expected<void> rows_unchanged(Storage& st, const Table& t, const std::vector<int64_t>& ids, const Rows& olds, bool del)
{
    LOGOS_TRY(auto now, st.read(t, ids));
    bool same = now.second.size() == ids.size();
    if (same) {
        std::unordered_map<int64_t, size_t> at;
        for (size_t i = 0; i < now.second.size(); i++) at.emplace(now.second[i], i);
        for (size_t i = 0; i < ids.size() && same; i++) {
            auto it = at.find(ids[i]);
            if (it == at.end()) {
                same = false;
                break;
            }
            for (size_t c = 0; c < t.cols.size() && same; c++) {
                const Value a = olds.cell(i, c), b = now.first.cell(it->second, c);
                same = a.null == b.null && (a.null || compare(a, b) == 0);
            }
        }
    }
    if (same) return {};
    // ExecUpdate's or ExecDelete's words; a row changed before its own
    // triggers fired, GetTupleForTrigger's ("updated", a DELETE's too).
    return sql_error_detail_hint("27000", std::format("tuple to be {} was already modified by an operation triggered by the current command",
                                                      del ? "deleted" : "updated"),
                                 "", "Consider using an AFTER trigger instead of a BEFORE trigger to propagate changes to other rows.");
}

ExprH column_ref(std::string qual, std::string name, Pos pos)
{
    ast::Expr c;
    c.kind = EK::column;
    c.qual = std::move(qual);
    c.text = std::move(name);
    c.pos = pos;
    return make_node(std::move(c));
}

struct FromJoin {
    std::vector<int> key;           // the target's columns that tell its rows apart
    std::vector<int> slots;         // F's columns read: their places in the statement's row
    int width{};                    // that row's
    PlanP join;                     // J
    QueryH join_query;              // J's query (B6e2: a made one, written)
    // J's rows, the first of each key: the key, F's columns read (their
    // strings owned here, not by the run's batches); by the key's hash.
    Rows found;
    RowIndex index;
    static constexpr int64_t NONE = -1;

    Expected<void> run(Ctx& ctx)
    {
        found = Rows(join->types);
        LOGOS_TRY(bool done, sql::run(*join, ctx, [&](RowRef row) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            const auto k = row.first(key.size());
            if (find(k) == NONE) {
                LOGOS_TRY(uint32_t n, found.append(row));
                index.insert(hash_values(k), n);
            }
            return true;
        }));
        (void)done;
        return {};
    }

    int64_t find(RowRef k) const
    {
        int64_t r = NONE;
        index.each(hash_values(k), [&](uint32_t i) {
            if (!found.same_as(i, 0, k)) return true;
            r = i;
            return false;
        });
        return r;
    }

    // The target's row r's J row; NONE: none.
    int64_t match(RowRef r) const
    {
        Row k(key.size());
        for (size_t j = 0; j < key.size(); j++) k[j] = r[size_t(key[j])];
        return find(k);
    }

    // r with the values of F's columns of its J row m.
    void extend(RowRef r, int64_t m, Row& out) const
    {
        out.resize(size_t(width));
        std::copy(r.begin(), r.end(), out.begin());
        for (size_t i = 0; i < slots.size(); i++) out[size_t(slots[i])] = found.cell(size_t(m), key.size() + i);
    }
};

// The columns that tell a table's rows apart: the primary key's, else a
// unique key's of NOT NULL columns, else every column (rows of the same
// values: one). `unique`: a key of the first two kinds.
std::vector<int> row_identity(const Table& t, bool* unique = nullptr)
{
    for (const auto& u: t.uniques) {
        bool ok = !u.cols.empty();
        for (int c: u.cols) ok &= u.primary || t.cols[size_t(c)].not_null;
        if (ok) {
            if (unique) *unique = true;
            return u.cols;
        }
    }
    if (unique) *unique = false;
    std::vector<int> k;
    for (size_t i = 0; i < t.cols.size(); i++) k.push_back(int(i));
    return k;
}

// J bound: what `b` binds of the statement's own expressions reads F's columns from now on.
Expected<std::unique_ptr<FromJoin>> join_from(Binder& b, DmlRef s, const Table& t)
{
    auto target = std::make_shared<ast::TableRef>();
    target->kind = ast::TableRef::K::table;
    target->pos = s.name_pos();
    target->schema = s.schema();
    target->name = s.name();
    target->alias = s.alias();
    target->only = s.only();   // P1b
    auto q = std::make_shared<ast::Query>();
    q->pos = s.pos();
    ast::SelectItem star;
    star.star = true;
    q->items.push_back(std::move(star));
    q->from.push_back(std::move(target));
    for (const RangeRef r: s.from()) q->from.push_back(range_ast(r, nullptr));
    q->where = s.where();
    auto j = std::make_unique<FromJoin>();
    j->join_query = written_query(*q);   // B6e2: read as L2, kept with J's plan
    if (!j->join_query) return sql_error("XX000", "a made query is not held by L2");
    LOGOS_TRY_VOID(b.join_target(*j->join_query));
    j->key = row_identity(t);
    return j;
}

Expected<void> run_update_delete(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const DmlRef ps(*p.stmt);
    if (!ps.with().empty()) { LOGOS_TRY_VOID(prepare_ctes(p, ctes_of(ps.with()), ps.with_recursive(), p.stmt->item.doc)); }   // G6
    const auto key = st.catalog().resolve(ps.schema(), ps.name());
    auto t = st.catalog().table(key);
    Binder b(st, p.plan_pool, p.param_types);
    b.collect_relations = p.uses;
    b.own_text = true;
    if (p.ctes) b.outer_ctes(*p.ctes, p.ctes_visible);
    b.note_target(ps.name(), ps.alias(), key);
    if (p.merge) b.read_before = &p.merge->target;
    std::unique_ptr<FromJoin> fj;
    if (t && !ps.from().empty()) {
        LOGOS_TRY(fj, join_from(b, ps, *t));
    }
    const DmlRef& s = ps;
    // The table the statement's SET values and RETURNING are bound over.
    bool instead = false;   // F5: a view's, its INSTEAD OF triggers' rows
    std::shared_ptr<TargetView> tv;   // P1a: an automatically updatable view's, its table's rows
    if (!t && (s.kind() == SK::update || s.kind() == SK::delete_)) {
        LOGOS_TRY(t, instead_target(st, key, s.kind() == SK::update ? TrigUpdate : TrigDelete));
        instead = bool(t);
        if (!t) {
            LOGOS_TRY(tv, target_view_of(st, key, s.kind() == SK::update ? 'u' : 'd'));
            if (tv) {
                instead = tv->instead;
                if (!s.from().empty()) {
                    return sql_error("0A000", std::format("{} of a view with {} is not supported", s.kind() == SK::update ? "UPDATE" : "DELETE",
                                                          s.kind() == SK::update ? "FROM" : "USING"));
                }
                if (s.merge_action()) return sql_error("0A000", "MERGE into a view is not supported");
                t = std::const_pointer_cast<Table>(tv->table);
            }
        }
    }
    if (!t) return no_dml_target(*p.engine, s);
    b.target_view = tv;
    const Table& shape = tv ? *tv->shape : *t;   // P1a: the names the statement uses
    if (t->matview()) return no_matview_change(*t);   // G11
    if (instead && !s.from().empty()) {
        return sql_error("0A000", std::format("{} of a view by its INSTEAD OF triggers with {} is not supported",
                                              s.kind() == SK::update ? "UPDATE" : "DELETE", s.kind() == SK::update ? "FROM" : "USING"));
    }
    // G7b2: the target's columns read (SET's values, RETURNING; WHERE's below);
    // with FROM, the join's need of the target is among them.
    if (fj) std::erase_if(b.perms, [&](const PermNeed& n) { return n.rid == t->oid && n.kind == 'r' && !n.as; });
    b.target_read = std::make_shared<std::vector<uint8_t>>(shape.cols.size(), uint8_t(0));
    SExpr cond;   // the WHERE; `where` its compiled one, below
    // The columns WHERE reads, as the statement names them (P1a: a view's).
    auto where_marks = std::make_shared<std::vector<uint8_t>>(shape.cols.size(), uint8_t(0));
    if (fj) {
        cond = b.target_conditions();
        if (!s.merge_action()) *where_marks = b.target_where_read();   // (its join, by the key: run_merge's own)
    }
    else if (s.where()) {
        LOGOS_TRY(cond, b.bind_over_table(*s.where(), *t, s.alias(), where_marks));
        if (cond->get_type().id != TypeId::boolean) {
            return sql_error_at("42804", std::format("argument of WHERE must be type boolean, not type {}", type_name(cond->get_type())), leftmost_pos(*s.where()));
        }
    }
    if (tv) {
        // P1a: the rows of the view (its levels' WHEREs, the innermost first).
        LOGOS_TRY(auto qs, b.target_view_quals());
        for (const auto& q: qs) {
            if (q) cond = cond ? bool_and(q, cond) : q;
        }
    }
    if (s.only() && !tv && t->part_spec) {
        // P1b: ONLY a partitioned table: its own rows, none.
        cond = b.value_of(Value::of_bool(false), SqlType{TypeId::boolean});
    }
    std::vector<int> set_view_cols;   // P1a: the view's columns SET
    std::vector<std::pair<int, BExprP>> sets;
    // The values first, then their columns (PostgreSQL's transformUpdateTargetList).
    std::vector<SExpr> values(s.sets().size());
    for (size_t k = 0; k < s.sets().size(); k++) {
        const ExprH& e = s.sets()[k].expr();
        // (c[i] = v, c.f = v: its column first, transformAssignmentIndirection's.)
        if (e->kind() == EK::default_ || (e->kind() == EK::func && (e->op() == "\x01array_set" || e->op() == "\x01field_set"))) continue;
        LOGOS_TRY(values[k], b.bind_set(*e, *t, s.alias()));
    }
    for (size_t k = 0; k < s.sets().size(); k++) {
        const auto& [name, e] = s.sets()[k];
        int i = shape.find(name);
        if (i < 0) {
            auto msg = std::format("column \"{}\" of relation \"{}\" does not exist", name, shape.name);
            // PostgreSQL's hint for SET t.c = v (t the target's name or alias).
            const bool qualified = e->kind() == EK::func && e->op() == "\x01field_set" && name == (s.alias().empty() ? s.name() : s.alias());
            auto err = sql_error_detail_hint("42703", std::move(msg), "", qualified ? "SET target columns cannot be qualified with the relation name." : "");
            if (k < s.set_pos().size()) return Unexpected(with_position(std::move(err.error()), s.set_pos()[k]));
            return err;
        }
        if (tv) {
            // A view's column twice: its name (rewriteTargetListIU on the
            // view first); two of its columns of one base column: the base's.
            if (std::ranges::contains(set_view_cols, i)) {
                return sql_error("42601", std::format("multiple assignments to same column \"{}\"", shape.cols[size_t(i)].name));
            }
            set_view_cols.push_back(i);
            LOGOS_TRY(auto m, tv->written({i}));
            i = m[0];
        }
        for (const auto& x: sets) {
            if (x.first == i) return sql_error("42601", std::format("multiple assignments to same column \"{}\"", t->cols[size_t(i)].name));
        }
        if (e->kind() == EK::default_) {
            LOGOS_TRY(auto d, column_default(b, t->cols[size_t(i)]));
            LOGOS_TRY(auto be, compile(std::move(d)));
            sets.emplace_back(i, be);
            continue;
        }
        if (t->cols[size_t(i)].identity == 'a' || t->cols[size_t(i)].generated) return update_always(t->cols[size_t(i)]);
        if (!values[k]) { LOGOS_TRY(values[k], b.bind_set(*e, *t, s.alias())); }
        auto co = b.coerce_assign(values[k], t->cols[size_t(i)].type, name);
        // H-R1: at the value (a sub-SELECT's column's: SET (a, b) = (SELECT ...)).
        if (!co && e->pos() && e->kind() == EK::func && e->op() == "\x01multiassign") return Unexpected(with_position(std::move(co.error()), uint32_t(e->pos())));
        LOGOS_TRY(auto v, std::move(co));
        LOGOS_TRY(auto be, compile(std::move(v)));
        sets.emplace_back(i, be);
    }
    Returner ret;
    LOGOS_TRY_VOID(ret.init(p, b, *t, s));
    auto target_read = std::exchange(b.target_read, nullptr);
    if (fj) { LOGOS_TRY(fj->join, compile(b.target_join_rows(fj->key, fj->slots, fj->width))); }
    LOGOS_TRY(auto checks, compile(b.bind_checks(*t)));
    if (tv && s.kind() == SK::update) { LOGOS_TRY_VOID(view_checks(b, *tv, checks)); }
    // P1e: an UPDATE of a leaf partition: its constraint first (ExecUpdateAct's).
    if (s.kind() == SK::update && t && t->part_parent && !t->part_spec) checks.emplace_back("\x09u", nullptr);
    RowChecks merge_checks;   // G16
    if (!instead && t->rls) {
        // G16: the rows UPDATE or DELETE touches pass its policies' USING (and
        // the SELECT ones' when it reads the rows), before WHERE; UPDATE's new
        // rows its WITH CHECK (and the SELECT ones' USING).
        bool reads = !s.returning().empty() || std::ranges::any_of(*target_read, [](uint8_t x) { return x != 0; })
                  || std::ranges::any_of(*where_marks, [](uint8_t x) { return x != 0; });
        const char cmd = s.kind() == SK::update ? 'w' : 'd';
        if (ps.merge_action()) {
            // MERGE's matched rows: its UPDATE / DELETE policies' USING an
            // error, not a filter (WCO_RLS_MERGE_UPDATE_CHECK, ..._DELETE_CHECK).
            LOGOS_TRY_VOID(add_checks(merge_checks, b.rls_checks(*t, cmd, false, '\x05')));
        }
        else {
            LOGOS_TRY(auto pred, b.rls_filter(*t, reads ? std::string{cmd, 'r'} : std::string{cmd}, ""));
            if (pred) cond = cond ? bool_and(pred, cond) : pred;
        }
        if (s.kind() == SK::update) { LOGOS_TRY_VOID(add_checks(checks, b.rls_checks(*t, 'w', reads))); }
    }
    // The table's columns that say whether a row is hit: WHERE's, a view's levels', the policies' (a prefilter's, below).
    std::vector<uint8_t> where_used(t->cols.size(), 0);
    if (cond) {
        std::vector<int> slots;
        slots_of(*cond, slots);
        for (int i: slots) where_used[size_t(i)] = 1;
    }
    LOGOS_TRY(const BExprP where, compile(std::move(cond)));
    if (p.describing && !p.uses) return described(p, b, ctx);
    if (st.catalog().has_roles() || p.uses) {
        // G7b2: UPDATE of the columns set, DELETE; SELECT of the columns read.
        PermNeed n;
        n.rid = tv ? tv->shape->oid : t->oid;
        n.what = instead || tv ? "view" : "table";
        n.name = shape.name;
        n.table = tv ? tv->shape : t;
        n.privs = s.kind() == SK::update ? priv::update : priv::delete_;
        if (tv) {
            for (int i: set_view_cols) n.updated.push_back(attnum_of(shape, size_t(i)));
        }
        else {
            for (const auto& x: sets) n.updated.push_back(attnum_of(*t, size_t(x.first)));
        }
        for (size_t i = 0; i < target_read->size() && i < where_marks->size(); i++) (*target_read)[i] |= (*where_marks)[i];
        if (std::ranges::any_of(*target_read, [](uint8_t x) { return x != 0; })) {
            n.privs |= priv::select;
            n.read = target_read;
        }
        if (tv) {
            LOGOS_TRY(auto reads, b.target_view_reads());
            LOGOS_TRY_VOID(view_perm_needs(st, *tv, std::move(n), std::move(reads), b.perms));
        }
        else b.perms.insert(b.perms.begin(), std::move(n));   // (the target's first, as PostgreSQL's)
        if (p.uses) {
            p.uses->append_range(b.perms);
            return {};
        }
        LOGOS_TRY_VOID(check_perms(*p.engine, b.perms));
    }
    LOGOS_TRY_VOID(settle_params(p));
    LOGOS_TRY(p.snapshots, compiled_snapshots(b));   // H-R1
    LOGOS_TRY(auto rows_scope, run_cte_stmts(p, ctx));
    (void)rows_scope;

    // F5: the table's triggers.
    std::vector<int> set_cols;
    for (const auto& x: sets) set_cols.push_back(x.first);
    const auto own_fire = std::make_shared<TriggerFire>(p, ctx, *t, s.kind() == SK::update ? TrigUpdate : TrigDelete, std::move(set_cols));
    TriggerFire& fire = *own_fire;
    if (!p.merge) { LOGOS_TRY_VOID(fire.statement('b')); }
    // P1c3: a partitioned table's rows: their leaves' row triggers (a row an
    // UPDATE moves to another leaf: its DELETE's and INSERT's).
    std::shared_ptr<PartFire> pf;
    if (t->part_spec && !instead) {
        pf = std::make_shared<PartFire>(p, ctx, *t, fire.set_cols);
        LOGOS_TRY_VOID(pf->init(s.kind() == SK::update ? uint8_t(TrigUpdate | TrigInsert | TrigDelete) : uint8_t(TrigDelete)));
        if (pf->leaves.empty()) pf.reset();
    }
    const bool br = fire.any('b', true)
        || (pf && (pf->any('b', s.kind() == SK::update ? TrigUpdate : TrigDelete)
                   || (s.kind() == SK::update && (pf->any('b', TrigInsert) || pf->any('b', TrigDelete)))));
    std::vector<int64_t> gone;   // P1c3: rows a move's INSERT trigger skipped: removed
    Rows gone_rows(types_of(*t));
    if (instead) return instead_update_delete(p, ctx, b, *t, where, sets, ret, fire, checks);
    if (fj) { LOGOS_TRY_VOID(fj->run(ctx)); }

    // The table read first (the statement writes to it): the rows an index
    // finds by WHERE's equalities (C5), else the table whole; the rows hit,
    // their new values, and the rows kept when a key has no index (6.3).
    bool keep_whole = false;
    for (const auto& u: t->uniques) keep_whole |= !key_indexed(*t, u) && s.kind() == SK::update;
    IndexRead by_index;
    std::shared_ptr<const PartRead> by_part;
    if (where && !keep_whole) {
        auto tr = plan_target_read(st, *t, where);   // M5 P3: the row engine's planner
        by_index = std::move(tr.by_index);
        by_part = std::move(tr.by_part);
    }
    std::pair<Rows, std::vector<int64_t>> table{Rows(types_of(*t)), {}};
    // Few rows joined of a large table: each by its key (P4 of docs/sql-plan-conditions-design.md).
    TargetRead by_key;
    bool unique = false;
    if (fj) row_identity(*t, &unique);
    if (unique && !keep_whole) {
        LOGOS_TRY(const int64_t rows, st.row_count(*t));
        if (int64_t(fj->found.size()) < rows / 8) by_key = plan_key_read(st, *t, fj->key);
    }
    if (by_key.by_index.ctr || by_key.by_part) {
        std::vector<int64_t> hits;
        std::vector<uint32_t> at;
        Row row(fj->found.arity());
        for (size_t i = 0; i < fj->found.size(); i++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            fj->found.decode(i, row);
            const RowRef k = RowRef(row).first(fj->key.size());
            if (!by_key.by_part) {
                LOGOS_TRY(const auto ids, index_row_ids(st, by_key.by_index.ctr, by_key.by_index.vals, {}, false, {}, false, {}, k, ctx));
                hits.insert(hits.end(), ids.begin(), ids.end());
                continue;
            }
            at.clear();
            LOGOS_TRY_VOID(part_read_leaves(*by_key.by_part, k, ctx, at));
            for (const uint32_t l: at) {
                const PartLeafRead& lf = by_key.by_part->leaves[l];
                LOGOS_TRY(const auto ids, index_row_ids(st, lf.ix.ctr, lf.ix.vals, {}, false, {}, false, {}, k, ctx));
                for (const int64_t id: ids) hits.push_back(part_rid(lf.tag, id));
            }
        }
        std::ranges::sort(hits);
        hits.erase(std::ranges::unique(hits).begin(), hits.end());
        LOGOS_TRY(table, st.read(*t, hits));
    }
    else if (by_part) {
        // E2: the leaves WHERE's conjuncts admit, each by its index or
        // whole (a leaf with values moved out: the rows WHERE hits, as a
        // table's below), their RIDs tagged.
        std::vector<uint32_t> at;
        LOGOS_TRY_VOID(part_read_leaves(*by_part, RowRef{}, ctx, at));
        // E4: a leaf of another column order: its rows as t's.
        ColMap m;
        Row conv;
        auto take = [&](uint32_t tag) {
            return [&table, &ctx, &m, &conv, tag](int64_t id, RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                if (!m.same()) [[unlikely]] {
                    m.apply(row, conv);
                    row = conv;
                }
                LOGOS_TRY(uint32_t n, table.first.append(row));
                (void)n;
                table.second.push_back(part_rid(tag, id));
                return true;
            };
        };
        for (uint32_t i: at) {
            const PartLeafRead& lf = by_part->leaves[i];
            m = by_part->tree->orders.empty() ? ColMap{} : col_map(*by_part->tree, lf.table->oid, t->oid);
            std::vector<int64_t> ids;
            if (lf.ix.ctr) {
                LOGOS_TRY(ids, index_row_ids(st, lf.ix.ctr, lf.ix.vals, lf.ix.lo, lf.ix.lo_strict, lf.ix.hi, lf.ix.hi_strict,
                                             lf.ix.in_items, RowRef{}, ctx));
            }
            else if (lf.table->large) {
                std::vector<uint8_t> lu;
                if (!m.same()) lu = m.used_from(where_used, lf.table->cols.size());
                LOGOS_TRY_VOID(st.stream(*lf.table, [&](int64_t id, RowRef r) -> Expected<bool> {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    if (!m.same()) [[unlikely]] {
                        m.apply(r, conv);
                        r = conv;
                    }
                    LOGOS_TRY(bool hit, eval_pred(*where, r, ctx));
                    if (hit) ids.push_back(id);
                    return true;
                }, m.same() ? &where_used : &lu));
            }
            else {
                LOGOS_TRY_VOID(st.stream(*lf.table, take(lf.tag)));
                continue;
            }
            LOGOS_TRY_VOID(st.fetch(*lf.table, ids, take(lf.tag)));
        }
    }
    else if (by_index.ctr) {
        LOGOS_TRY(auto hits, index_row_ids(st, by_index.ctr, by_index.vals, by_index.lo, by_index.lo_strict, by_index.hi,
                                           by_index.hi_strict, by_index.in_items, RowRef{}, ctx));
        LOGOS_TRY(table, st.read(*t, hits));
    }
    else if (where && !keep_whole && t->large) {
        // A table with values moved out (T6): the rows WHERE hits found
        // reading only its columns, then read whole (Q-R8: a row's UPDATE read
        // every large value of the table into memory).
        std::vector<int64_t> hits;
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t id, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(bool hit, eval_pred(*where, r, ctx));
            if (hit) hits.push_back(id);
            return true;
        }, &where_used));
        LOGOS_TRY(table, st.read(*t, hits));
    }
    else {
        // The table whole, polling (P-R4: as a scan's).
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t id, RowRef row) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(uint32_t n, table.first.append(row));
            (void)n;
            table.second.push_back(id);
            return true;
        }));
    }
    const auto& [all, all_ids] = table;
    const auto types = types_of(*t);
    Rows olds(types), news(types), kept(types);
    std::vector<int64_t> ids;
    bool keep_needed = false;
    for (const auto& u: t->uniques) keep_needed |= !key_indexed(*t, u);
    Row r(t->cols.size()), nr(t->cols.size());
    // G1: the rows' J rows (ids's), a row with its hidden columns.
    std::vector<int64_t> joined;
    Row rx;
    bool fired = false;   // a BEFORE ROW trigger ran
    // H-R1: a statement that writes the table in two of its parts: a row
    // that was not there before it, or that a part before changed, is not
    // this part's (PostgreSQL's snapshot; TM_SelfModified).
    const std::unordered_set<int64_t>* rows_before = nullptr;
    std::unordered_set<int64_t>* rows_touched = nullptr;
    if (auto* sr = p.engine->stmt_rows) {
        if (auto it = sr->before.find(key); it != sr->before.end()) {
            rows_before = &it->second;
            rows_touched = &sr->touched[key];
        }
    }
    for (size_t i = 0; i < all.size(); i++) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        all.decode(i, r);
        bool hit = !rows_before || (rows_before->contains(all_ids[i]) && !rows_touched->contains(all_ids[i]));
        if (hit && where) {
            LOGOS_TRY(hit, eval_pred(*where, r, ctx));
        }
        int64_t m = FromJoin::NONE;
        if (hit && fj) {
            m = fj->match(r);
            hit = m != FromJoin::NONE;
        }
        if (hit && !merge_checks.empty()) { LOGOS_TRY_VOID(rls_check_row(*t, r, merge_checks, ctx)); }
        if (!hit) {
            if (s.kind() == SK::update && keep_needed) {
                LOGOS_TRY(uint32_t n, kept.append(r));
                (void)n;
            }
            continue;
        }
        if (br && fired) {
            // F5: a row an earlier row's triggers changed (GetTupleForTrigger's 27000).
            Rows one(types);
            LOGOS_TRY(uint32_t n0, one.append(r));
            (void)n0;
            LOGOS_TRY_VOID(rows_unchanged(st, *t, {all_ids[i]}, one, false));
        }
        fired = br;
        const uint64_t src = pf ? pf->leaf_of_tag(part_tag(all_ids[i])) : 0;   // P1c3: the row's leaf
        if (s.kind() == SK::delete_) {
            // F5: BEFORE ROW triggers; NULL keeps the row.
            if (br && pf) {
                LOGOS_TRY(bool go, pf->before_row(src, TrigDelete, &r, nullptr));
                if (!go) continue;
            }
            else if (br) {
                LOGOS_TRY(bool go, fire.before_row(&r, nullptr));
                if (!go) continue;
            }
            ids.push_back(all_ids[i]);
            joined.push_back(m);
            LOGOS_TRY(uint32_t n1, olds.append(r));
            (void)n1;
            if (pf) { LOGOS_TRY_VOID(pf->after_row(src, TrigDelete, &r, nullptr)); }
            continue;
        }
        nr = r;
        if (fj) fj->extend(r, m, rx);
        for (const auto& [c, e]: sets) {
            auto v = eval(*e, fj ? RowRef(rx) : RowRef(r), ctx);
            if (!v) [[unlikely]] return Unexpected(set_error(std::move(v.error()), *t, c, s.sets(), ctx));
            nr[size_t(c)] = std::move(*v);
        }
        // F5: BEFORE ROW triggers, before the row's constraints; NULL keeps the row as it is.
        auto keep_row = [&]() -> Expected<void> {
            if (keep_needed) {
                LOGOS_TRY(uint32_t n, kept.append(r));
                (void)n;
            }
            return {};
        };
        if (br) {
            LOGOS_TRY(bool go, pf ? pf->before_row(src, TrigUpdate, &r, &nr) : fire.before_row(&r, &nr));
            if (!go) {
                LOGOS_TRY_VOID(keep_row());
                continue;
            }
        }
        // P1c3: a row going to another leaf (ExecCrossPartitionUpdate): its
        // leaf's BEFORE DELETE (NULL: the row stays), the new leaf's BEFORE
        // INSERT (NULL: the row removed, not inserted).
        uint64_t dest = src;
        if (pf) {
            auto lf = row_route(st, *t, nr, ctx);
            if (lf && lf->table) dest = lf->table->oid;
            if (!lf) {
                // No leaf: the source's BEFORE DELETE, then the routing's error.
                LOGOS_TRY(bool go, pf->before_row(src, TrigDelete, &r, nullptr));
                if (go) return std::unexpected(std::move(lf.error()));
                LOGOS_TRY_VOID(keep_row());
                continue;
            }
            if (dest != src) {
                LOGOS_TRY(bool go, pf->before_row(src, TrigDelete, &r, nullptr));
                if (!go) {
                    LOGOS_TRY_VOID(keep_row());
                    continue;
                }
                LOGOS_TRY(go, pf->before_row(dest, TrigInsert, nullptr, &nr));
                if (!go) {
                    gone.push_back(all_ids[i]);
                    LOGOS_TRY(uint32_t n0, gone_rows.append(r));
                    (void)n0;
                    LOGOS_TRY_VOID(pf->after_row(src, TrigDelete, &r, nullptr));
                    continue;
                }
            }
        }
        ids.push_back(all_ids[i]);
        joined.push_back(m);
        LOGOS_TRY(uint32_t n1, olds.append(r));
        (void)n1;
        PartRoute route;
        if (pf && dest != src) ctx.route_out = &route;
        auto c = check_row(*t, nr, checks, ctx);
        ctx.route_out = nullptr;
        LOGOS_TRY_VOID(std::move(c));
        if (pf && dest != src && route.table && route.table->oid != dest) {   // P1c3: the new leaf's own BEFORE INSERT moved it
            auto lt = st.catalog().table_of_rid(dest);
            return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", lt ? lt->name : std::string()),
                                    failing_row(nr));
        }
        LOGOS_TRY(uint32_t n2, news.append(nr));
        (void)n2;
        if (pf) {
            if (dest != src) {
                LOGOS_TRY_VOID(pf->after_row(src, TrigDelete, &r, nullptr));
                LOGOS_TRY_VOID(pf->after_row(dest, TrigInsert, nullptr, &nr));
            }
            else {
                LOGOS_TRY_VOID(pf->after_row(src, TrigUpdate, &r, &nr));
            }
        }
    }

    if (br && !ids.empty()) {
        LOGOS_TRY_VOID(rows_unchanged(st, *t, ids, olds, s.kind() == SK::delete_));
    }
    if (rows_touched) rows_touched->insert(ids.begin(), ids.end());
    if (s.kind() == SK::delete_) {
        // RETURNING before the writes (Q-R4): its subqueries read the table
        // as the statement found it (PostgreSQL's snapshot), not as the
        // removals left it.
        for (size_t i = 0; i < ids.size(); i++) {
            olds.decode(i, r);
            if (fj) fj->extend(r, joined[i], rx);
            LOGOS_TRY_VOID(ret.add(p, fj ? RowRef(rx) : RowRef(r), ctx));
        }
        for (size_t i = 0; i < ids.size(); i++) {
            if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            olds.decode(i, r);
            LOGOS_TRY_VOID(st.remove(*t, ids[i], r));
        }
        p.changes = int64_t(ids.size());
        if (p.merge) {
            const auto gone_ones = std::make_shared<Rows>(std::move(olds));
            p.merge->keys.push_back([&st, &ctx, &p, t, gone_ones] { return fk_check_parent(st, *t, *gone_ones, nullptr, ctx, &p); });
            p.merge->rows.push_back([own_fire, pf, t, gone_ones]() -> Expected<void> {
                if (pf) { LOGOS_TRY_VOID(pf->fire_after()); }
                return own_fire->after_rows(&*gone_ones, nullptr);
            });
            return {};
        }
        // FK1: the rows removed referenced by none (NO ACTION: at the
        // statement's end, so a key removed and not there again).
        LOGOS_TRY_VOID(fk_check_parent(st, *t, olds, nullptr, ctx, &p));
        if (pf) { LOGOS_TRY_VOID(pf->fire_after()); }   // P1c3
        LOGOS_TRY_VOID(fire.after_rows(&olds, nullptr));
        return fire.statement('a');
    }

    // Unique keys over the state after the update, RETURNING before the
    // writes (Q-R4), the writes (write_updates).
    LOGOS_TRY_VOID(write_updates(st, *t, ids, olds, news, &kept, ctx, [&]() -> Expected<void> {
        for (size_t i = 0; i < ids.size(); i++) {
            news.decode(i, nr);
            if (fj) fj->extend(nr, joined[i], rx);
            LOGOS_TRY_VOID(ret.add(p, fj ? RowRef(rx) : RowRef(nr), ctx));
        }
        return {};
    }));
    p.changes = int64_t(ids.size());
    // P1c3: the rows a move's INSERT trigger skipped: removed (their DELETE's).
    for (size_t i = 0; i < gone.size(); i++) {
        gone_rows.decode(i, r);
        LOGOS_TRY_VOID(st.remove(*t, gone[i], r));
    }
    if (rows_touched) rows_touched->insert(gone.begin(), gone.end());
    if (p.merge) {
        const auto was = std::make_shared<Rows>(std::move(olds)), is = std::make_shared<Rows>(std::move(news));
        p.merge->keys.push_back([&st, &ctx, &p, t, was, is]() -> Expected<void> {
            LOGOS_TRY_VOID(fk_check_children(st, *t, *is, &*was, ctx));
            return fk_check_parent(st, *t, *was, &*is, ctx, &p);
        });
        p.merge->rows.push_back([own_fire, pf, t, was, is]() -> Expected<void> {
            if (pf) { LOGOS_TRY_VOID(pf->fire_after()); }
            return own_fire->after_rows(&*was, &*is);
        });
        return {};
    }
    // FK1: the new keys referencing (a row whose key did not change is not
    // checked), the old keys referenced.
    LOGOS_TRY_VOID(fk_check_children(st, *t, news, &olds, ctx));
    LOGOS_TRY_VOID(fk_check_parent(st, *t, olds, &news, ctx, &p));
    if (pf) { LOGOS_TRY_VOID(pf->fire_after()); }   // P1c3
    LOGOS_TRY_VOID(fire.after_rows(&olds, &news));
    return fire.statement('a');
}
namespace merge_ast {

ExprH lit(Lit k, std::string text, Pos pos)
{
    ast::Expr e;
    e.kind = EK::literal;
    e.lit = k;
    e.text = std::move(text);
    e.pos = pos;
    return make_node(std::move(e));
}

ExprH binary(std::string op, ExprH a, ExprH b, Pos pos)
{
    ast::Expr e;
    e.kind = EK::binary;
    e.op = std::move(op);
    e.args = {std::move(a), std::move(b)};
    e.pos = pos;
    return make_node(std::move(e));
}

ExprH is(std::string what, bool negated, ExprH a, ExprH b, Pos pos)
{
    ast::Expr e;
    e.kind = EK::is;
    e.op = std::move(what);
    e.negated = negated;
    e.args.push_back(std::move(a));
    if (b) e.args.push_back(std::move(b));
    e.pos = pos;
    return make_node(std::move(e));
}

ExprH and_(ExprH a, ExprH b, Pos pos)
{
    if (!a) return b;
    if (!b) return a;
    return binary("and", std::move(a), std::move(b), pos);
}

// merge_action() replaced by the clause's word.
ExprH with_action(const ExprH& e, std::string_view word)
{
    return rewrite(e, [&](const ExprH& x) -> std::optional<ExprH> {
        if (x->kind() != EK::func || x->op() != "merge_action" || !x->args().empty()) return std::nullopt;
        return lit(Lit::string, std::string(word), x->pos());
    });
}

// The first column reference qualified by `q` (H-R1).
ExprRef find_qual(ExprRef e, std::string_view q)
{
    if (!e) return {};
    if (e.kind() == EK::column && e.qual() == q) return e;
    for (ExprRef a: e.args()) {
        if (auto x = find_qual(a, q)) return x;
    }
    return find_qual(e.else_(), q);
}

// A MERGE's expression over the rows of a match ('m'), of the target's alone ('s'), of the source's alone ('t').
ExprH of_sides(const ExprH& e, char match)
{
    ast::Expr f;
    f.kind = EK::func;
    f.pos = e->pos();
    f.op = "\x01merge_when";
    f.text = std::string(1, match);
    f.args = {e};
    return make_node(std::move(f));
}
}   // namespace merge_ast

// G7b2: what a MERGE reads of its source and of its target: the columns of ON, of the WHENs' conditions and values,
// of RETURNING (its join reads more: the target's key, the source's columns all). To INSERT, to UPDATE, to DELETE:
// its actions' statements'.
Expected<void> merge_perms(Prepared& p, DmlRef s, const Table& t)
{
    using namespace merge_ast;
    auto& st = *p.engine->st;
    if (!st.catalog().has_roles() && !p.uses) return {};
    auto q = std::make_shared<ast::Query>();
    q->pos = s.pos();
    const auto read = [&](ExprH e) {
        ast::SelectItem it;
        it.expr = std::move(e);
        q->items.push_back(std::move(it));
    };
    read(lit(Lit::integer, "1", s.pos()));
    bool writes = false;
    for (const auto& w: s.merge_whens()) {
        writes |= w.action() != 'n';
        if (w.cond()) read(of_sides(w.cond(), w.match()));
        for (const auto& [name, e]: w.sets()) {
            if (e->kind() != EK::default_) read(of_sides(e, w.match()));
        }
        for (const ExprRef e: w.values()) {
            if (e.kind() != EK::default_) read(of_sides(borrowed(e), w.match()));
        }
    }
    for (const ItemRef it: s.returning()) {
        if (it.star()) q->items.push_back(item_value(it));
        else read(with_action(item_value(it).expr, "DELETE"));
    }
    auto target = std::make_shared<ast::TableRef>();
    target->kind = ast::TableRef::K::table;
    target->pos = s.name_pos();
    target->schema = s.schema();
    target->name = s.name();
    target->alias = s.alias();
    q->from.push_back(std::move(target));
    q->from.push_back(range_ast(s.from()[0], nullptr));
    q->where = s.where();
    const QueryH lq = written_query(*q);
    if (!lq) return sql_error("XX000", "a made query is not held by L2");
    auto types = p.param_types;
    Binder b(st, p.plan_pool, types);
    b.collect_relations = p.uses;
    b.own_text = true;
    b.outer_ctes(*p.ctes, p.merge_with.size() - 1);
    LOGOS_TRY_VOID(b.bind_query(*lq));
    // A target of which nothing is read needs no SELECT, unless nothing is done to it either.
    std::erase_if(b.perms, [&](const PermNeed& n) {
        return writes && n.rid == t.oid && n.kind == 'r' && !n.as && n.read && std::ranges::none_of(*n.read, [](uint8_t x) { return x != 0; });
    });
    if (p.uses) {
        p.uses->append_range(b.perms);
        return {};
    }
    return check_perms(*p.engine, b.perms);
}

Expected<void> run_merge(Prepared& p, Ctx& ctx)
{
    using namespace merge_ast;
    auto& st = *p.engine->st;
    const DmlRef s(*p.stmt);
    const auto key = st.catalog().resolve(s.schema(), s.name());
    auto t = st.catalog().table(key);
    if (const View* v = t || key.empty() ? nullptr : st.catalog().view(key)) {
        // P1a: a view not automatically updatable: PostgreSQL's
        // error_view_not_updatable of its first action no INSTEAD OF trigger takes.
        bool writes = false;
        for (const auto& w: s.merge_whens()) writes = writes || w.action() == 'i' || w.action() == 'u';
        if (const char* why = view_not_updatable(st, *v, writes)) {
            for (const auto& w: s.merge_whens()) {
                if (w.action() == 'n') continue;
                const uint8_t ev = w.action() == 'i' ? TrigInsert : w.action() == 'u' ? TrigUpdate : TrigDelete;
                if (std::ranges::any_of(v->triggers, [&](const Trigger& tr) { return tr.timing == 'i' && (tr.events & ev); })) continue;
                const char* verb = w.action() == 'i' ? "insert into" : w.action() == 'u' ? "update" : "delete from";
                const char* what = w.action() == 'i' ? "INSERT" : w.action() == 'u' ? "UPDATE" : "DELETE";
                const char* hint = w.action() == 'i' ? "inserting into" : w.action() == 'u' ? "updating" : "deleting from";
                return sql_error_detail_hint("55000", std::format("cannot {} view \"{}\"", verb, v->name), why,
                                             std::format("To enable {} the view using MERGE, provide an INSTEAD OF {} trigger.", hint, what));
            }
        }
        return sql_error("0A000", std::format("MERGE into view \"{}\" is not supported", v->name));
    }
    if (!t) return no_dml_target(*p.engine, s);
    if (t->matview()) {   // G11; H-R7: transformMergeStmt's
        return sql_error_detail("42809", std::format("cannot execute MERGE on relation \"{}\"", t->name),
                                "This operation is not supported for materialized views.");
    }
    const std::string self = s.alias().empty() ? s.name() : s.alias();
    const Pos at = s.pos();

    // transformMergeStmt's checks.
    {
        bool terminal[3] = {};
        for (const auto& w: s.merge_whens()) {
            const int k = w.match() == 'm' ? 0 : w.match() == 's' ? 1 : 2;
            if (terminal[k]) return sql_error("42601", "unreachable WHEN clause specified after unconditional WHEN clause");
            if (!w.cond()) terminal[k] = true;
        }
    }
    const RangeRef src = s.from()[0];
    if (src.kind() == ast::TableRef::K::join && src.alias().empty()) {
        return sql_error("0A000", "MERGE whose source is a join of several relations is not supported (a subquery is)");
    }
    const std::string sq = src.alias().empty() ? src.name() : src.alias();
    // A relation not aliased: its schema, so that s.t.a names its column (J's sides and the
    // actions' sources are subqueries under their names).
    auto schema_of = [&](std::string_view schema, std::string_view name) {
        const auto k = st.catalog().resolve(schema, name);
        return k.empty() ? std::string() : st.catalog().schema_name(key_schema(k));
    };
    const std::string self_schema = s.alias().empty() ? schema_of(s.schema(), s.name()) : std::string();
    const bool src_cte = src.schema().empty() && std::ranges::any_of(s.with(), [&](const CteRef c) { return c.name() == src.name(); });
    const std::string src_schema = src.kind() == ast::TableRef::K::table && src.alias().empty() && !src_cte ? schema_of(src.schema(), src.name()) : std::string();
    if (sq == self) {
        return sql_error_detail_hint("42712", std::format("name \"{}\" specified more than once", self),
                                     "The name is used both as MERGE target table and data source.", "");
    }

    // H-R1: NOT MATCHED [BY TARGET] has no target row, NOT MATCHED BY SOURCE
    // no source row: a reference to it is PostgreSQL's error (the relation's
    // namespace item not visible there).
    for (const auto& w: s.merge_whens()) {
        const std::string banned = w.match() == 's' ? sq : w.match() == 't' ? self : std::string{};
        if (banned.empty()) continue;
        std::vector<ExprH> es{w.cond()};
        for (const auto& [n, e]: w.sets()) es.push_back(e);
        for (const ExprRef e: w.values()) es.push_back(borrowed(e));
        for (const auto& e: es) {
            if (const ExprRef x = find_qual(e, banned)) {
                auto err = sql_error_detail_hint("42P01", std::format("invalid reference to FROM-clause entry for table \"{}\"", banned),
                                                 std::format("There is an entry for table \"{}\", but it cannot be referenced from this part of the query.", banned), "");
                if (x.pos()) return Unexpected(with_position(std::move(err.error()), uint32_t(x.pos())));
                return err;
            }
        }
    }
    bool need_t = false, need_s = false;
    for (const auto& w: s.merge_whens()) {
        need_t |= w.match() == 't';
        need_s |= w.match() == 's';
    }
    // The statement's CTEs, then J's.
    p.merge_with = ctes_of(s.with());
    {
        // B6e2: J's CTE an L2 item of a document of its own, its statement the MERGE's item
        // (borrowed: p.stmt keeps it).
        L2Writer w(true);
        w.exchange(L2Writer::fresh(256));
        if (!w.document()) return sql_error("53200", "out of memory for MERGE's join");
        auto x = l2w::Cte::make(w.document()->ctr);
        if (!x || !x->set_name(std::string_view("\x01merge")) || !x->set_modifies(uint8_t(1)) ||
            !x->idl_map_.put(5, p.stmt->item.m.to_anyval()) || !x->set_pos(std::optional<uint32_t>(uint32_t(at)))) {
            return sql_error("53200", "out of memory for MERGE's join");
        }
        p.merge_join_doc = w.document();
        p.merge_with.push_back(CteRef::of_l2(x->idl_map_.borrow()));
    }
    LOGOS_TRY_VOID(prepare_ctes(p, p.merge_with, s.with_recursive(), p.stmt->item.doc));
    p.cte_writes = false;
    for (const CteRef c: s.with()) p.cte_writes |= bool(c.stmt());

    bool unique = false;
    const auto ident = row_identity(*t, &unique);

    // J.
    auto q = std::make_shared<ast::Query>();
    q->pos = at;
    for (size_t i = 0; i < ident.size(); i++) {
        ast::SelectItem it;
        it.expr = column_ref(self, t->cols[size_t(ident[i])].name, at);
        it.alias = "\x01k" + std::to_string(i);
        q->items.push_back(std::move(it));
    }
    {
        auto present = [&](bool need, const std::string& qual, const char* col, bool yes) -> ExprH {
            if (!need) return yes ? ExprH() : lit(Lit::boolean, "false", at);
            return is("null", yes, column_ref(qual, col, at), nullptr, at);
        };
        ast::Expr c;
        c.kind = EK::case_;
        c.pos = at;
        c.args.push_back(nullptr);
        for (size_t i = 0; i < s.merge_whens().size(); i++) {
            const auto& w = s.merge_whens()[i];
            ExprH when;
            if (w.match() == 'm') when = and_(present(need_t, self, "\x01tp", true), present(need_s, sq, "\x01sp", true), at);
            else if (w.match() == 't') when = present(need_t, self, "\x01tp", false);
            else when = present(need_s, sq, "\x01sp", false);
            when = and_(when, w.cond() ? of_sides(w.cond(), w.match()) : ExprH(), at);
            if (!when) when = lit(Lit::boolean, "true", at);
            c.args.push_back(when);
            c.args.push_back(lit(Lit::integer, std::to_string(i + 1), at));
        }
        c.else_ = lit(Lit::integer, "0", at);
        ast::SelectItem it;
        it.expr = make_node(std::move(c));
        it.alias = "\x01" "act";
        q->items.push_back(std::move(it));
    }
    {
        ast::SelectItem it;
        it.star = true;
        it.star_qual = sq;
        q->items.push_back(std::move(it));
    }
    if (need_s) {   // whether the row has a source's one: its whole row's, y's
        ast::SelectItem it;
        it.expr = column_ref(sq, "\x01sp", at);
        it.alias = "\x01sp";
        q->items.push_back(std::move(it));
    }
    auto wrap = [&](ast::TableRefP inner, const std::string& alias, const std::string& schema, const char* col) {
        auto sub = std::make_shared<ast::Query>();
        sub->pos = at;
        ast::SelectItem star;
        star.star = true;
        sub->items.push_back(star);
        ast::SelectItem mark;
        mark.expr = lit(Lit::boolean, "true", at);
        mark.alias = col;
        sub->items.push_back(std::move(mark));
        sub->from.push_back(std::move(inner));
        auto r = std::make_shared<ast::TableRef>();
        r->kind = ast::TableRef::K::subquery;
        r->pos = at;
        r->alias = alias;
        r->schema = schema;
        r->query = sub;
        return ast::TableRefP(r);
    };
    auto target = std::make_shared<ast::TableRef>();
    target->kind = ast::TableRef::K::table;
    target->pos = s.name_pos();
    target->schema = s.schema();
    target->name = s.name();
    target->alias = s.alias();
    auto join = std::make_shared<ast::TableRef>();
    join->kind = ast::TableRef::K::join;
    join->pos = at;
    join->left = need_t ? wrap(target, self, self_schema, "\x01tp") : ast::TableRefP(target);
    const ast::TableRefP source = range_ast(s.from()[0], nullptr);
    join->right = need_s ? wrap(source, sq, src_schema, "\x01sp") : source;
    join->join = need_t && need_s ? JoinKind::full : need_t ? JoinKind::right : need_s ? JoinKind::left : JoinKind::inner;
    join->on = s.where();
    q->from.push_back(join);

    auto& defs = *p.ctes;
    const size_t jn = p.merge_with.size() - 1;
    PlanP jplan;
    {
        Binder b(st, p.plan_pool, p.param_types);
        b.own_text = true;
        b.outer_ctes(defs, jn);
        p.merge_join_query = written_query(*q);   // B6e2: read as L2, kept with the plan
        if (!p.merge_join_query) return sql_error("XX000", "a made query is not held by L2");
        if (!defs.written.empty()) b.read_before = &defs.written;
        LOGOS_TRY(jplan, compile(b.bind_query(*p.merge_join_query)));
        LOGOS_TRY(p.snapshots, compiled_snapshots(b));
        auto& d = defs.dml[jn];
        d.id = -1 - int(jn);
        d.returning = true;
        d.types = jplan->types;
        d.names = jplan->names;
    }
    const size_t source_width = jplan->names.size() - ident.size() - 1 - (need_s ? 1 : 0);

    // The clauses' statements.
    struct Action {
        size_t clause;
        std::shared_ptr<Prepared> np;
    };
    std::vector<Action> actions;
    MergeRun merge;
    auto source_of = [&](size_t k) {
        auto sub = std::make_shared<ast::Query>();
        sub->pos = at;
        ast::SelectItem star;
        star.star = true;
        sub->items.push_back(star);
        auto j = std::make_shared<ast::TableRef>();
        j->kind = ast::TableRef::K::table;
        j->pos = at;
        j->name = "\x01merge";
        sub->from.push_back(j);
        sub->where = binary("=", column_ref({}, "\x01" "act", at), lit(Lit::integer, std::to_string(k + 1), at), at);
        auto r = std::make_shared<ast::TableRef>();
        r->kind = ast::TableRef::K::subquery;
        r->pos = at;
        r->alias = sq;
        r->schema = src_schema;
        r->query = sub;
        return ast::TableRefP(r);
    };
    auto returning = [&](std::string_view word) {
        std::vector<ast::SelectItem> r;
        for (const ItemRef it: s.returning()) {
            if (!it.star()) {
                ast::SelectItem c = item_value(it);
                if (c.alias.empty() && c.expr->kind() == EK::column) c.alias = c.expr->text();
                if (c.alias.empty() && c.expr->kind() == EK::func && c.expr->op() == "merge_action") c.alias = "merge_action";
                c.expr = with_action(c.expr, word);
                r.push_back(std::move(c));
                continue;
            }
            // '*': the source's columns, then the target's (PostgreSQL's
            // namespace order: the source is joined first).
            if (!it.star_qual().empty()) {
                r.push_back(item_value(it));
                continue;
            }
            for (const auto& qual: {sq, self}) {
                ast::SelectItem c;
                c.star = true;
                c.star_qual = qual;
                r.push_back(std::move(c));
            }
        }
        return r;
    };
    auto action = [&](size_t k, std::shared_ptr<ast::Draft> ns) {
        auto np = std::make_shared<Prepared>();
        np->engine = p.engine;
        np->stmt = written(std::move(ns));
        np->text = p.text;
        np->declared = p.param_types;
        np->param_types = p.param_types;
        np->params = p.params;
        np->ctes = p.ctes;
        np->ctes_visible = p.merge_with.size();
        np->merge = &merge;
        return Action{k, std::move(np)};
    };
    // The k-th clause's UPDATE or DELETE.
    auto changes = [&](size_t k, SK kind) {
        const WhenRef w = s.merge_whens()[k];
        auto ns = std::make_shared<ast::Draft>();
        ns->pos = at;
        ns->schema = s.schema();
        ns->name = s.name();
        ns->name_pos = s.name_pos();
        ns->alias = s.alias();
        ns->kind = kind;
        ns->merge_action = true;
        if (kind == SK::update) {
            ns->sets = sets_value(w.sets());
            ns->set_pos = positions_value(w.set_pos());
        }
        ns->from.push_back(source_of(k));
        ExprH where;
        for (size_t i = 0; i < ident.size(); i++) {
            auto l = column_ref(self, t->cols[size_t(ident[i])].name, at);
            auto r = column_ref(sq, "\x01k" + std::to_string(i), at);
            where = and_(where, unique ? binary("=", l, r, at) : is("distinct", true, l, r, at), at);
        }
        ns->where = where;
        ns->returning = returning(kind == SK::update ? "UPDATE" : "DELETE");
        return action(k, std::move(ns));
    };
    for (int pass = 0; pass < 2; pass++) {
        for (size_t k = 0; k < s.merge_whens().size(); k++) {
            const WhenRef w = s.merge_whens()[k];
            if (w.action() == 'n' || (w.action() == 'i') != (pass == 1)) continue;
            if (w.action() != 'i') {
                actions.push_back(changes(k, w.action() == 'u' ? SK::update : SK::delete_));
                continue;
            }
            auto ns = std::make_shared<ast::Draft>();
            ns->pos = at;
            ns->schema = s.schema();
            ns->name = s.name();
            ns->name_pos = s.name_pos();
            ns->alias = s.alias();
            ns->kind = SK::insert;
            ns->overriding = w.overriding();
            auto sel = std::make_shared<ast::Query>();
            sel->pos = at;
            sel->from.push_back(source_of(k));
            if (!w.default_values()) {
                std::vector<std::string> cols = w.cols().strings();
                if (cols.empty()) {
                    for (size_t i = 0; i < t->cols.size() && i < w.values().size(); i++) cols.push_back(t->cols[i].name);
                }
                if (w.values().size() > cols.size()) {
                    return sql_error_at("42601", "INSERT has more expressions than target columns", uint32_t(w.values()[cols.size()].pos()));
                }
                if (w.values().size() < cols.size()) {
                    const Pos cp = w.values().size() < w.col_pos().size() ? w.col_pos()[w.values().size()] : at;
                    return sql_error_at("42601", "INSERT has more target columns than expressions", uint32_t(cp));
                }
                for (size_t i = 0; i < cols.size(); i++) {
                    if (w.values()[i].kind() == EK::default_) continue;
                    ns->cols.push_back(cols[i]);
                    ast::SelectItem it;
                    it.expr = borrowed(w.values()[i]);
                    sel->items.push_back(std::move(it));
                }
            }
            if (ns->cols.empty() && !sel->items.empty()) return sql_error("XX000", "MERGE: no columns");
            ns->returning = returning("INSERT");
            if (!ns->returning.empty()) {
                // H-R1: the source's columns passed through, RETURNING's.
                ast::SelectItem it;
                it.star = true;
                it.star_qual = sq;
                sel->items.push_back(std::move(it));
                ns->merge_pass = source_width;
                ns->merge_pass_qual = sq;
                ns->merge_pass_schema = src_schema;
            }
            ns->query = written_query(*sel);   // B6e3: a draft's query is L2's (sel complete)
            if (!ns->query) return sql_error("XX000", "MERGE: an action's query is not held by L2");
            actions.push_back(action(k, std::move(ns)));
        }
    }

    {
        // Each action bound (its errors before J's run); the RETURNING's
        // columns the first action's (with none that would be of any: a DELETE,
        // not run).
        if (actions.size() > 1) { LOGOS_TRY_VOID(add_written(st, key, 'u', merge.target)); }
        merge.reading = !p.describing;
        std::vector<Action> bound = actions;
        if (bound.empty() && !s.returning().empty()) bound.push_back(changes(0, SK::delete_));
        for (auto& a: bound) {
            a.np->describing = true;
            a.np->uses = p.uses;
            auto r = run_dml(*a.np, ctx);
            a.np->describing = false;
            LOGOS_TRY_VOID(std::move(r));
            if (a.np->param_types.size() > p.param_types.size()) p.param_types.resize(a.np->param_types.size());
            for (size_t i = 0; i < a.np->param_types.size(); i++) {
                if (p.param_types[i].id == TypeId::unknown) p.param_types[i] = a.np->param_types[i];
            }
            if (&a == &bound.front()) {
                p.names = a.np->names;
                p.types = a.np->types;
                p.rows = Rows(p.types);
            }
        }
        if (p.describing) return p.uses ? merge_perms(p, s, *t) : Expected<void>{};
    }
    LOGOS_TRY_VOID(merge_perms(p, s, *t));
    LOGOS_TRY_VOID(settle_params(p));
    // An action finds the rows it changes by their keys: with several of them, and a key that is not one or that an
    // UPDATE changes, a row that another action wrote can have the key of one of its rows.
    p.parts = 1;
    int changers = 0;
    bool moves = !unique;
    std::vector<int> set_cols;
    uint8_t events = 0;
    for (const auto& a: actions) {
        const WhenRef w = s.merge_whens()[a.clause];
        events |= w.action() == 'i' ? TrigInsert : w.action() == 'u' ? TrigUpdate : TrigDelete;
        changers += w.action() != 'i';
        for (const auto& [name, e]: w.sets()) {
            const int c = t->find(name);
            moves |= std::ranges::contains(ident, c);
            if (!std::ranges::contains(set_cols, c)) set_cols.push_back(c);
        }
    }
    if (moves) p.parts = std::max(changers, 1);
    LOGOS_TRY(auto rows_scope, run_cte_stmts(p, ctx));
    (void)rows_scope;
    // The statement triggers: one of a kind, whatever the number of its actions (ExecInitModifyTable's order; back at the end).
    std::vector<std::unique_ptr<TriggerFire>> fires;
    for (const uint8_t ev: {TrigInsert, TrigUpdate, TrigDelete}) {
        if (t->triggers.empty() || !(events & ev)) continue;
        fires.push_back(std::make_unique<TriggerFire>(p, ctx, *t, ev, ev == TrigUpdate ? set_cols : std::vector<int>()));
        LOGOS_TRY_VOID(fires.back()->statement('b'));
    }

    // J's rows; a target's row changed twice: ExecUpdate's error.
    p.merge_rows = Rows(jplan->types);
    {
        std::vector<char> modifies(s.merge_whens().size() + 1);
        for (size_t k = 0; k < s.merge_whens().size(); k++) {
            modifies[k + 1] = s.merge_whens()[k].action() == 'u' || s.merge_whens()[k].action() == 'd';
        }
        Rows seen(std::span<const SqlType>(jplan->types).first(ident.size()));
        RowIndex index;
        const size_t nk = ident.size();
        const auto twice = [] {
            return sql_error_detail_hint("21000", "MERGE command cannot affect row a second time", "",
                                         "Ensure that not more than one source row matches any one target row.");
        };
        // Without a key equal rows of the target are one to `seen`: how often each was met, less how many of them there are.
        std::vector<int64_t> times;
        bool again = false;
        LOGOS_TRY(bool done, run(*jplan, ctx, [&](RowRef row) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(uint32_t n, p.merge_rows.append(row));
            (void)n;
            const auto act = row[nk];
            const int64_t k = act.null ? 0 : act.i;
            if (k <= 0 || !modifies[size_t(k)]) return true;
            const auto kv = row.first(nk);
            const uint64_t h = hash_values(kv);
            bool dup = false;
            index.each(h, [&](uint32_t i) {
                if (seen.same_as(i, 0, kv)) {
                    dup = true;
                    if (!unique) times[i]++;
                    return false;
                }
                return true;
            });
            if (dup && unique) return twice();
            again |= dup;
            if (dup) return true;
            LOGOS_TRY(uint32_t m, seen.append(kv));
            index.insert(h, m);
            if (!unique) times.push_back(1);
            return true;
        }));
        (void)done;
        if (again) {
            auto all = std::make_shared<ast::Query>();
            all->pos = at;
            for (const int c: ident) {
                ast::SelectItem it;
                it.expr = column_ref(self, t->cols[size_t(c)].name, at);
                all->items.push_back(std::move(it));
            }
            all->from.push_back(target);
            const QueryH lall = written_query(*all);
            if (!lall) return sql_error("XX000", "a made query is not held by L2");
            Binder b(st, p.plan_pool, p.param_types);
            LOGOS_TRY(const auto plan, compile(b.bind_query(*lall)));
            LOGOS_TRY(done, run(*plan, ctx, [&](RowRef row) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                index.each(hash_values(row), [&](uint32_t i) {
                    if (!seen.same_as(i, 0, row)) return true;
                    times[i]--;
                    return false;
                });
                return true;
            }));
            if (std::ranges::any_of(times, [](int64_t n) { return n > 0; })) return twice();
        }
    }
    ctx.worktables[defs.dml[jn].id] = Ctx::WorkTable{&p.merge_rows, 0, p.merge_rows.size()};

    p.changes = 0;
    bool first = true;
    for (auto& a: actions) {
        a.np->rows.clear();
        a.np->changes = 0;
        a.np->params = p.params;
        merge.contexts.push_back(std::make_unique<Ctx>(nested_ctx(*a.np, ctx)));
        Ctx& own = *merge.contexts.back();
        LOGOS_TRY_VOID(run_dml(*a.np, own));
        if (ctx.now == INT64_MIN) ctx.now = own.now;
        if (ctx.stmt_now == INT64_MIN) ctx.stmt_now = own.stmt_now;
        p.changes += a.np->changes;
        if (s.returning().empty()) continue;
        if (first) {
            p.names = a.np->names;
            p.types = a.np->types;
            p.rows = Rows(p.types);
            first = false;
        }
        Row r(p.types.size());
        for (size_t i = 0; i < a.np->rows.size(); i++) {
            a.np->rows.decode(i, r);
            LOGOS_TRY(uint32_t n, p.rows.append(r));
            (void)n;
        }
    }
    for (auto& f: merge.keys) { LOGOS_TRY_VOID(f()); }
    for (auto& f: merge.rows) { LOGOS_TRY_VOID(f()); }
    while (!fires.empty()) {
        LOGOS_TRY_VOID(fires.back()->statement('a'));
        fires.pop_back();
    }
    return {};
}

Expected<void> run_dml(Prepared& p, Ctx& ctx)
{
    switch (p.stmt->kind) {
        case SK::insert: return run_insert(p, ctx);
        case SK::merge: return run_merge(p, ctx);
        default: return run_update_delete(p, ctx);
    }
}

// An identifier as SQL text: quoted when it is not a plain lower-case name.

// The schema a CREATE makes its relation in (docs/sql-temp-tables-design.md):
// a temporary one's is the session's temporary schema, made on the first.
// B5b: of the name as written (a Stmt's, a NamedRef's: the overloads in internal.hpp).
Expected<uint64_t> creation_schema(Storage& st, const CreationName& s, bool temp, bool implied)
{
    const bool own = s.schema == "pg_temp" || (!s.schema.empty() && st.catalog().temp() && s.schema == st.catalog().temp()->name);
    if (st.catalog().other_temp(s.schema)) {
        return sql_error_at("42P16", "cannot create relations in temporary schemas of other sessions", s.name_pos);
    }
    if (temp && !s.schema.empty() && !own) {
        // (A view made temporary by what it reads: no position, PostgreSQL's.)
        if (implied) return sql_error("42P16", "cannot create temporary relation in non-temporary schema");
        return sql_error_at("42P16", "cannot create temporary relation in non-temporary schema", s.name_pos);
    }
    if (temp || own) return st.temp_creation_schema();
    if (s.on_commit) return sql_error("42P16", "ON COMMIT can only be used on temporary tables");
    // The path's first schema that exists, "pg_temp" the session's temporary
    // one (Q-R27: skipped); pg_catalog refused, PostgreSQL's.
    if (s.schema.empty()) {
        for (const auto& n: st.catalog().search_path()) {
            if (n == "pg_temp") return st.temp_creation_schema();
            if (n == "$user" || st.catalog().schema_oid(n)) break;   // the storage's choice
        }
    }
    LOGOS_TRY(uint64_t oid, st.catalog().creation_schema(s.schema));
    if (st.catalog().schema_oid("pg_catalog") == oid) {
        return sql_error_detail("42501", std::format("permission denied to create \"pg_catalog.{}\"", s.name),
                                "System catalog modifications are currently disallowed.");
    }
    return oid;
}

// A temporary table's ON COMMIT action kept by the session's schema.
void keep_on_commit(Storage& st, CreateTableRef s, const Table& t)
{
    if (s.on_commit() != 'd' && s.on_commit() != 'x') return;
    st.catalog().temp()->on_commit[rel_key(t.schema, t.name)] =
        TempSchema::Action{s.on_commit() == 'd' ? TempSchema::OnCommit::delete_rows : TempSchema::OnCommit::drop, t.oid};
}
}   // namespace session_impl

}   // namespace memoria::sql

