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

// The session (docs/sql-architecture-design.md, M1): user functions (docs/sql-functions-design.md, F1).

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// The transaction is READ ONLY (BEGIN's or SET TRANSACTION's mode, or
// default_transaction_read_only's).
bool transaction_read_only(const Engine& e)
{
    auto ro = e.settings.find("transaction_read_only");
    return ro != e.settings.end() && ro->second == "on";
}

// The statements of a function's body as parsed: AS 'body''s, RETURN's
// (SELECT expr), BEGIN ATOMIC's (RETURN expr a SELECT); `shift` the parsed
// text's offset of the body's start.
Expected<std::vector<StmtP>> fn_statements(const Function& f, int& shift)
{
    shift = 0;
    if (f.body_kind == 'r') {
        shift = 7;
        return parse_sql("SELECT " + f.body);
    }
    if (f.body_kind == 'a') {
        static constexpr std::string_view head = "CREATE FUNCTION f() RETURNS int BEGIN ATOMIC";
        shift = int(head.size());
        LOGOS_TRY(auto ss, parse_sql(std::string(head) + f.body + "END"));
        if (ss.size() != 1 || !RoutineRef(*ss[0]).fn().has_atomic) return sql_error("XX000", std::format("function {}: its body is not BEGIN ATOMIC", f.name));
        return statements_of(*ss[0]);   // B5e2, B6d: the item's
    }
    return parse_sql(f.body);
}

// A statement's name in "... is not allowed in ..." (its tag's words).
std::string statement_word(const Stmt& s)
{
    std::string t = command_tag(s, 0, 0, false);
    while (!t.empty() && (std::isdigit(uint8_t(t.back())) || t.back() == ' ')) t.pop_back();
    return t;
}

// `at_call`: a call's (a CREATE's check takes a write in a non-volatile
// function: PostgreSQL's init_execution_state refuses it at the call, K-R5).
Expected<std::shared_ptr<FnBody>> make_fn_body(Engine& e, const Function& f, bool at_call)
{
    auto b = std::make_shared<FnBody>();
    b->version = e.st->version();
    b->sql = f.sql;
    b->scope.qual = f.name;
    std::vector<SqlType> types;
    for (const auto* a: f.call_args()) {
        b->scope.names.emplace_back(a->name, a->type);
        types.push_back(a->type);
    }
    LOGOS_TRY(auto stmts, fn_statements(f, b->shift));
    size_t stmt_no = 0;
    for (auto& s: stmts) {
        stmt_no++;
        if (!s) continue;
        switch (s->kind) {
            case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint: case SK::rollback_to: case SK::release:
            case SK::prepare: case SK::execute: case SK::deallocate: case SK::declare_cursor: case SK::fetch: case SK::close_cursor:
            case SK::copy: case SK::create_database: case SK::drop_database: case SK::alter_database: case SK::checkpoint:
            case SK::maintenance: case SK::discard: case SK::listen: case SK::unlisten: case SK::wait_for:
                // At the call (functions.c's init_execution_state, K-R8).
                if (!at_call) break;
                return sql_error_fields("0A000", std::format("{} is not allowed in an SQL function", statement_word(*s)), "", "",
                                        std::format("SQL function \"{}\" statement {}", f.name, stmt_no));
            default: break;
        }
        if (at_call && s->kind != SK::select && f.volatility != 'v' && writes(s->kind)) {
            return sql_error_fields("0A000", std::format("{} is not allowed in a non-volatile function", statement_word(*s)), "", "",
                                    std::format("SQL function \"{}\" statement {}", f.name, stmt_no));
        }
        if (s->kind == SK::call && UtilRef(*s).call() && UtilRef(*s).call()->kind() == EK::func) {
            // functions.c's check: a CALL's OUT arguments have nowhere to go.
            auto [sc, n] = std::pair{std::string(), std::string(UtilRef(*s).call()->op())};
            if (auto dot = n.rfind('.'); dot != std::string::npos) sc = n.substr(0, dot), n = n.substr(dot + 1);
            std::vector<uint64_t> schemas;
            if (!sc.empty()) {
                if (auto o = e.st->catalog().schema_oid(sc)) schemas.push_back(*o);
            }
            else {
                schemas = e.st->catalog().function_schema_oids();
            }
            for (uint64_t o: schemas) {
                for (const auto& g: e.st->catalog().functions(o, n)) {
                    if (g->kind == 'p' && !g->ret_void) return sql_error("0A000", "calling procedures with output arguments is not supported in SQL functions");
                }
            }
        }
        auto p = std::make_shared<Prepared>();
        p->engine = &e;
        p->stmt = s;
        p->text = s->text;
        p->declared = types;
        p->described = false;
        p->of_function = true;
        b->stmts.push_back(std::move(p));
    }
    return b;
}

// The function's body for a call: the cached one, or one of its own.
Expected<std::shared_ptr<FnBody>> fn_body(Engine& e, const Function& f)
{
    auto& bodies = e.fn_bodies[f.oid];
    auto& slot = f.poly_key.empty() ? bodies.plain : bodies.poly[f.poly_key];
    if (slot && !slot->busy && slot->version == e.st->version() && slot->sql == f.sql) return slot;
    LOGOS_TRY(auto b, make_fn_body(e, f));
    if (!slot || !slot->busy) slot = b;
    return b;
}

// A body's statement run inside the calling statement (no statement of the
// store begun or ended): a query's rows into p.rows (the first only when
// `first_row`), a DML statement's changes (its RETURNING's rows).
// A SELECT of expressions and no FROM (PostgreSQL's simple expression): its
// one row evaluated, not run through the executor.
bool simple_select(const Plan& p)
{
    return p.kind == PK::project && p.in && p.in->kind == PK::one && p.srfs.empty();
}

Ctx nested_ctx(Prepared& p, const Ctx& outer)
{
    Ctx ctx{p.engine->st.get(), p.run_pool, p.params, {}, {}, {}};
    ctx.session = outer.session;
    ctx.notices = outer.notices;
    ctx.work_mem = outer.work_mem;
    ctx.now = outer.now;
    ctx.stmt_now = outer.stmt_now;
    ctx.interrupt = outer.interrupt;
    ctx.deadline = outer.deadline;
    ctx.next_yield = outer.next_yield;
    ctx.read_only = outer.read_only;
    ctx.worktables = outer.worktables;   // G6: the statement's data-modifying CTEs' rows
    return ctx;
}

Expected<void> run_fn_statement(Prepared& p, std::span<const Value> args, Ctx& outer, size_t max_rows, std::vector<Value>* one,
                                NestedStmt* nested)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    p.rows.clear();
    p.changes = 0;
    p.run_pool.clear();
    p.notices.clear();
    p.params.assign(args.begin(), args.end());
    Ctx ctx = nested_ctx(p, outer);
    e.nested_stmts++;
    if (s.kind != SK::set_transaction) e.pl_txn_fresh = false;
    struct Unnest {
        int& n;
        ~Unnest() { n--; }
    } unnest{e.nested_stmts};
    auto r = [&]() -> Expected<void> {
        if (s.kind == SK::set) {
            // A function's SET: the session's (SET LOCAL outside a transaction
            // block: until the outer statement's end, its implicit transaction's).
            const UtilRef u(s);   // B5a
            if (u.values().empty() && lower_ascii(std::string(u.name())) == "all") return reset_all(e, false);
            remember_session_set(e, std::string(u.name()), u.local());
            return set_setting(e, std::string(u.name()), u.values().strings());
        }
        if (s.kind == SK::select || s.kind == SK::show) {
            if (!p.plan || p.version != st.version() || s.kind == SK::show) {
                LOGOS_TRY_VOID(bind(p));
            }
            LOGOS_TRY_VOID(check_perms(e, p.perms));   // G7b2: as the current user (a definer's: its owner)
            if (p.locks_rows && st.stands_by()) return st.standby_error("lock rows");
            if (p.locks_rows && st.in_transaction() && !transaction_read_only(e)) {
                // CC4: a function's locking SELECT is its transaction's first write too.
                LOGOS_TRY_VOID(st.writing());
                e.nested_wrote = true;
            }
            if (one && simple_select(*p.plan)) {
                one->resize(p.plan->exprs.size());
                const auto& es = p.plan->exprs;
                if (nested && nested->grows >= 0 && es.size() == 1 && es[0]->kind == BK::call && es[0]->fn == Fn::array_append &&
                    es[0]->args[0]->kind == BK::param && es[0]->args[0]->index == nested->grows) {
                    LOGOS_TRY((*one)[0], eval(*es[0]->args[1], RowRef{}, ctx));
                    nested->appended = true;
                }
                else {
                    for (size_t i = 0; i < es.size(); i++) { LOGOS_TRY((*one)[i], eval(*es[i], RowRef{}, ctx)); }
                }
                // A subquery's value (ARRAY(SELECT ...), a scalar one) is in its
                // cache's pool, which goes with `ctx`: kept in the statement's.
                if (!ctx.subs.empty()) [[unlikely]] {
                    for (auto& v: *one) v = own(v, p.run_pool);
                }
                return {};
            }
            if (p.rows_plan != p.plan) {
                p.rows = Rows(p.plan->types);
                p.rows_plan = p.plan;
            }
            LOGOS_TRY(auto rows_scope, run_cte_stmts(p, ctx));
    (void)rows_scope;
            LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
                LOGOS_TRY(uint32_t n, p.rows.append(row));
                (void)n;
                return max_rows == 0 || p.rows.size() < max_rows;
            }));
            (void)ok;
            return {};
        }
        if (st.in_transaction()) {
            auto ro = e.settings.find("transaction_read_only");
            if (ro != e.settings.end() && ro->second == "on") {
                return sql_error("25006", std::format("cannot execute {} in a read-only transaction", write_word(s)));
            }
        }
        if (s.kind == SK::maintenance) return run_maintenance(p);   // PB5: writes nothing
        if (e.relation_reads) [[unlikely]] {
            return sql_error_detail_hint("25006", std::format("a function called by a query executes {}, and a relation does not write", write_word(s)), {},
                                         "Nobody can say how often a relation is run. Call the function by itself, or write by a statement: sql insert into t select ..");
        }
        if (e.hears_changes) [[unlikely]] {
            return sql_error_detail_hint("25006", std::format("a function called beside changes_of executes {}, and a statement that listens does not write", write_word(s)), {},
                                         "It has no commit of its own to write with. Write by another statement, or in another session, for the rows that come.");
        }
        LOGOS_TRY_VOID(st.writing());
        e.nested_wrote = true;
        p.described = true;
        if (s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge) { LOGOS_TRY_VOID(run_dml(p, ctx)); }
        else { LOGOS_TRY_VOID(run_ddl(p, ctx)); }
        return st.settle_views();   // V-b: the next statement reads the views as this one leaves them
    }();
    if (outer.notices) {
        for (auto& n: p.notices) outer.notices->push_back(std::move(n));
    }
    p.notices.clear();
    // now() read first here is the calling statement's (its transaction's) too.
    if (outer.now == INT64_MIN) outer.now = ctx.now;
    if (outer.stmt_now == INT64_MIN) outer.stmt_now = ctx.stmt_now;
    return r;
}

// PL/pgSQL's statements (docs/sql-functions-design.md, 4): a Prepared each,
// bound again when its parameters' types change.
struct NestedImpl final: NestedStmt {
    std::shared_ptr<Prepared> p;
    std::vector<SqlType> types;
    std::vector<std::string> search_path;   // the names resolved by it: bound again when it changes
    std::vector<Value> one;                 // a simple expression's row (run_fn_statement's)
    bool bound{};
    // nested_param_types' answers, of the catalog's version `found_at`: a loop asks the same at each turn.
    uint64_t found_at{};
    std::vector<std::pair<std::vector<SqlType>, std::vector<SqlType>>> found;
};

Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, std::string_view sql)
{
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1) {
        return sql_error("42601", stmts.empty() ? std::string("empty query") : std::string("cannot insert multiple commands into a prepared statement"));
    }
    stmts[0]->text = std::string(sql);
    return nested_prepare_in(e, stmts[0]);
}

Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, const StmtP& s)
{
    switch (s->kind) {
        case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint: case SK::rollback_to: case SK::release:
            return sql_error("0A000", "transaction control in PL/pgSQL is not supported yet (docs/sql-functions-design.md, F6)");
        case SK::prepare: case SK::execute: case SK::deallocate: case SK::declare_cursor: case SK::fetch: case SK::close_cursor:
        case SK::copy: case SK::create_database: case SK::drop_database: case SK::alter_database: case SK::checkpoint:
        case SK::discard: case SK::listen: case SK::unlisten: case SK::wait_for:
            return sql_error("0A000", std::format("{} is not supported in PL/pgSQL", statement_word(*s)));
        case SK::maintenance:   // PB5: ANALYZE and REINDEX run (REINDEX's own checks: CONCURRENTLY's 25001)
            if (UtilRef(*s).object_kind() == "vacuum") return sql_error("0A000", std::format("{} is not supported in PL/pgSQL", statement_word(*s)));
            break;
        default: break;
    }
    // The tables under an actor's states have the rows of other actors too (docs/reeve-actors-design.md, 3).
    if (e.st->in_step && names_anywhere(*s, BenchSchema)) [[unlikely]] {
        return sql_error("42P01", std::format("`{}` is not known in an actor's step", BenchSchema));
    }
    auto n = std::make_shared<NestedImpl>();
    n->p = std::make_shared<Prepared>();
    n->p->of_function = true;
    n->p->engine = &e;
    n->p->stmt = s;
    n->p->text = s->text;
    n->p->described = false;
    if (writes(s->kind) || s->kind == SK::call || s->kind == SK::do_block) {
        static constexpr std::string_view words[] = {"INSERT", "UPDATE", "DELETE", "TRUNCATE TABLE", "a statement that writes", "MERGE"};
        n->writes = s->kind == SK::insert ? words[0] : s->kind == SK::update ? words[1] : s->kind == SK::delete_ ? words[2]
                  : s->kind == SK::truncate ? words[3] : s->kind == SK::merge ? words[5] : words[4];
    }
    return n;
}

Expected<NestedResult> nested_run_in(Engine& e, NestedStmt& ns, const ParamScope* scope, std::span<const SqlType> types,
                                     std::span<const Value> params, Ctx& ctx, size_t max_rows)
{
    auto& n = static_cast<NestedImpl&>(ns);
    Prepared& p = *n.p;
    if (const auto& path = e.st->catalog().search_path(); path != n.search_path) {
        n.search_path = path;
        n.bound = false;
    }
    if (!n.bound || !std::ranges::equal(n.types, types, [](const SqlType& a, const SqlType& b) {
            return a.id == b.id && a.elem == b.elem && a.mod == b.mod;
        })) {
        n.types.assign(types.begin(), types.end());
        p.declared = p.param_types = n.types;       // a statement that writes binds as it runs, and starts from these
        p.plan.reset();
        n.bound = true;
    }
    auto& st = *e.st;
    // The stack's check is the limit; a count of calls a net under it (K-R10).
    if (e.fn_depth >= MaxFnDepth || stack_too_deep()) return stack_depth_error();
    const ParamScope* saved = st.catalog().param_scope;
    const ClosedTexts* saved_closed = st.catalog().closed_texts;
    if (!n.closed.at.empty()) n.closed.doc = p.stmt->item.m.holder();
    st.catalog().param_scope = scope;
    st.catalog().closed_texts = n.closed.at.empty() ? nullptr : &n.closed;
    struct Restore {
        Storage& st;
        const ParamScope* saved;
        const ClosedTexts* saved_closed;
        ~Restore()
        {
            st.catalog().param_scope = saved;
            st.catalog().closed_texts = saved_closed;
        }
    } restore{st, saved, saved_closed};
    const bool binding = !p.plan;
    n.bind_failed = false;
    n.one.clear();
    n.appended = false;
    if (auto ran = run_fn_statement(p, params, ctx, max_rows, &n.one, &n); !ran) {
        n.bind_failed = binding && !p.plan;
        return Unexpected(std::move(ran.error()));
    }
    NestedResult r;
    const SK k = p.stmt->kind;
    r.dml = k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge;
    r.query = k == SK::select || k == SK::show || (r.dml && !p.types.empty()) || (k == SK::call && !p.types.empty());
    if ((k == SK::select || k == SK::show) && p.plan) {
        r.names = p.plan->names;
        r.types = p.plan->types;
    }
    else {
        r.names = p.names;
        r.types = p.types;
    }
    if (!r.query && p.rows.arity() == 0) p.rows = Rows(std::span<const SqlType>{});
    r.rows.rows = &p.rows;
    // A simple expression's row: in `one` (run_fn_statement's fast path).
    if (!n.one.empty()) {
        r.rows.single = true;
        r.rows.one = n.one;
    }
    r.changes = r.dml ? p.changes : p.rows.size();
    return r;
}

std::vector<SqlType> nested_param_types_in(Engine& e, NestedStmt& ns, std::span<const SqlType> types)
{
    auto& n = static_cast<NestedImpl&>(ns);
    auto& st = *e.st;
    const SK k = n.p->stmt->kind;
    const bool dml = k == SK::insert || k == SK::update || k == SK::delete_ || k == SK::merge;
    if ((!dml && k != SK::select && k != SK::call) || stack_too_deep()) return {};
    if (n.found_at != st.version() || n.found.size() >= 16) n.found.clear();
    n.found_at = st.version();
    for (const auto& [asked, answer]: n.found) {
        if (std::ranges::equal(asked, types, [](SqlType a, SqlType b) { return a == b && a.coll == b.coll; })) return answer;
    }
    if (!n.closed.at.empty()) n.closed.doc = n.p->stmt->item.m.holder();
    struct Restore {
        Storage& st;
        const ParamScope* scope;
        const ClosedTexts* closed;
        ~Restore()
        {
            st.catalog().param_scope = scope;
            st.catalog().closed_texts = closed;
        }
    } restore{st, std::exchange(st.catalog().param_scope, nullptr),
              std::exchange(st.catalog().closed_texts, n.closed.at.empty() ? nullptr : &n.closed)};
    // A Prepared of its own: a statement that is only described leaves nothing in the one that runs.
    Prepared p;
    p.engine = &e;
    p.stmt = n.p->stmt;
    p.text = n.p->text;
    p.declared.assign(types.begin(), types.end());
    p.param_types = p.declared;
    p.described = true;
    auto bound = [&]() -> Expected<void> {
        if (k == SK::select) return bind(p);
        Ctx ctx{e.st.get(), p.run_pool, p.params, {}, {}, {}};
        EngineSession session(e);
        ctx.session = &session;
        ctx.notices = &p.notices;
        if (k == SK::call) {
            Binder b(st, p.plan_pool, p.param_types);
            if (auto c = b.bind_call(*UtilRef(*p.stmt).call()); !c) return Unexpected(std::move(c.error()));
            return {};
        }
        p.describing = true;
        return run_dml(p, ctx);
    }();
    if (!bound) p.param_types.clear();
    n.found.emplace_back(std::move(p.declared), p.param_types);
    return std::move(p.param_types);
}

Expected<std::pair<FunctionP, ExprRef>> nested_callee_in(Engine& e, NestedStmt& ns, const ParamScope* scope,
                                                                  std::span<const SqlType> types)
{
    auto& n = static_cast<NestedImpl&>(ns);
    Prepared& p = *n.p;
    if (p.stmt->kind != SK::call || !UtilRef(*p.stmt).call()) return std::pair<FunctionP, ExprRef>{};
    auto& st = *e.st;
    const ParamScope* saved = st.catalog().param_scope;
    st.catalog().param_scope = scope;
    struct Restore {
        Storage& st;
        const ParamScope* saved;
        ~Restore() { st.catalog().param_scope = saved; }
    } restore{st, saved};
    std::vector<SqlType> ts(types.begin(), types.end());
    TextPool pool;
    Binder b(st, pool, ts);
    const ExprH call = UtilRef(*p.stmt).call();   // B5a
    LOGOS_TRY(auto c, b.bind_call(*call));
    return std::pair<FunctionP, ExprRef>{c->get_ufn(), *call};   // B2c4c2: CALL's, the statement keeps it
}

// The function's statements run; the last one's rows in its Prepared.
Expected<std::pair<std::shared_ptr<FnBody>, Prepared*>> run_fn_body(Engine& e, const Function& f, std::span<const Value> args,
                                                                    Ctx& ctx, bool first_row)
{
    // The stack's check is the limit; a count of calls a net under it (K-R10).
    if (e.fn_depth >= MaxFnDepth || stack_too_deep()) return stack_depth_error();
    auto made = fn_body(e, f);
    if (!made) {
        Error err = std::move(made.error());
        const std::string line = std::format("SQL function \"{}\"", f.name);
        auto c = sql_context(err);
        return sql_error_fields(sqlstate(err), sql_message(err), sql_detail(err), sql_hint(err),
                                c.empty() ? line : c.starts_with(line) ? c : c + "\n" + line);
    }
    auto body = std::move(*made);
    auto& st = *e.st;
    const ParamScope* saved = st.catalog().param_scope;
    body->busy = true;
    e.fn_depth++;
    st.catalog().param_scope = &body->scope;
    struct Restore {
        Storage& st;
        const ParamScope* saved;
        FnBody& b;
        int& depth;
        ~Restore()
        {
            st.catalog().param_scope = saved;
            b.busy = false;
            depth--;
        }
    } restore{st, saved, *body, e.fn_depth};
    Prepared* last = nullptr;
    for (size_t i = 0; i < body->stmts.size(); i++) {
        auto& p = *body->stmts[i];
        const bool is_last = i + 1 == body->stmts.size();
        auto r = run_fn_statement(p, args, ctx, is_last && first_row ? 1 : 0, nullptr);
        if (!r) {
            // PostgreSQL's CONTEXT: the function and the statement.
            Error err = std::move(r.error());
            const std::string ctx_line = std::format("SQL function \"{}\" statement {}", f.name, i + 1);
            // G5: an inlined function's inner provisional lines kept for its call's judgement.
            auto c = sql_inlinable(e, f) ? sql_context_raw(err) : sql_context(err);
            return sql_error_fields(sqlstate(err), sql_message(err), sql_detail(err), sql_hint(err),
                                    c.empty() ? ctx_line : c + "\n" + ctx_line);
        }
        last = &p;
    }
    return std::pair<std::shared_ptr<FnBody>, Prepared*>{body, last};
}

// G5 (F59): inline_function's conditions, of the body as bound (a call's
// error: its body was run). Not strict (PostgreSQL's needs the body strict in
// its parameters: not judged here), no SECURITY DEFINER, SET, SETOF, void or
// record result; one SELECT of one expression and no FROM, no subquery, as
// volatile as declared at most.
bool sql_inlinable(const Engine& e, const Function& f)
{
    if (f.language != "sql" || f.strict || f.definer || !f.config.empty() || f.setof || f.ret_void || f.ret.id == TypeId::record) {
        return false;
    }
    const auto it = e.fn_bodies.find(f.oid);
    if (it == e.fn_bodies.end()) return false;
    const auto& b = f.poly_key.empty() ? it->second.plain : [&] {
        const auto j = it->second.poly.find(f.poly_key);
        return j == it->second.poly.end() ? std::shared_ptr<FnBody>{} : j->second;
    }();
    if (!b || b->stmts.size() != 1) return false;
    const Prepared& p = *b->stmts[0];
    if (!p.stmt || p.stmt->kind != SK::select || !p.plan || !simple_select(*p.plan) || p.plan->exprs.size() != 1) return false;
    const BExprP& x = p.plan->exprs[0];
    auto sub = [](this auto& self, const BExpr& y) -> bool {
        if (y.kind == BK::exists || y.kind == BK::scalar_sub || y.kind == BK::in_sub || y.kind == BK::array_sub || y.kind == BK::srf) return true;
        for (const auto& a: y.args) {
            if (a && self(*a)) return true;
        }
        if (y.else_ && self(*y.else_)) return true;
        for (const auto& a: y.items) {
            if (a && self(*a)) return true;
        }
        return false;
    };
    if (sub(*x)) return false;
    if (f.volatility == 'i' && !immutable_expr(x)) return false;
    return true;
}

bool sql_inlined_immutable(const Engine& e, const Function& f)
{
    const auto it = e.fn_bodies.find(f.oid);
    if (it == e.fn_bodies.end()) return false;
    const auto& b = f.poly_key.empty() ? it->second.plain : [&] {
        const auto j = it->second.poly.find(f.poly_key);
        return j == it->second.poly.end() ? std::shared_ptr<FnBody>{} : j->second;
    }();
    if (!b || b->stmts.size() != 1 || !b->stmts[0]->plan || b->stmts[0]->plan->exprs.size() != 1) return false;
    return immutable_expr(b->stmts[0]->plan->exprs[0]);
}

// A value of the body's result as the function's type (an assignment's cast).
Expected<Value> fn_result_value(const Value& v, SqlType to, TextPool& pool)
{
    if (v.null) return Value::null_of(to.id);
    if (v.type == to.id && (to.id != TypeId::array || true)) return own(v, pool);
    LOGOS_TRY(auto c, cast(v, to, pool, true));
    return own(c, pool);
}

// One row of the body's last statement as the function's result: a value, a record.
Expected<Value> fn_row_value(const Function& f, const Rows& rows, size_t i, TextPool& pool)
{
    if (f.ret.id == TypeId::record && !f.cols.empty()) {
        std::vector<Value> fields;
        if (rows.arity() == 1 && (f.col_defs || f.cols.size() > 1 || f.cols[0].second.id != TypeId::record) && rows.cell(i, 0).type == TypeId::record) {
            // A whole row (SELECT ROW(...)::t): its fields (G3c).
            const Value r = rows.cell(i, 0);
            if (r.null) return Value::null_of(TypeId::record);
            auto xs = record_fields(r.s);
            for (size_t c = 0; c < f.cols.size(); c++) {
                const Value v = c < xs.size() ? xs[c] : Value::null_of(f.cols[c].second.id);
                LOGOS_TRY(auto x, fn_result_value(v, f.cols[c].second, pool));
                fields.push_back(x);
            }
            return Value::of_text(TypeId::record, pool.keep(make_record(fields)));
        }
        for (size_t c = 0; c < f.cols.size(); c++) {
            const Value v = c < rows.arity() ? rows.cell(i, c) : Value::null_of(f.cols[c].second.id);
            LOGOS_TRY(auto x, fn_result_value(v, f.cols[c].second, pool));
            fields.push_back(x);
        }
        return Value::of_text(TypeId::record, pool.keep(make_record(fields)));
    }
    if (anonymous_record(f)) [[unlikely]] {
        // PB1: RETURNS record without OUT parameters: the row as a record (a
        // whole row's own).
        if (rows.arity() == 1 && rows.cell(i, 0).type == TypeId::record) return rows.cell(i, 0);
        std::vector<Value> fields;
        for (size_t c = 0; c < rows.arity(); c++) fields.push_back(rows.cell(i, c));
        return Value::of_text(TypeId::record, pool.keep(make_record(fields)));
    }
    return fn_result_value(rows.cell(i, 0), f.ret, pool);
}

void fn_frames_forget(Engine& e, const std::string& key)
{
    for (auto* f: e.fn_frames) f->forget(key);
}

Expected<Value> call_user_function(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx)
{
    if (f.trigger) return not_as_trigger(f);
    // (PostgreSQL's: a procedure's SET or SECURITY DEFINER makes its call atomic.)
    NonAtomic na(e, e.nonatomic_call == &f && f.config.empty() && !f.definer);
    e.nonatomic_call = nullptr;
    FnSettings fs(e);
    if (f.definer || !f.config.empty()) { LOGOS_TRY_VOID(fs.enter(f)); }
    if (f.language == "plpgsql") return pl_call(e, [&] { return plpgsql_call(f, args, ctx); });
    if (f.language == "reeve") return pl_call(e, [&] { return reeve::call_function(f, args, ctx); });
    if (f.language == "c" || f.language == "internal") return pl_call(e, [&] { return native_call(f, args, ctx); });
    if (f.language != "sql") return sql_error("0A000", std::format("functions in language \"{}\" are not supported yet", f.language));
    LOGOS_TRY(auto run, run_fn_body(e, f, args, ctx, !f.setof));
    Prepared* last = run.second;
    if (f.col_defs) [[unlikely]] { LOGOS_TRY_VOID(sql_call_result_check(f, *run.first, last)); }
    if (f.ret_void) return Value::of_text(TypeId::text, "");
    if (!last || last->rows.empty() || last->rows.arity() == 0) return Value::null_of(f.ret.id);
    return fn_row_value(f, last->rows, 0, ctx.pool);
}
}   // namespace session_impl

}   // namespace memoria::sql

