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

// The session (docs/sql-architecture-design.md, M1): a statement's execution, cursors, COPY TO, a query's rows from a fiber.

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// work_mem (docs/sql-work-mem.md, W2): the session's, in bytes.
int64_t work_mem_bytes(const Engine& e)
{
    std::optional<int64_t> kb;
    if (auto it = e.settings.find("work_mem"); it != e.settings.end()) kb = setting_integer("work_mem", it->second);
    if (!kb) {
        if (const ParamDef* d = find_param("work_mem")) kb = setting_integer("work_mem", d->value);
    }
    return kb && *kb > 0 ? *kb * 1024 : int64_t(4) << 20;
}

// SS6d: rows [from, rows.size()) appended to a table of the session's results
// store (made at the first call), each as RowCodec's bytes.
Expected<void> rows_to_table(Storage& st, std::unique_ptr<RowTable>& t, const Rows& rows, size_t from, std::span<const SqlType> types)
{
    if (!t) {
        LOGOS_TRY(t, st.create_row_table());
    }
    const RowCodec codec(types);
    Row v(types.size());
    std::vector<std::string> enc;
    for (size_t i = from; i < rows.size();) {
        enc.clear();
        for (size_t k = 0; k < 256 && i < rows.size(); k++, i++) {
            rows.decode(i, v);
            enc.emplace_back();
            codec.encode(RowRef(v), enc.back());
        }
        LOGOS_TRY_VOID(t->append(enc.size(), [&](size_t j) {
            return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(enc[j].data()), enc[j].size());
        }));
    }
    return {};
}

// Rows [from, from + n) of a table rows_to_table() wrote, appended to `out`
// (one walk of the table).
Expected<void> table_rows(RowTable& t, uint64_t from, uint64_t n, const RowCodec& codec, Rows& out)
{
    Row v(codec.layout().types.size());
    Expected<void> res{};
    LOGOS_TRY_VOID(t.scan(from, n, [&](std::span<const uint8_t> b) {
        if (!res) return;
        codec.decode(std::string_view(reinterpret_cast<const char*>(b.data()) + 4, b.size() - 4), v);
        auto a = out.append(RowRef(v));
        if (!a) res = std::unexpected(std::move(a.error()));
    }));
    return res;
}

// A statement starts: its deadline is the earlier of the budget and
// statement_timeout; a request made before it fails it (docs/sql-interrupt.md, I3).
Expected<void> arm_interrupt(Engine& e, Ctx& ctx)
{
    ctx.interrupt = e.interrupt.get();
    auto budget = e.interrupt->budget();
    if (auto it = e.settings.find("statement_timeout"); it != e.settings.end()) {
        const auto t = timeout_of(it->second);
        if (t.count() > 0 && (budget.count() == 0 || t < budget)) budget = t;
    }
    if (budget.count() > 0) ctx.deadline = std::chrono::steady_clock::now() + budget;
    return ctx.poll_interrupt();
}

// The end of a transaction: its modes' settings dropped; a rollback's
// settings as at its BEGIN (Q-R5).
// SET LOCAL's settings put back (a transaction's, a statement's, a block's end).
void restore_locals(Engine& e)
{
    if (e.local_saved.empty() && !e.local_search_path) return;
    e.identity_stale = true;
    for (auto& [k, v]: e.local_saved) {
        if (v) e.settings[k] = std::move(*v);
        else e.settings.erase(k);
    }
    if (e.local_search_path) e.st->set_search_path(std::move(*e.local_search_path));
    e.local_saved.clear();
    e.local_search_path.reset();
}

// SET LOCAL can last: in the session's transaction, or a server's implicit block.
bool in_local_scope(const Engine& e)
{
    return e.st->in_transaction() || e.implicit_block;
}

// F6: COMMIT or ROLLBACK in a nonatomic procedure (PostgreSQL's SPI_commit,
// SPI_rollback): the statement's transaction ended as at its end (ON COMMIT's
// actions, NOTIFY's, SET LOCAL's), the cursors not of a FOR loop closed; a new
// one begun for the rest of the call.
Expected<void> EngineSession::pl_transaction(bool rollback, bool chain)
{
    (void)chain;   // the next transaction's modes are the session's defaults anyway
    auto& e = e_;
    if (!e.pl_nonatomic || e.st->in_transaction()) return sql_error("2D000", "invalid transaction termination");
    if (e.pl_subs_active > 0) {
        return sql_error("2D000", rollback ? "cannot roll back while a subtransaction is active" : "cannot commit while a subtransaction is active");
    }
    auto& st = *e.st;
    Expected<void> r;
    if (!rollback && !e.fk_defer.pending.empty()) {
        // K-R2: the deferred checks at the procedure's COMMIT.
        TextPool pool;
        const std::vector<Value> none;
        Ctx dctx{&st, pool, none, {}, {}, {}};
        dctx.session = this;
        r = fk_check_deferred(st, e.fk_defer, dctx, [](const ForeignKey&) { return true; });
    }
    e.fk_defer.clear();
    bool wrote = !e.stmt_task || e.nested_wrote;
    if (!rollback && r && wrote) r = on_commit_actions(st);
    if (!rollback && r) {
        if (auto rows = actors_before_commit(e); rows) wrote = wrote || *rows;
        else r = Unexpected(std::move(rows.error()));
    }
    const bool ok = !rollback && r;
    auto end = st.end_statement(ok, wrote);
    if (!ok || !end) forget_rolled_back(st);
    notify_at_end(e, ok && end);
    if (!in_local_scope(e)) restore_locals(e);
    if (e.cursors) {
        for (auto& [n, c]: e.cursors->by_name) {
            if (c->pinned) c->hold = true;
        }
        cursors_at_end(*e.cursors, ok && end);
    }
    e.nested_wrote = false;
    auto b = e.stmt_task ? Expected<void>{} : st.begin_statement(e.stmt_write);
    e.pl_txn_fresh = true;
    if (!r) return r;
    if (!end) return end;
    return b;
}

Expected<void> EngineSession::pl_begin(bool write, std::string_view text)
{
    if (!e_.stmt_task || !e_.pl_nonatomic) return {};
    auto& st = *e_.st;
    if (!write && !text.empty()) {
        write = calls_writing_function(st, text) || std::ranges::any_of(called_names(text), [](const auto& n) {
            return n.second == "nextval" || n.second == "setval" || n.second.contains("advisory_xact_lock");
        });
    }
    if (write) set_writer_timeouts(e_);
    return st.begin_statement(write);
}

// A CALL of a task of Reeve, or a DO of Reeve's, that may end its transactions.
bool runs_task(const Prepared& p)
{
    Engine& e = *p.engine;
    const SK k = p.stmt->kind;
    if ((k != SK::call && k != SK::do_block) || e.st->in_transaction() || e.implicit_block) return false;
    if (k == SK::do_block) return e.inner ? e.inner_as == Engine::InnerAs::task : RoutineRef(*p.stmt).fn().language == "reeve";
    // One call: an argument that calls may write before the task begins.
    const auto call = UtilRef(*p.stmt).call();
    if (!call || call->kind() != EK::func || called_names(p.stmt->text.empty() ? p.text : p.stmt->text).size() != 1) return false;
    const std::string_view name = call->op();
    const size_t dot = name.rfind('.');
    const auto all = e.st->catalog().functions(0, std::string(dot == std::string_view::npos ? name : name.substr(dot + 1)));
    return !all.empty() && std::ranges::all_of(all, [](const auto& f) { return f->kind == 'p' && f->language == "reeve"; });
}

// The writer's waits bounded by the session's lock_timeout and statement_timeout.
void set_writer_timeouts(Engine& e)
{
    auto lt = std::chrono::milliseconds(0), stt = std::chrono::milliseconds(0);
    if (auto it = e.settings.find("lock_timeout"); it != e.settings.end()) lt = timeout_of(it->second);
    if (auto it = e.settings.find("statement_timeout"); it != e.settings.end()) stt = timeout_of(it->second);
    e.st->set_lock_timeout(lt, stt);
}

void end_transaction_modes(Engine& e, bool rolled_back = false)
{
    e.identity_stale = true;
    e.txn_now = INT64_MIN;
    if (rolled_back && e.st->in_transaction()) {
        e.settings = e.txn_settings;
        e.local_saved.clear();
        e.local_search_path.reset();
    }
    else {
        restore_locals(e);
    }
    e.txn_settings.clear();
    e.sp_settings.clear();
    e.fk_defer.clear();
    e.txn_queried = false;
    e.settings.erase("transaction_isolation");
    e.settings.erase("transaction_read_only");
    e.settings.erase("transaction_deferrable");
}

// A transaction ended: a CHECKPOINT of it written now; an error then is a
// WARNING (the transaction's end done).
void checkpoint_at_end(Prepared& p)
{
    if (!std::exchange(p.engine->checkpoint_pending, false)) return;
    if (auto c = p.engine->st->save(); !c) {
        notice(p, sqlstate(c.error()), std::format("CHECKPOINT not done: {}", sql_message(c.error())), {}, "WARNING");
    }
}

// RESET ALL: every setting the session set, its user (unless `user`) and the
// transaction's modes apart (PostgreSQL's); a startup's value its default.
Expected<void> reset_all(Engine& e, bool user)
{
    std::vector<std::string> keys;
    for (const auto& [k, v]: e.settings) {
        if ((user || k != "session_authorization") && !k.starts_with("transaction_")) keys.push_back(k);
    }
    if (e.session) {
        for (const auto& [k, v]: e.session->reset_values) {
            if ((user || k != "session_authorization") && std::ranges::find(keys, k) == keys.end()) keys.push_back(k);
        }
    }
    if (std::ranges::find(keys, std::string("search_path")) == keys.end()) keys.push_back("search_path");
    for (const auto& k: keys) {
        remember_session_set(e, k, false);
        LOGOS_TRY_VOID(set_setting(e, k, {}));
    }
    return {};
}

// A statement's run, its session's activity kept around it (pg_stat_activity).
// SS6c: a producer's batch, full at 256 rows or 64 KiB.
constexpr size_t BatchRows = 256;
constexpr size_t BatchBytes = 64 * 1024;

// A cursor whose rows are still made by its query's producer.
Cursor* lazy_cursor(Engine& e, const std::string& name)
{
    if (!e.cursors) return nullptr;
    auto it = e.cursors->by_name.find(name);
    return it != e.cursors->by_name.end() && it->second->source && it->second->source->producer ? it->second.get() : nullptr;
}

// SS-L8 before `p` runs: the session's suspended producer drained, or
// stopped where its rows will not be read (its cursor closed, or ended
// with the transaction); `fetched`: p is a FETCH or MOVE of its cursor.
void settle_producer(Prepared& p, Cursor*& fetched)
{
    auto& e = *p.engine;
    Prepared& q = *e.lazy;
    const Stmt& s = *p.stmt;
    Cursor* c = q.cursor;
    if (c) {
        if (s.kind == SK::fetch && UtilRef(s).name() == c->name) {
            fetched = c;
            return;
        }
        const bool ends = (s.kind == SK::close_cursor && (UtilRef(s).name().empty() || UtilRef(s).name() == c->name)) ||
                          s.kind == SK::rollback || (s.kind == SK::commit && !c->hold);
        if (ends) {
            stop_producer(q);
            return;
        }
    }
    drain_producer(q);
    if (s.kind == SK::fetch) fetched = lazy_cursor(e, std::string(UtilRef(s).name()));
}

// A COMMIT's WITH HOLD cursors whose producer failed (drained before it,
// past what its store could take; an error of its query): the first one's
// error, the transaction aborted, so the COMMIT rolls back and fails with it
// (PostgreSQL's, whose COMMIT runs such a cursor's query; T-R3: a silent
// ROLLBACK).
void hold_cursor_errors(Prepared& p, std::optional<Error>& commit_error)
{
    auto& e = *p.engine;
    if (p.stmt->kind != SK::commit || !e.cursors || !e.st->in_transaction()) return;
    for (auto& [name, c]: e.cursors->by_name) {
        if (!c->hold || !c->source || !c->source->producer) continue;
        auto& r = *c->source->producer;
        if (!r.done || r.result) continue;
        if (!commit_error) commit_error = std::move(r.result.error());
        r.result = Expected<void>{};
    }
    if (commit_error) e.st->abort();
}

// FETCH or MOVE of a cursor whose producer is alive: its rows taken up to
// what it reaches, the statement run apart from the store's statements
// (the producer's own is open: SS-L8).
Expected<void> fetch_lazy(Prepared& p, Cursor& c)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    p.tag.clear();
    p.rows.clear();
    p.next = 0;
    p.changes = 0;
    p.run_pool.clear();
    p.notices.clear();
    p.tag_override.clear();
    Prepared& q = *c.source;
    // Its error first (it aborted the transaction: PostgreSQL's at this FETCH).
    const bool failed = q.producer->done && !q.producer->result;
    if (st.aborted() && !failed) {
        return sql_error("25P02", "current transaction is aborted, commands ignored until end of transaction block");
    }
    if (st.in_transaction()) e.txn_queried = true;
    const int64_t limit = work_mem_bytes(e);
    auto r = [&]() -> Expected<void> {
        const int64_t need = cursor_needs(c, UtilRef(s).fetch());
        while (c.base + int64_t(c.rows.size()) < need) {
            LOGOS_TRY(bool more, producer_next(q));
            if (!more) {
                stop_producer(q);
                break;
            }
            LOGOS_TRY(uint32_t n, c.rows.append(RowRef(q.current)));
            // SS6d: a SCROLL cursor's rows past work_mem moved to a table.
            if (c.scroll && n % 256 == 255 && limit > 0 && int64_t(c.rows.bytes()) > limit) {
                LOGOS_TRY_VOID(rows_to_table(st, c.table, c.rows, 0, c.types));
                c.base += int64_t(c.rows.size());
                c.rows = Rows(c.types);
            }
        }
        set_extra_float_digits(q.float_digits);
        LOGOS_TRY_VOID(fetch_cursor(p));
        // A NO SCROLL cursor keeps none of the rows it gave.
        if (!c.scroll && c.pos >= c.base + int64_t(c.rows.size())) {
            c.base += int64_t(c.rows.size());
            c.rows.clear();
        }
        return {};
    }();
    if (!q.producer) c.source.reset();   // all taken
    if (!r) {
        if (st.in_transaction()) st.abort();
        return r;
    }
    p.tag = command_tag(s, p.changes, int64_t(p.rows.size()), false);
    return {};
}

Expected<void> execute_prepared(Prepared& p)
{
    auto& e = *p.engine;
    // SS-L8: a statement's suspended producer drained before another runs
    // (its cursor's FETCH and MOVE take from it; its end stops it).
    Cursor* fetched = nullptr;
    std::optional<Error> commit_error;
    if (e.lazy && e.lazy != &p) settle_producer(p, fetched);
    else if (p.stmt->kind == SK::fetch) fetched = lazy_cursor(e, std::string(UtilRef(*p.stmt).name()));
    hold_cursor_errors(p, commit_error);
    auto& me = session_of(e);
    const int64_t start = wall_clock_tstz();
    {
        std::lock_guard lk(me.mutex);
        if (!e.st->in_transaction()) me.xact_start = start;
        me.state = SessionEntry::State::active;
        me.query = me.client_query.empty() ? p.text : me.client_query;
        me.query_start = start;
        me.state_change = start;
    }
    auto r = fetched ? fetch_lazy(p, *fetched) : execute_run(p);
    if (commit_error && r) {
        // The COMMIT rolled the aborted transaction back: its tag is not given.
        p.tag.clear();
        r = std::unexpected(std::move(*commit_error));
    }
    // A DECLAREd cursor's producer: its first rows made now, its snapshot the
    // DECLARE's (SS-L7; its error given to the FETCH that reaches it).
    if (e.pending) {
        auto q = std::move(e.pending);
        if (r) {
            start_producer(*q);
            wait_producer(*q);
        }
    }
    // A statement's own transaction: its SET LOCALs end with it.
    if (!in_local_scope(e)) restore_locals(e);
    // A transaction aborted: its settings as at its BEGIN or its innermost
    // savepoint now, not at its ROLLBACK (PostgreSQL's Abort(Sub)Transaction;
    // Q-R27: the client was told at the ROLLBACK).
    if (!r && e.st->in_transaction() && e.st->aborted()) {
        const auto& at = e.sp_settings.empty() ? e.txn_settings : e.sp_settings.back().settings;
        if (e.settings != at) {
            e.settings = at;
            e.identity_stale = true;
        }
    }
    if (e.session) {   // the run may end the session's entry's use (it stays the engine's)
        auto& m = *e.session;
        {
            std::lock_guard lk(m.mutex);
            m.state = !e.st->in_transaction() ? SessionEntry::State::idle
                    : e.st->aborted() ? SessionEntry::State::idle_in_transaction_aborted
                    : SessionEntry::State::idle_in_transaction;
            if (m.state == SessionEntry::State::idle) m.xact_start = 0;
            m.state_change = wall_clock_tstz();
        }
        if (e.identity_stale) note_identity(e, m);
    }
    return r;
}

Expected<void> execute_run(Prepared& p)
{
    auto& st = *p.engine->st;
    const SK kind = p.stmt->kind;
    p.tag.clear();
    // A client's statement: an earlier procedure's COMMIT left no fresh
    // transaction for it (K-R8).
    if (p.engine->nested_stmts == 0) p.engine->pl_txn_fresh = false;
    if (st.aborted()) {
        if (kind == SK::commit && (UtilRef(*p.stmt).object_kind().empty() || UtilRef(*p.stmt).object_kind() == "prepare")) {
            // PostgreSQL's: COMMIT of an aborted transaction rolls back
            end_transaction_modes(*p.engine, true);
            LOGOS_TRY_VOID(st.rollback());
            forget_rolled_back(st);
            notify_at_end(*p.engine, false);
            if (p.engine->cursors) cursors_at_end(*p.engine->cursors, false);
            checkpoint_at_end(p);
            p.tag = "ROLLBACK";
            return {};
        }
        if (kind != SK::rollback && kind != SK::rollback_to) {
            return sql_error("25P02", "current transaction is aborted, commands ignored until end of transaction block");
        }
    }
    // A query fixes the transaction's modes (PostgreSQL's first snapshot);
    // the statements of the transaction itself and the settings do not.
    if (st.in_transaction()) {
        switch (kind) {
            case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint: case SK::rollback_to:
            case SK::release: case SK::set: case SK::show: case SK::wait_for: case SK::set_transaction: case SK::deallocate:
            case SK::prepare: case SK::checkpoint: case SK::close_cursor: case SK::set_constraints:
            case SK::create_database: case SK::drop_database: case SK::alter_database:
                break;
            default:
                p.engine->txn_queried = true;
        }
    }
    auto r = execute_statement(p);
    // A producer's statement (SS6c) runs ahead of its rows' reader: its
    // error aborts the transaction when it is given (producer_next, a
    // COMMIT's WITH HOLD cursor), as PostgreSQL's FETCH that reaches it
    // (T-R3: the statements between failed with 25P02, no error seen).
    if (!r && kind != SK::rollback && kind != SK::commit && !p.producer) {
        st.abort();
    }
    if (r) p.tag = p.tag_override.empty() ? command_tag(*p.stmt, p.changes, int64_t(p.rows.size()) + p.streamed, false) : p.tag_override;
    return r;
}

// DECLARE: its query's rows now, kept by the session (S3).
Expected<void> declare_cursor(Prepared& p, Ctx& ctx)
{
    const UtilRef s(*p.stmt);   // B5a
    auto& e = *p.engine;
    // PostgreSQL's order (PerformCursorOpen): the transaction block, the name.
    if (!s.cursor().hold && !e.st->in_transaction()) {
        return sql_error("25P01", "DECLARE CURSOR can only be used in transaction blocks");
    }
    if (e.cursors && e.cursors->by_name.contains(s.name())) {
        return sql_error("42P03", std::format("cursor \"{}\" already exists", s.name()));
    }
    if (s.cursor().binary) return sql_error("0A000", "binary cursors are not supported (a protocol's binary results are its Bind's formats)");
    auto c = std::make_unique<Cursor>();
    c->name = s.name();
    c->statement = p.stmt->text;
    c->names = p.plan->names;
    c->types = p.plan->types;
    c->rows = Rows(p.plan->types);
    // SS6c: its query a statement of its own, bound again with the DECLARE's
    // parameters; its producer started when the DECLARE ends (execute_prepared()),
    // its rows made as FETCH takes them.
    auto q = std::make_shared<Prepared>();
    q->engine = &e;
    auto qs = std::make_shared<Stmt>();
    qs->kind = SK::select;
    qs->item = p.stmt->item;   // B6c: the DECLARE's, its query read by statement_query()
    qs->text = p.stmt->text;
    q->stmt = std::move(qs);
    q->text = p.stmt->text;
    q->declared = p.param_types;
    LOGOS_TRY_VOID(bind(*q));
    for (const auto& v: p.params) q->params.push_back(own(v, q->param_pool));
    LOGOS_TRY_VOID(settle_params(*q));
    q->executed = true;
    q->cursor = c.get();
    c->source = q;
    e.pending = std::move(q);
    c->hold = s.cursor().hold;
    c->scroll = s.cursor().scroll >= 0;
    c->in_txn = e.st->in_transaction();
    (void)ctx;
    c->created = int64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count()) +
                 UNIX_EPOCH_DAYS * USECS_PER_DAY;   // a timestamptz, as now()
    if (!e.cursors) e.cursors = std::make_shared<Cursors>();
    c->seq = e.cursors->next_seq++;
    e.cursors->by_name.emplace(s.name(), std::move(c));
    return {};
}

// FETCH: the rows of the move as its result; MOVE: their count.
Expected<void> fetch_cursor(Prepared& p)
{
    const UtilRef s(*p.stmt);   // B5a
    LOGOS_TRY(Cursor* c, find_cursor(*p.engine, s.name()));
    LOGOS_TRY(auto rows, cursor_fetch(*c, s.fetch()));
    if (s.fetch().move) {
        p.changes = int64_t(rows.size());
        return {};
    }
    // The cursor's columns now (one closed and declared again since the prepare may differ).
    p.names = c->names;
    p.types = c->types;
    p.rows = Rows(c->types);
    return cursor_rows(*c, rows, p.rows);
}

// The cursor's rows at those positions (cursor_fetch's) into `out`.
Expected<void> cursor_rows(Cursor& c0, const std::vector<size_t>& rows, Rows& out)
{
    Cursor* c = &c0;
    Row values;
    values.resize(c->types.size());
    // SS6d: the rows in its table read by one walk over their range (the
    // rows a FETCH gives are consecutive, forward or backward).
    Rows tabled;
    size_t lo = SIZE_MAX, hi = 0;
    for (size_t i: rows) {
        if (int64_t(i) < c->base) {
            lo = std::min(lo, i);
            hi = std::max(hi, i);
        }
    }
    if (lo != SIZE_MAX) {
        tabled = Rows(c->types);
        LOGOS_TRY_VOID(table_rows(*c->table, lo, hi - lo + 1, RowCodec(c->types), tabled));
    }
    for (size_t i: rows) {
        if (int64_t(i) < c->base) {
            tabled.decode(i - lo, values);
            LOGOS_TRY(uint32_t n, out.append(RowRef(values)));
            (void)n;
            continue;
        }
        c->rows.decode(i - size_t(c->base), values);
        LOGOS_TRY(uint32_t n, out.append(RowRef(values)));
        (void)n;
    }
    return {};
}

// PREPARE: the statement bound now (its errors are PREPARE's), kept by the
// session until DEALLOCATE; not undone by a rollback (PostgreSQL's).
// A statement re-planned (the catalog changed since its bind). One of a
// fixed result whose columns' types change is PostgreSQL's "cached plan must
// not change result type", at each run until it is prepared again (Q-R16:
// rows of the new shape under the client's old description).
// A statement prepared with its result's description: a re-plan that
// changes its columns' types or names is 0A000 (Q-R16; Q-R38: names, and a
// DML statement's RETURNING, which ran with the new columns).
Expected<void> check_shape(Prepared& p)
{
    if (!p.fixed_shape) return {};
    if (p.shape.empty() && p.shape_names.empty()) {
        p.shape = p.types;
        p.shape_names = p.names;
    }
    else if (p.types != p.shape || p.names != p.shape_names) {
        p.version = 0;
        return sql_error("0A000", "cached plan must not change result type");
    }
    return {};
}

Expected<void> rebind(Prepared& p)
{
    LOGOS_TRY_VOID(bind(p));
    if (p.stmt->kind == SK::select) {
        LOGOS_TRY_VOID(check_shape(p));
    }
    return {};
}

Expected<void> prepare_named(Prepared& p)
{
    const UtilRef s(*p.stmt);   // B5a
    auto& e = *p.engine;
    if (e.prepared && e.prepared->by_name.contains(s.name())) {
        return sql_error("42P05", std::format("prepared statement \"{}\" already exists", s.name()));
    }
    auto t = std::make_shared<Prepared>();
    t->engine = p.engine;
    t->stmt = inner_of(*p.stmt);   // B6d: the item's
    t->text = p.stmt->text;
    for (const auto& n: s.types().values()) {
        LOGOS_TRY(auto type, type_named(n, &p.engine->st->catalog()));
        t->declared.push_back(type);
    }
    t->fixed_shape = true;
    LOGOS_TRY_VOID(rebind(*t));
    describe_dml(*t);   // a DML statement's RETURNING fixed now, as PostgreSQL's resultDesc (Q-R38)
    if (!e.prepared) e.prepared = std::make_shared<NamedStatements>();
    e.prepared->by_name.emplace(s.name(), NamedStatement{std::move(t), true});
    return {};
}

// EXECUTE: its arguments' values the statement's parameters, its run this
// statement's (rows, changes, tag, notices).
// COPY TO (copyto.c): its statement run, each row in the format to the
// stream, in chunks of 64 KiB.
Expected<void> run_copy_to(Prepared& p)
{
    auto& st = *p.engine->st;
    // Its columns and query are the catalog's now (Q-R21: a prepared COPY TO
    // kept those of its Parse after ALTER TABLE).
    if (p.version != st.version()) {
        LOGOS_TRY_VOID(rebind(p));
    }
    std::shared_ptr<CopyFile> file;
    if (!CopyRef(*p.stmt).stdio()) {
        LOGOS_TRY_VOID(open_copy_file(p, false, file));
    }
    struct Unset {
        Prepared& p;
        bool on;
        ~Unset()
        {
            if (on) p.copy_io.out = {};
        }
    } unset{p, bool(file)};
    if (!p.copy_io.out) {
        return sql_error("0A000", "COPY TO STDOUT needs a stream: the client gave none (Statement::copy_streams)");
    }
    auto& t = *p.copy_inner;
    if (t.version != st.version()) {
        LOGOS_TRY_VOID(rebind(t));
    }
    LOGOS_TRY_VOID(check_perms(*p.engine, t.perms, bool(inner_of(*p.stmt))));   // G7b2: its query's (G16: a table's RLS after)
    t.params.clear();

    const auto& o = p.copy_opts;
    const size_t n = p.copy_names.size();
    std::vector<bool> forced(n, o.force_quote_all);
    for (const auto& name: o.force_quote) {
        forced[size_t(std::ranges::find(p.copy_names, name) - p.copy_names.begin())] = true;
    }
    // One chunk a row, as copyto.c's CopyData messages (the protocol: "the
    // backend's messages correspond to single data rows"; psycopg reads them
    // so): a header line, FORCE_ARRAY's brackets each one; binary's header goes
    // with the first row, its trailer alone.
    std::string buf;
    auto flush = [&]() -> Expected<void> {
        if (buf.empty()) return {};
        {
            StackSuspend suspend;   // the client's stream may switch fibers
            LOGOS_TRY_VOID(p.copy_io.out(buf));
        }
        buf.clear();
        return {};
    };
    if (o.header == 1) {
        for (size_t i = 0; i < n; i++) {
            if (i) buf += o.delim;
            if (o.format == CopyFormat::csv) copy_out_csv(buf, p.copy_names[i], o, false, n == 1);
            else copy_out_text(buf, p.copy_names[i], o.delim);
        }
        buf += '\n';
        LOGOS_TRY_VOID(flush());
    }
    if (o.format == CopyFormat::json && o.force_array) {
        buf += "[\n";
        LOGOS_TRY_VOID(flush());
    }
    const bool binary = o.format == CopyFormat::binary;
    if (binary) {
        // copyto.c's: the signature, the flags, the header extension's length.
        buf.append("PGCOPY\n\377\r\n\0", 11);
        put_be(buf, 0, 4);
        put_be(buf, 0, 4);
    }
    // A row as the query makes it (X-R2: the query ran whole first, its rows
    // kept, before the first was sent: 256 MiB for 3M rows a client did not
    // read; docs/sql-streaming-results.md).
    int64_t count = 0;
    auto emit = [&](RowRef row) -> Expected<void> {
        if (binary) {
            put_be(buf, uint16_t(n), 2);
            for (size_t i = 0; i < n; i++) {
                if (row[i].null) {
                    put_be(buf, uint32_t(-1), 4);
                    continue;
                }
                auto b = to_binary(row[i]);
                if (!b) {
                    return sql_error("42883", std::format("no binary output function available for type {}", type_name(t.types[i])));
                }
                put_be(buf, uint32_t(b->size()), 4);
                buf += *b;
            }
            count++;
            return flush();
        }
        if (o.format == CopyFormat::json) {
            if (o.force_array) buf += count ? ',' : ' ';
            buf += '{';
            for (size_t i = 0; i < n; i++) {
                if (i) buf += ',';
                json_escape(buf, p.copy_names[i]);
                buf += ':';
                LOGOS_TRY_VOID(json_text_of(buf, row[i], t.types[i]));
            }
            buf += '}';
        }
        else {
            for (size_t i = 0; i < n; i++) {
                if (i) buf += o.delim;
                if (row[i].null) {
                    buf += o.null_print;
                    continue;
                }
                LOGOS_TRY(const auto text, text_of(row[i]));
                if (o.format == CopyFormat::csv) copy_out_csv(buf, text, o, forced[i], n == 1);
                else copy_out_text(buf, text, o.delim);
            }
        }
        buf += '\n';
        count++;
        return flush();
    };
    Statement::RowSink rows = [&]() -> Expected<void> { return emit(t.current); };
    t.sink = &rows;
    t.streamed = 0;
    auto r = execute_run(t);
    t.sink = nullptr;
    p.notices = std::move(t.notices);
    t.notices.clear();
    LOGOS_TRY_VOID(std::move(r));
    // A query whose rows were kept (not a SELECT's).
    Row row(t.types.size());
    for (size_t k = 0; k < t.rows.size(); k++) {
        t.rows.decode(k, row);
        LOGOS_TRY_VOID(emit(row));
    }
    if (o.format == CopyFormat::json && o.force_array) buf += "]\n";
    if (binary) put_be(buf, uint16_t(-1), 2);   // the trailer
    LOGOS_TRY_VOID(flush());
    t.rows.clear();
    p.changes = count;
    return {};
}

Expected<void> execute_named(Prepared& p)
{
    auto& st = *p.engine->st;
    LOGOS_TRY(auto target, find_prepared(*p.engine, UtilRef(*p.stmt).name()));
    if (p.exec_target != target || p.version != st.version()) {
        LOGOS_TRY_VOID(bind(p));
        LOGOS_TRY_VOID(settle_params(p));
    }
    if (p.params.size() < p.param_types.size()) {
        p.params.resize(p.param_types.size());
        for (size_t i = 0; i < p.param_types.size(); i++) {
            if (p.params[i].type == TypeId::unknown) p.params[i] = Value::null_of(p.param_types[i].id);
        }
    }
    return run_exec_target(p, *target, p.exec_args);
}

// EXECUTE's target run with `args`' values (CREATE TABLE AS EXECUTE's too):
// its rows, columns, count and tag p's.
Expected<void> run_exec_target(Prepared& p, Prepared& t, std::span<const BExprP> args)
{
    auto& st = *p.engine->st;
    t.params.clear();
    t.param_pool.clear();
    {
        Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
        EngineSession session(*p.engine);
        ctx.session = &session;
        ctx.notices = &t.notices;
        for (const auto& a: args) {
            LOGOS_TRY(Value v, eval(*a, RowRef{}, ctx));
            if (!v.null && has_bytes(v.type)) v.s = t.param_pool.keep(std::string(v.s));
            t.params.push_back(v);
        }
    }
    // The target re-planned since (DDL): its arguments to its parameters'
    // types now (Q-R10).
    if (t.version != st.version()) {
        LOGOS_TRY_VOID(rebind(t));
    }
    LOGOS_TRY_VOID(settle_params(t));
    // changes_of: its rows go on as they come, there is no end to keep them for.
    if (t.listens && !p.sink) return sql_error("0A000", "EXECUTE of changes_of needs a client that takes its rows as they come");
    const Statement::RowSink pass = [&]() -> Expected<void> {
        p.current = t.current;
        return (*p.sink)();
    };
    if (t.listens) {
        t.sink = &pass;
        t.streamed = 0;
    }
    auto r = execute_prepared(t);
    if (t.listens) t.sink = nullptr;
    // N-R4: after the EXECUTE's own (its arguments' parse analysis).
    std::ranges::move(t.notices, std::back_inserter(p.notices));
    t.notices.clear();
    LOGOS_TRY_VOID(std::move(r));
    p.names = t.names;
    p.types = t.types;
    p.rows = std::move(t.rows);
    t.rows.clear();
    p.changes = t.changes;
    p.tag_override = t.tag;
    return {};
}

// A statement that writes: refused in a READ ONLY transaction.
// The statements that may change the store: a writer for them (P0.1), their
// branch committed; the others read the committed snapshot.
bool may_write(SK k)
{
    switch (k) {
        case SK::select: case SK::explain: case SK::show: case SK::wait_for: case SK::declare_cursor: case SK::fetch:
        case SK::maintenance: case SK::begin: case SK::commit: case SK::rollback: case SK::savepoint:
        case SK::rollback_to: case SK::release: case SK::set: case SK::checkpoint: case SK::deallocate:
        case SK::prepare: case SK::close_cursor: case SK::set_transaction: case SK::set_constraints: case SK::listen:
        case SK::unlisten: case SK::notify: case SK::lock_table:
        case SK::create_database: case SK::drop_database: case SK::alter_database:   // the server's
            return false;
        default:
            return true;
    }
}

// Of roles, or of databases' attributes: the cluster's when there is one.
bool of_cluster(const Stmt& s)
{
    switch (s.kind) {
        case SK::create_role: case SK::alter_role: case SK::drop_role: case SK::grant_role: case SK::revoke_role: case SK::reassign_owned:
        case SK::drop_owned:
            return true;
        case SK::alter_database: return NamedRef(s).alter_op() == "set" || NamedRef(s).alter_op() == "options";
        case SK::alter_owner: return NamedRef(s).object_kind() == "database";
        case SK::comment_on: return AttachedRef(s).object_kind() == "role";
        case SK::grant_priv: case SK::revoke_priv: return GrantRef(s).object_kind() == "database";
        default: return false;
    }
}

bool writes(SK k)
{
    switch (k) {
        case SK::create_role: case SK::alter_role: case SK::drop_role: case SK::grant_role: case SK::revoke_role:
        case SK::alter_owner: case SK::reassign_owned: case SK::drop_owned:
        case SK::grant_priv: case SK::revoke_priv: case SK::alter_default_privs: case SK::comment_on: case SK::refresh_matview:
        case SK::insert: case SK::update: case SK::delete_: case SK::merge: case SK::create_table: case SK::drop_table:
        case SK::create_index: case SK::drop_index: case SK::create_view: case SK::drop_view: case SK::truncate:
        case SK::rename: case SK::alter_table: case SK::create_schema: case SK::drop_schema:
        case SK::create_sequence: case SK::alter_sequence: case SK::drop_sequence:
        case SK::create_function: case SK::drop_function: case SK::alter_function:
        case SK::create_trigger: case SK::drop_trigger: case SK::alter_trigger:
        case SK::create_type: case SK::alter_type: case SK::drop_type:
        case SK::collation:   // G15
        case SK::text_search: // FTS3
        case SK::extension:   // E1
        case SK::server: case SK::user_mapping:   // SV1
        case SK::policy:      // G16
        case SK::alter_view_opts:   // H-R5
            return true;
        default:
            return false;
    }
}

// SS2b (docs/session-store-design.md): the statement writes the session's
// temporary relations only, so it does not take the database's writer (it
// waits for no other session's transaction). Decided by its names; a
// statement this does not recognize takes the writer, as any other.
bool temp_only(const Storage& st, const Stmt& s, bool writes_sequences)
{
    if (writes_sequences || !st.catalog().temp()) return false;
    // F5: a temporary table with triggers is not: its functions may write the database's.
    auto temp_rel = [&](const std::string& schema, const std::string& name) {
        const auto key = st.catalog().resolve(schema, name);
        if (key.empty() || !st.catalog().temporary(key)) return false;
        auto t = st.catalog().table(key);
        return !t || t->triggers.empty();
    };
    auto own_schema = [&](std::string_view schema, bool temp) {
        return temp || schema == "pg_temp" || (!schema.empty() && st.catalog().temp() && schema == st.catalog().temp()->name);
    };
    switch (s.kind) {
        case SK::insert: case SK::update: case SK::delete_: case SK::merge: {
            const DmlRef d(s);
            return temp_rel(std::string(d.schema()), std::string(d.name()));
        }
        case SK::alter_table:   // B5g3
            return temp_rel(std::string(AlterRef(s).schema()), std::string(AlterRef(s).name()));
        case SK::rename: case SK::alter_sequence:   // B5b
            return temp_rel(std::string(NamedRef(s).schema()), std::string(NamedRef(s).name()));
        case SK::copy:
            return CopyRef(s).from() && temp_rel(std::string(CopyRef(s).schema()), std::string(CopyRef(s).name()));
        case SK::create_index:   // B5f
            return temp_rel(std::string(IndexRef(s).table_schema()), std::string(IndexRef(s).table()));
        case SK::create_table:   // B5g2
            return own_schema(CreateTableRef(s).schema(), CreateTableRef(s).temp());
        case SK::create_view:   // B5g1
            return own_schema(ViewRef(s).schema(), ViewRef(s).temp());
        case SK::create_sequence:   // B5b
            return own_schema(NamedRef(s).schema(), NamedRef(s).temp());
        case SK::truncate: {   // B5a
            const UtilRef u(s);
            if (u.names().empty()) return false;
            for (size_t i = 0; i < u.names().size(); i++) {
                if (!temp_rel(i < u.schemas().size() ? std::string(u.schemas()[i]) : std::string(), std::string(u.names()[i]))) return false;
            }
            return true;
        }
        case SK::drop_table: case SK::drop_view: case SK::drop_sequence: case SK::drop_index: {   // B5b
            const NamedRef d(s);
            if (d.names().empty()) return false;
            for (size_t i = 0; i < d.names().size(); i++) {
                if (!temp_rel(i < d.schemas().size() ? std::string(d.schemas()[i]) : std::string(), std::string(d.names()[i]))) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

// PostgreSQL's name of a writing statement in "cannot execute ... in a read-only transaction".
std::string write_word(const Stmt& s)
{
    switch (s.kind) {
        case SK::insert: return "INSERT";
        case SK::update: return "UPDATE";
        case SK::delete_: return "DELETE";
        case SK::merge: return "MERGE";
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
        case SK::create_table:   // B5g2
            return CreateTableRef(s).matview() ? "CREATE MATERIALIZED VIEW" : statement_query(s) || !CreateTableRef(s).exec_name().empty() ? "CREATE TABLE AS" : "CREATE TABLE";
        case SK::drop_table: return NamedRef(s).matview() ? "DROP MATERIALIZED VIEW" : "DROP TABLE";
        case SK::refresh_matview: return "REFRESH MATERIALIZED VIEW";
        case SK::create_index: return "CREATE INDEX";
        case SK::drop_index: return "DROP INDEX";
        case SK::create_view: return "CREATE VIEW";
        case SK::drop_view: return "DROP VIEW";
        case SK::truncate: return "TRUNCATE TABLE";
        case SK::create_schema: return "CREATE SCHEMA";
        case SK::drop_schema: return "DROP SCHEMA";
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
        case SK::rename: return NamedRef(s).object_kind() == "materialized view" ? "ALTER MATERIALIZED VIEW" : "ALTER TABLE";
        case SK::alter_table: return AlterRef(s).matview() ? "ALTER MATERIALIZED VIEW" : AlterRef(s).of_view() ? "ALTER VIEW" : "ALTER TABLE";   // B5g3
        default: return "ALTER TABLE";
    }
}

// A transaction's modes (BEGIN's, SET TRANSACTION's): the settings
// transaction_isolation, transaction_read_only, transaction_deferrable for
// the transaction; dropped at its end.
Expected<void> set_transaction_modes(Engine& e, const std::vector<std::string>& modes)
{
    for (const auto& m: modes) {
        const auto eq = m.find('=');
        LOGOS_TRY_VOID(set_setting(e, m.substr(0, eq), {m.substr(eq + 1)}));
    }
    return {};
}

// ANALYZE, VACUUM, REINDEX (a statement's or a PL/pgSQL function's, PB5):
// the relations' checks; the engine keeps no statistics, no dead rows.
// X2 (docs/sql-fts-extensions-design.md 8): SET TRANSACTION SNAPSHOT 'id',
// PostgreSQL's ExecSetVariableStmt and ImportSnapshot in their order.
Expected<void> set_transaction_snapshot(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    if (e.fn_depth == 0 && !st.in_transaction()) {
        notice(p, "25P01", "SET TRANSACTION can only be used in transaction blocks", {}, "WARNING");
    }
    if (e.fn_depth > 0 || e.txn_queried || st.in_subtransaction()) {
        return sql_error("25001", "SET TRANSACTION SNAPSHOT must be called before any query");
    }
    LOGOS_TRY(auto iso, show_setting(e, "transaction_isolation"));
    if (iso != "repeatable read" && iso != "serializable") {
        return sql_error("0A000", "a snapshot-importing transaction must have isolation level SERIALIZABLE or REPEATABLE READ");
    }
    LOGOS_TRY(auto ro, show_setting(e, "transaction_read_only"));
    LOGOS_TRY_VOID(st.import_snapshot(std::string(UtilRef(*p.stmt).target()), iso == "serializable", ro == "on"));
    // The transaction's snapshot is set: its modes are fixed (FirstSnapshotSet).
    if (st.in_transaction()) e.txn_queried = true;
    return {};
}

Expected<void> run_maintenance(Prepared& p)
{
    auto& st = *p.engine->st;
    const UtilRef s(*p.stmt);   // B5a
    // CL8: PostgreSQL 17's MAINTAIN (the table's, its owner's, or
    // pg_maintain's): VACUUM and ANALYZE skip a table without it (a
    // WARNING), REINDEX fails; REINDEX SCHEMA the schema's owner's or
    // pg_maintain's.
    const bool reindex = s.object_kind() == "reindex";
    const bool checks = st.catalog().has_roles();
    if (reindex) {
        // PB5 (docs/sql-pgboss-design.md): ExecReindex's checks; nothing
        // is rebuilt (an index is its table's always).
        if (!s.values().empty()) {
            const auto& b = s.values()[0];
            const auto eq = b.find('=');
            if (eq != std::string::npos) {
                return sql_error_at("42601", std::format("{} requires a Boolean value", b.substr(1, eq - 1)), s.reloptions_pos());
            }
            return sql_error_at("42601", std::format("unrecognized REINDEX option \"{}\"", b.substr(1)), s.reloptions_pos());
        }
        auto top_level = [&](std::string_view what) -> Expected<void> {   // PreventInTransactionBlock
            if (st.in_block()) return sql_error("25001", std::format("{} cannot run inside a transaction block", what));
            if (p.engine->fn_depth > 0) return sql_error("25001", std::format("{} cannot be executed from a function or procedure", what));
            return {};
        };
        if (s.concurrently()) { LOGOS_TRY_VOID(top_level("REINDEX CONCURRENTLY")); }
        if (s.target() == "schema" || s.target() == "database" || s.target() == "system") {
            std::string word = s.target();
            for (auto& ch: word) ch = char(std::toupper(uint8_t(ch)));
            LOGOS_TRY_VOID(top_level("REINDEX " + word));
        }
        if (s.target() == "system" && s.concurrently()) return sql_error("0A000", "cannot reindex system catalogs concurrently");
        if ((s.target() == "database" || s.target() == "system") && !s.name().empty() && s.name() != database_name(st)) {
            return sql_error("0A000", "can only reindex the currently open database");
        }
        if (s.target() == "schema" && !st.catalog().schema_oid(s.name())) {
            return sql_error("3F000", std::format("schema \"{}\" does not exist", s.name()));
        }
        if (s.target() == "schema" && s.concurrently() && (s.name() == "pg_catalog" || s.name() == "information_schema")) {
            notice(p, "01000", "cannot reindex system catalogs concurrently, skipping all", {}, "WARNING");
            return {};
        }
    }
    const char* none_msg = s.concurrently() ? "table \"{}\" has no indexes that can be reindexed concurrently"
                                          : "table \"{}\" has no indexes to reindex";
    if (reindex && s.target() == "schema" && checks) {
        auto o = st.catalog().schema_oid(s.name());
        if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", s.name()));
        if (!has_privs_of(st, current_who(*p.engine), PgMaintain)) {
            LOGOS_TRY_VOID(must_own(*p.engine, *o, "schema", s.name()));
        }
    }
    for (size_t i = 0; i < s.names().size(); i++) {
        // H-R15: a qualified name's schema USAGE first (RangeVarGetRelidExtended's
        // LookupExplicitNamespace): pg_maintain's MAINTAIN reached a schema it
        // can not use.
        LOGOS_TRY_VOID(schema_usage(*p.engine, s.schemas()[i]));
        const auto key = st.catalog().resolve(s.schemas()[i], s.names()[i]);
        if (key.empty() && reindex && s.target() == "index") {
            // PB5: a key's index (a PRIMARY KEY's, a UNIQUE constraint's).
            if (auto [kt, ku] = key_index_named(st, s.schemas()[i], s.names()[i]); ku) {
                if (checks) {
                    LOGOS_TRY_VOID(check_any(*p.engine, kt->oid, 'r', priv::maintain, "index", s.names()[i]));
                }
                continue;
            }
        }
        if (key.empty()) {
            return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schemas()[i], s.names()[i])));
        }
        auto t = st.catalog().table(key);
        if (reindex && (s.target() == "index" || s.target() == "table")) {
            // N-R8: the lookup callbacks' kinds (RangeVarCallbackForReindexIndex, ReindexTable's).
            const bool index = !t && std::ranges::any_of(st.catalog().contents().indexes, [&](const Index* ix) { return rel_key(ix->schema, ix->name) == key; });
            if (s.target() == "index" && !index && !st.catalog().external(key)) {
                return sql_error("42809", std::format("\"{}\" is not an index", s.names()[i]));
            }
            if (s.target() == "table" && !t && (index || st.catalog().view(key))) {
                return sql_error("42809", std::format("\"{}\" is not a table or materialized view", s.names()[i]));
            }
        }
        if (reindex && s.concurrently() && !t && st.catalog().external(key)) {   // a catalog's relation
            return sql_error("0A000", "cannot reindex system catalogs concurrently");
        }
        if (!checks) {
            if (reindex && s.target() == "table" && t
                && std::ranges::none_of(st.catalog().contents().indexes, [&](const Index* ix) { return ix->table == key; })) {
                notice(p, "00000", std::vformat(none_msg, std::make_format_args(t->name)));
            }
            continue;
        }
        const char* what = "table";
        if (!t && reindex && s.target() == "index") {
            for (const Index* ix: st.catalog().contents().indexes) {
                if (rel_key(ix->schema, ix->name) == key) {
                    t = st.catalog().table(ix->table);
                    what = "index";
                    break;
                }
            }
        }
        if (!t) continue;
        auto ok = check_any(*p.engine, t->oid, 'r', priv::maintain, what, s.names()[i]);
        if (ok) {
            if (reindex && s.target() == "table"
                && std::ranges::none_of(st.catalog().contents().indexes, [&](const Index* ix) { return ix->table == key; })) {
                notice(p, "00000", std::vformat(none_msg, std::make_format_args(t->name)));
            }
            continue;
        }
        if (reindex) return ok;
        notice(p, "42501", std::format("permission denied to {} \"{}\", skipping it", s.object_kind(), s.names()[i]), {}, "WARNING");
    }
    return {};
}

// BEGIN: before the statement's start.
Expected<void> control_begin(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (st.in_transaction()) {
        notice(p, "25001", "there is already a transaction in progress", {}, "WARNING");
        return {};
    }
    if (st.stands_by() && std::ranges::contains(s.values(), std::string_view("transaction_read_only=off"))) {
        return sql_error("0A000", "cannot set transaction read-write mode during recovery");
    }
    end_transaction_modes(*p.engine);
    LOGOS_TRY_VOID(st.begin());
    p.engine->txn_settings = p.engine->settings;
    LOGOS_TRY_VOID(set_transaction_modes(*p.engine, s.values().strings()));
    // CC7 (docs/msqld-concurrency-design.md): READ WRITE said is a
    // writer's transaction, the branch's writer taken now (one
    // snapshot, the head's); a plain BEGIN takes it at its first write.
    if (std::ranges::contains(s.values(), std::string_view("transaction_read_only=off"))) {
        set_writer_timeouts(*p.engine);
        auto w = st.begin_statement(true);
        if (!w) {
            // Not begun: the session as before the BEGIN.
            (void)st.rollback();
            end_transaction_modes(*p.engine, true);
            return w;
        }
    }
    return {};
}

// SET TRANSACTION: before the statement's start.
Expected<void> control_set_transaction(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (s.object_kind() == "snapshot") return set_transaction_snapshot(p);
    if (s.or_replace()) {
        // SET SESSION CHARACTERISTICS AS TRANSACTION: the defaults.
        for (const auto& m: s.values()) {
            const auto eq = m.find('=');
            if (m.starts_with("transaction_deferrable")) continue;
            LOGOS_TRY_VOID(set_setting(*p.engine, "default_" + std::string(m.substr(0, eq)), {std::string(m.substr(eq + 1))}));
        }
        return {};
    }
    if (!st.in_transaction()) {
        notice(p, "25P01", "SET TRANSACTION can only be used in transaction blocks", {}, "WARNING");
        return {};
    }
    return set_transaction_modes(*p.engine, s.values().strings());
}

// CHECKPOINT: before the statement's start.
Expected<void> control_checkpoint(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    // CL7: a superuser's or pg_checkpoint's member's (ExecCheckpoint's).
    if (st.catalog().has_roles() && !has_privs_of(st, current_who(*p.engine), PgCheckpoint)) {
        return sql_error_detail_hint("42501", "permission denied to execute CHECKPOINT command",
                                     "Only roles with privileges of the \"pg_checkpoint\" role may execute this command.", "");
    }
    if (st.in_transaction()) {
        p.engine->checkpoint_pending = true;
        return {};
    }
    return st.save();
}

// COMMIT, ROLLBACK: before the statement's start.
Expected<void> control_commit(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (p.stmt->kind == SK::commit && (s.object_kind() == "commit" || s.object_kind() == "rollback")) {
        // COMMIT PREPARED, ROLLBACK PREPARED: no transaction is prepared here.
        if (st.in_transaction()) {
            return sql_error("25001", std::format("{} PREPARED cannot run inside a transaction block",
                                                  s.object_kind() == "commit" ? "COMMIT" : "ROLLBACK"));
        }
        return sql_error("42704", std::format("prepared transaction with identifier \"{}\" does not exist", s.target()));
    }
    if (!st.in_transaction()) {
        notice(p, "25P01", "there is no transaction in progress", {}, "WARNING");
        return {};
    }
    if (p.stmt->kind == SK::commit && s.object_kind() == "prepare") {
        // PREPARE TRANSACTION (PostgreSQL's with max_prepared_transactions
        // = 0): refused, its transaction rolled back. A transaction of
        // temporary objects first (XACT_FLAGS_ACCESSEDTEMPNAMESPACE).
        // Its deferred checks first (PrepareTransaction's AfterTriggerFireDeferred).
        Ctx dctx{&st, p.run_pool, p.params, {}, {}, {}};
        EngineSession dsession(*p.engine);
        dctx.session = &dsession;
        auto deferred = fk_check_deferred(st, p.engine->fk_defer, dctx, [](const ForeignKey&) { return true; });
        auto err = !deferred ? Unexpected(std::move(deferred.error()))
            : st.temp_touched()
            ? sql_error("0A000", "cannot PREPARE a transaction that has operated on temporary objects")
            : sql_error_detail_hint("55000", "prepared transactions are disabled", "",
                                    "Set \"max_prepared_transactions\" to a nonzero value.");
        end_transaction_modes(*p.engine, true);
        (void)st.rollback();
        forget_rolled_back(st);
        notify_at_end(*p.engine, false);
        if (p.engine->cursors) cursors_at_end(*p.engine->cursors, false);
        return err;
    }
    {
        if (p.stmt->kind == SK::commit) {
            // FK3: the deferred checks, then ON COMMIT's actions.
            Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
            EngineSession session(*p.engine);
            ctx.session = &session;
            auto a = fk_check_deferred(st, p.engine->fk_defer, ctx, [](const ForeignKey&) { return true; });
            if (a) a = on_commit_actions(st);
            if (a) {
                if (auto rows = actors_before_commit(*p.engine); !rows) a = Unexpected(std::move(rows.error()));
                else if (*rows) st.mark_written();
            }
            if (!a) {
                // PostgreSQL's: an error at the commit rolls it back.
                end_transaction_modes(*p.engine, true);
                (void)st.rollback();
                forget_rolled_back(st);
                notify_at_end(*p.engine, false);
                return a;
            }
        }
        end_transaction_modes(*p.engine, p.stmt->kind == SK::rollback);
        auto r = p.stmt->kind == SK::commit ? st.commit() : st.rollback();
        if (p.stmt->kind == SK::rollback || !r) forget_rolled_back(st);
        notify_at_end(*p.engine, p.stmt->kind == SK::commit && r);
        if (p.engine->cursors) cursors_at_end(*p.engine->cursors, r && p.stmt->kind == SK::commit);
        if (r) checkpoint_at_end(p);
        return r;
    }
}

// CLOSE CURSOR: before the statement's start.
Expected<void> control_close_cursor(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (s.name().empty()) {
        if (p.engine->cursors) p.engine->cursors->by_name.clear();
        return {};
    }
    if (!p.engine->cursors || !p.engine->cursors->by_name.erase(s.name())) {
        return sql_error("34000", std::format("cursor \"{}\" does not exist", s.name()));
    }
    return {};
}

// LISTEN, UNLISTEN, NOTIFY: before the statement's start.
Expected<void> control_notify(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (p.stmt->kind == SK::notify) {
        LOGOS_TRY_VOID(queue_notify(*p.engine, s.name(), s.values().empty() ? std::string_view{} : std::string_view(s.values()[0])));
        if (!st.in_transaction()) notify_at_end(*p.engine, true);
        return {};
    }
    // A session here would hear of nothing.
    if (p.stmt->kind == SK::listen && st.stands_by()) return st.standby_error("execute LISTEN");
    session_of(*p.engine);
    p.engine->listens.emplace_back(p.stmt->kind == SK::listen ? 'l' : 'u', s.name());
    if (!st.in_transaction()) notify_at_end(*p.engine, true);
    return {};
}

Expected<void> wait_for_fresh(Engine& e)
{
    if (!e.domains || !e.domains->fresh) return {};
    const std::vector<Value> none;
    TextPool pool;
    Ctx ctx{e.st.get(), pool, none, {}, {}, {}};
    LOGOS_TRY_VOID(arm_interrupt(e, ctx));
    while (true) {
        LOGOS_TRY(const bool reached, e.domains->fresh(ctx.deadline, [interrupt = ctx.interrupt] { return interrupt->requested(); }));   // on another thread
        LOGOS_TRY_VOID(ctx.poll_interrupt());
        if (reached) return {};
    }
}

// WAIT FOR LSN (docs/replica-reads-design.md, 6): till what the next statement sees has all up to the place.
Expected<void> wait_for_place(Prepared& p)
{
    Engine& e = *p.engine;
    const UtilRef s(*p.stmt);
    LOGOS_TRY(const Value to, parse_value(std::string_view(s.name()), SqlType{TypeId::pg_lsn}, p.run_pool));
    std::chrono::milliseconds timeout{};
    bool throws = true;
    std::set<std::string, std::less<>> seen;
    for (const TextRef o: s.values()) {
        const std::string_view all(o);
        const std::string name(all.substr(0, all.find('=')));
        const std::string v(all.substr(name.size() + 1));
        if (!seen.insert(name).second) return sql_error("42601", "conflicting or redundant options");
        if (name == "timeout") {
            timeout = timeout_of(v);
            if (!timeout.count() && v.find_first_not_of("0") != std::string::npos) return sql_error("22023", std::format("invalid timeout value: \"{}\"", v));
        }
        else if (name == "no_throw") {
            const auto b = lower_ascii(v);
            if (b == "false" || b == "off" || b == "0") continue;
            if (b != "true" && b != "on" && b != "1") return sql_error("42601", "no_throw requires a Boolean value");
            throws = false;
        }
        else if (name == "mode") {
            const auto m = lower_ascii(v);
            if (m == "standby_write" || m == "standby_flush" || m == "primary_flush") {
                return sql_error_detail("0A000", std::format("WAIT FOR LSN in mode \"{}\" is not supported", v),
                                        "It is about files that no session reads. In mode \"standby_replay\" the next statement sees what was waited for.");
            }
            if (m != "standby_replay") return sql_error("22023", std::format("unrecognized value for WAIT option \"mode\": \"{}\"", v));
        }
        else return sql_error("42601", std::format("WAIT option \"{}\" not recognized", name));
    }
    if (e.st->in_transaction()) {       // that of a batch of statements too: it has its snapshot
        return sql_error_detail_hint("25001", "WAIT FOR cannot run inside a transaction block", "What the transaction sees would not change.",
                                     "Put it before the transaction, or first among the statements that are sent together.");
    }
    if (e.fn_depth > 0 || e.nested_stmts > 0) return sql_error("25001", "WAIT FOR cannot be executed from a function or procedure");
    const std::vector<Value> none;
    Ctx ctx{e.st.get(), p.run_pool, none, {}, {}, {}};
    LOGOS_TRY_VOID(arm_interrupt(e, ctx));
    const EngineSession session(e);
    const auto till = std::chrono::steady_clock::now() + timeout;
    // What is confirmed already is here soon if it is asked for. What nobody knows of yet is asked for once more after a while.
    auto ask_at = std::chrono::steady_clock::time_point::min();
    while (true) {
        const auto at = session.place();
        if (!at) return sql_error("55000", "there is no log: the database is not one of a group of servers");
        if (at->shown >= uint64_t(to.i)) break;
        if (timeout.count() && std::chrono::steady_clock::now() >= till) {
            if (throws) {
                const auto has = format(Value::of_int(TypeId::pg_lsn, int64_t(at->shown))).value_or("");
                return sql_error("57014", std::format("timed out while waiting for {}: this server shows what is up to {}", s.name(), has));
            }
            p.waited = "timeout";
            return {};
        }
        if (e.domains->fresh && std::chrono::steady_clock::now() >= ask_at) {
            // Not longer than a moment: what is waited for may come without an answer, and without a leader.
            auto until = std::min(ctx.deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10));
            if (timeout.count()) until = std::min(until, till);
            const auto r = e.domains->fresh(until, [interrupt = ctx.interrupt] { return interrupt->requested(); });
            ask_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(r && *r ? 10 : 100);
            LOGOS_TRY_VOID(ctx.poll_interrupt());
            continue;
        }
        {
            StackSuspend suspend;
            fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
        }
        LOGOS_TRY_VOID(ctx.poll_interrupt());
    }
    p.waited = "success";
    return {};
}

// SET: before the statement's start.
Expected<void> control_set(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    Engine& e = *p.engine;
    const bool path = lower_ascii(s.name()) == "search_path";
    const ParamDef* def = path ? nullptr : find_param(s.name());
    const std::string key = def ? lower_ascii(def->name) : std::string();
    if (s.local() && !in_local_scope(e)) {
        // PostgreSQL's: until the transaction's end; outside one, nothing
        // (Q-R27: a session beside another's transaction took that one's).
        notice(p, "25P01", "SET LOCAL can only be used in transaction blocks", {}, "WARNING");
        return {};
    }
    if (s.local() && e.implicit_warn) notice(p, "25P01", "SET LOCAL can only be used in transaction blocks", {}, "WARNING");
    if (s.values().empty() && lower_ascii(s.name()) == "all") {
        // RESET ALL: every setting the session set, its user and the
        // transaction's modes apart (PostgreSQL's).
        return reset_all(e, false);
    }
    if (key == "temp_buffers" && !s.values().empty() && st.session_store_made()) {
        // PostgreSQL's check_temp_buffers: the session store's cache is set when it is made.
        return sql_error_detail_hint("22023", std::format("invalid value for parameter \"temp_buffers\": {}", s.values()[0]),
                                     "\"temp_buffers\" cannot be changed after any temporary tables have been accessed in the session.", "");
    }
    remember_session_set(e, s.name(), s.local());
    if (key == "application_name" && s.values().size() == 1) {
        // The cut's NOTICE, PostgreSQL's truncate_identifier.
        const auto clean = clean_application_name(s.values()[0]);
        std::string full;
        for (char c: s.values()[0]) {
            const auto b = uint8_t(c);
            full += b < 32 || b > 126 ? std::format("\\x{:02x}", b) : std::string(1, c);
        }
        if (full.size() > 63) notice(p, "42622", std::format("identifier \"{}\" will be truncated to \"{}\"", full, clean));
    }
    const bool fresh = st.reads_fresh();
    LOGOS_TRY_VOID(set_setting(e, std::string(s.name()), s.values().strings()));
    if (!fresh && st.reads_fresh() && st.in_transaction() && st.reads_as_standby()) [[unlikely]] {
        // The snapshot is that of the transaction's beginning (docs/replica-reads-design.md, 7).
        return sql_error_detail_hint("25001", "follower_reads = fresh must be set before the transaction begins",
                                     "The transaction has its snapshot already, and that may be an old one.",
                                     "Send SET follower_reads = fresh by itself, before BEGIN.");
    }
    return {};
}

// DEALLOCATE: before the statement's start.
Expected<void> control_deallocate(Prepared& p)
{
    [[maybe_unused]] auto& st = *p.engine->st;
    [[maybe_unused]] const UtilRef s(*p.stmt);   // B5a
    if (s.name().empty()) {
        if (p.engine->prepared) p.engine->prepared->by_name.clear();
        return {};
    }
    if (!p.engine->prepared || !p.engine->prepared->by_name.erase(s.name())) {
        return sql_error("26000", std::format("prepared statement \"{}\" does not exist", s.name()));
    }
    return {};
}

// SELECT, EXPLAIN, SHOW: the query's rows, to its producer, its sink or its rows.
Expected<void> run_query(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    LOGOS_TRY(auto rows_scope, run_cte_stmts(p, ctx));   // G6
    (void)rows_scope;
    p.rows = Rows(p.plan->types);
    p.rows_plan = p.plan;
    // W1 (docs/sql-work-mem.md): a query's rows release the strings
    // made for them; its consumers here copy (Rows) or read (a sink).
    ctx.release_rows = true;
    if (p.producer) {
        // SS6c: each row into the producer's batch, a full one
        // taken before the run goes on.
        auto& r = *p.producer;
        r.batch = Rows(p.plan->types);
        LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, r.batch.append(row));
            p.streamed++;
            if (r.drain) {
                // SS6d: drained past work_mem, the rows not taken to a table.
                if (n % 64 == 63 && ctx.work_mem > 0 && int64_t(r.batch.bytes()) > ctx.work_mem) {
                    LOGOS_TRY_VOID(rows_to_table(st, r.table, r.batch, r.next, p.plan->types));
                    r.batch.clear();
                    r.next = 0;
                }
            }
            else if (n - r.next + 1 >= BatchRows || (n % 16 == 15 && r.batch.bytes() >= BatchBytes)) {
                hand_over(p);
            }
            return !p.stop_rows;   // stopped by its consumer: not an error
        }));
        (void)ok;
        return {};
    }
    if (p.sink) {
        // S1, S3: each row to the sink, none kept.
        LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
            p.current.assign(row.begin(), row.end());
            p.streamed++;
            LOGOS_TRY_VOID((*p.sink)());
            return true;
        }));
        (void)ok;
        return {};
    }
    LOGOS_TRY(bool ok, run(*p.plan, ctx, [&](RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, p.rows.append(row));
        (void)n;
        return true;
    }));
    (void)ok;
    return {};
}

Expected<void> execute_statement(Prepared& p)
{
    auto& st = *p.engine->st;
    LOGOS_TRY_VOID(st.refresh());   // another session's committed DDL: its plan bound again below
    st.set_creator(st.catalog().has_roles() ? current_who(*p.engine).rid : 0);   // G7: the objects it makes are the current user's
    const Stmt& s = *p.stmt;
    p.rows.clear();
    p.next = 0;
    p.changes = 0;
    p.run_pool.clear();
    p.notices.clear();
    p.tag_override.clear();
    for (const auto& m: s.truncated) notice(p, "42622", m);
    // N-R2: what binding said, once (PostgreSQL's parse analysis, before the run).
    std::ranges::move(p.parse_notices, std::back_inserter(p.notices));
    p.parse_notices.clear();

    if (writes(s.kind) && st.in_transaction()) {
        auto ro = p.engine->settings.find("transaction_read_only");
        // DML of the session's temporary tables is not refused (PostgreSQL's
        // ExecCheckXactReadOnly; SS2b): it writes the session's store only.
        const bool dml = s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge;
        if (ro != p.engine->settings.end() && ro->second == "on" && !(dml && temp_only(st, s, false))) {
            return sql_error("25006", std::format("cannot execute {} in a read-only transaction", write_word(s)));
        }
    }
    if (s.kind == SK::select && statement_query(s) && st.in_transaction()
        && std::ranges::any_of(QueryRef(statement_query(s)).with(), [](const CteRef c) { return c.modifies(); })) {
        // G6: a SELECT's data-modifying CTEs (ExecCheckXactReadOnly: the statement's word).
        auto ro = p.engine->settings.find("transaction_read_only");
        if (ro != p.engine->settings.end() && ro->second == "on") {
            return sql_error("25006", "cannot execute SELECT in a read-only transaction");
        }
    }
    // Before the statement's start: transaction control and the session's
    // statements end here; a few go on (stmt_handler).
    const StmtHandler& h = stmt_handler(s.kind);
    if (h.control) {
        LOGOS_TRY(bool ended, h.control(p));
        if (ended) return {};
    }

    if (p.version != st.version()) {
        LOGOS_TRY_VOID(rebind(p));
        // The values bound before are of the old plan's parameter types: to
        // the new ones (Q-R10: text bytes were read as an array, a crash).
        LOGOS_TRY_VOID(settle_params(p));
    }
    if ((s.kind == SK::select || s.kind == SK::explain || s.kind == SK::declare_cursor) && p.params.size() < p.param_types.size()) {
        p.params.resize(p.param_types.size());
        for (size_t i = 0; i < p.param_types.size(); i++) {
            if (p.params[i].type == TypeId::unknown) p.params[i] = Value::null_of(p.param_types[i].id);
        }
    }

    if (p.plan && !p.listens && !p.jit_tried && the_jit_mode != JitMode::off) {
        p.runs++;
        if (the_jit_mode == JitMode::on || p.runs >= 2 || scanned(*p.plan) >= 10000) {
            p.jit_tried = true;
            jit_compile(*p.plan);
        }
    }

    // CL5: ALTER DATABASE's attributes and settings write the catalog (the
    // cluster's) as a role's statement does; its other forms are the server's.
    const bool db_attrs = s.kind == SK::alter_database && (NamedRef(s).alter_op() == "set" || NamedRef(s).alter_op() == "options");   // B5b
    // CC4: a locking SELECT in a transaction block is its first write: the
    // branch's writer taken, the head read from here on. No row is locked.
    const bool locks = p.locks_rows && st.in_transaction() && !transaction_read_only(*p.engine);
    if (p.locks_rows && st.stands_by()) return st.standby_error("lock rows");
    const bool task = p.engine->stmt_task = runs_task(p);
    const bool reads = s.kind == SK::do_block && p.engine->inner && p.engine->inner_as == Engine::InnerAs::reads;
    const bool writes = (may_write(s.kind) && !task && !reads) || p.writes_sequences || p.cte_writes || db_attrs || locks;
    p.engine->nested_wrote = false;
    p.engine->stmt_write = writes && (p.cte_writes || !temp_only(st, s, p.writes_sequences));
    // The branch's writer waited for (P0: one writer per branch).
    if (!p.asks_services.empty() && s.kind == SK::select) { LOGOS_TRY_VOID(ask_services(p)); }   // SV2: a service is waited for before the writer is
    if (writes) set_writer_timeouts(*p.engine);
    // A statement of temporary relations only: the session store's writer,
    // taken at its first write (SS2b), not the database's.
    LOGOS_TRY_VOID(st.begin_statement(writes && (p.cte_writes || !temp_only(st, s, p.writes_sequences)), s.kind != SK::show));
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    session.listener(p);
    ctx.session = &session;
    ctx.notices = &p.notices;
    ctx.work_mem = work_mem_bytes(*p.engine);
    // V-b: the incremental views' work is the statement's.
    struct Polled {
        Storage* st;
        ~Polled() { if (st) st->set_poll({}); }
    } polled{writes || task ? &st : nullptr};
    if (writes || task) st.set_poll([&ctx] { return ctx.poll_interrupt(); });
    if (st.in_transaction()) {
        if (p.engine->txn_now == INT64_MIN) p.engine->txn_now = wall_clock_tstz();
        ctx.now = p.engine->txn_now;
    }
    // The session's extra_float_digits, for the run and its rows' reading (F66).
    {
        int efd = 1;
        if (auto it = p.engine->settings.find("extra_float_digits"); it != p.engine->settings.end()) {
            efd = std::atoi(it->second.c_str());
        }
        p.float_digits = efd;
        set_extra_float_digits(efd);
    }
    Expected<void> r = [&]() -> Expected<void> {
        if (writes && of_cluster(s)) [[unlikely]] { LOGOS_TRY_VOID(st.start_on_cluster()); }
        // The statement's start took the catalog committed since the bind
        // above (another session's DDL: a write waited for the writer it
        // held; P-R3: a read of another thread took a later head and catalog
        // pair, the plan's containers gone from it): bound again to it.
        if (p.version != st.version()) {
            LOGOS_TRY_VOID(rebind(p));
            LOGOS_TRY_VOID(settle_params(p));
        }
        LOGOS_TRY_VOID(arm_interrupt(*p.engine, ctx));
        LOGOS_TRY_VOID(check_perms(*p.engine, p.perms));   // G7b2
        if (h.ddl) return run_ddl(p, ctx);
        return h.run(p, ctx);
    }();
    // The statements that may change the store: their branch is committed,
    // the others' dropped (P1 step 3: a SET, a LISTEN committed an unchanged
    // branch, the master moved under another session's open transaction,
    // whose COMMIT then failed).
    // A function's statement may have written (a read's call of one: the binder
    // marks a writing function's call, this is the rest).
    bool wrote = writes || p.engine->nested_wrote;
    // A transaction block that wrote commits its branch; one that only read
    // drops it (P1 step 2c: committing it put back a master another
    // session's commit had replaced).
    if (wrote && st.in_transaction()) st.mark_written();
    if (r && wrote) r = st.settle_views();       // V-b
    // A statement outside a transaction block commits at its end: its ON COMMIT actions.
    if (!st.in_transaction() && !p.engine->fk_defer.pending.empty()) {
        // K-R2: the deferred checks of its own transaction, at its commit.
        if (r) {
            Ctx dctx{&st, p.run_pool, p.params, {}, {}, {}};
            EngineSession session(*p.engine);
            dctx.session = &session;
            r = fk_check_deferred(st, p.engine->fk_defer, dctx, [](const ForeignKey&) { return true; });
        }
    }
    if (!st.in_transaction()) p.engine->fk_defer.clear();
    if (r && wrote && !st.in_transaction()) r = on_commit_actions(st);
    if (r && !st.in_transaction()) {
        if (auto rows = actors_before_commit(*p.engine); rows) wrote = wrote || *rows;
        else r = Unexpected(std::move(rows.error()));
    }
    auto e = st.end_statement(bool(r), wrote);
    if (!r && !st.in_transaction()) forget_rolled_back(st);
    if (!st.in_transaction()) notify_at_end(*p.engine, r && e);
    // The cursors its functions opened end with its own transaction (F6:
    // PostgreSQL's portals at its commit; a query's rows streamed end here too).
    if (!st.in_transaction() && p.engine->cursors) cursors_at_end(*p.engine->cursors, r && e);
    LOGOS_TRY_VOID(std::move(r));
    return e;
}

// ---- SS6c: a query's rows from a fiber (docs/session-store-design.md 7.3.2)

// Whether step() takes `p`'s rows from a producer: a query's.
bool lazy_kind(const Prepared& p)
{
    if (!p.stmt || !p.plan) return false;
    const SK k = p.stmt->kind;
    return k == SK::select || k == SK::explain || k == SK::show || k == SK::wait_for;
}

// The producer's full batch: it waits until the batch is taken (or it is
// drained, stopped), the statement set aside meanwhile.
void hand_over(Prepared& p)
{
    auto& r = *p.producer;
    if (r.drain || p.stop_rows) return;
    {
        StackSuspend suspend;
        std::unique_lock lk(r.m);
        r.waiting = true;
        r.cv.notify_all();
        while (r.next < r.batch.size() && !r.drain && !p.stop_rows) r.cv.wait(lk);
        r.waiting = false;
    }
    p.engine->st->adopt_writers();   // W3: the statement's work is this fiber's again
}

// The producer's fiber: the statement run, its rows into the batch
// (execute_statement); a full batch waits until it is taken.
void start_producer(Prepared& p)
{
    // SS-L8: one producer suspended a session.
    if (auto* other = p.engine->lazy; other && other != &p) drain_producer(*other);
    auto pr = std::make_unique<Producer>();
    Producer& r = *pr;
    p.producer = std::move(pr);
    p.engine->lazy = &p;
    r.fiber = fibers::fiber(fibers::attributes{"sql rows", 8u << 20}, [&p, &r] {
        StackAnchor anchor;
        p.engine->st->adopt_writers();
        auto res = execute_prepared(p);
        std::unique_lock lk(r.m);
        r.result = std::move(res);
        r.done = true;
        if (p.engine->lazy == &p) p.engine->lazy = nullptr;
        r.cv.notify_all();
    });
    // Its end is `done` (set as its last step: no fiber of this thread runs
    // before it ends); nothing joins it, so its Prepared may go on another
    // thread once it ended (a server's session moves).
    r.fiber.detach();
}

// Waits (the caller's statement set aside) until the producer ended or made rows.
void wait_producer(Prepared& p)
{
    auto& r = *p.producer;
    {
        StackSuspend suspend;
        std::unique_lock lk(r.m);
        r.cv.notify_all();
        while (!r.done && r.next >= r.batch.size()) r.cv.wait(lk);
    }
    p.engine->st->adopt_writers();
}

void join_producer(Prepared& p)
{
    auto& r = *p.producer;
    {
        StackSuspend suspend;
        std::unique_lock lk(r.m);
        r.cv.notify_all();
        while (!r.done) r.cv.wait(lk);
    }
    p.engine->st->adopt_writers();
}

// SS-L8: the rest of its rows into its batch, its run ended.
void drain_producer(Prepared& p)
{
    if (!p.producer || p.producer->done) return;
    p.producer->drain = true;    // one that listens has no rest: it ends there
    join_producer(p);
}

Expected<bool> producer_next(Prepared& p)
{
    auto res = producer_next_rows(p);
    if (!res && p.engine->st->in_transaction()) p.engine->st->abort();
    return res;
}

Expected<bool> producer_next_rows(Prepared& p)
{
    auto& r = *p.producer;
    if (r.table && (r.chunk_next < r.chunk.size() || r.table_next < r.table->size())) {
        // SS6d: the table's rows first, 256 a walk.
        if (r.chunk_next >= r.chunk.size()) {
            if (!r.codec) r.codec.emplace(p.plan->types);
            r.chunk = Rows(p.plan->types);
            r.chunk_next = 0;
            const uint64_t k = std::min<uint64_t>(256, r.table->size() - r.table_next);
            LOGOS_TRY_VOID(table_rows(*r.table, r.table_next, k, *r.codec, r.chunk));
            r.table_next += k;
        }
        p.current.resize(r.chunk.arity());
        r.chunk.decode(r.chunk_next++, p.current);
        return true;
    }
    while (r.next >= r.batch.size() && !r.done) {
        if (r.next > 0) {
            // Taken: the producer makes the next rows; the batch's documents
            // taken dropped (numbers go on: a new one made each time costs
            // ~100 instructions a row), all at 2^30 rows.
            if (r.next >= (size_t(1) << 30)) {
                r.batch.clear();
                r.next = 0;
            }
            else {
                r.batch.drop_before(r.next);
            }
        }
        wait_producer(p);
    }
    if (r.next < r.batch.size()) {
        p.current.resize(r.batch.arity());
        r.batch.decode(r.next++, p.current);
        return true;
    }
    auto res = std::move(r.result);
    r.result = Expected<void>{};
    LOGOS_TRY_VOID(std::move(res));
    return false;
}

// Its run stopped (a reset, the statement's end): not an error.
void stop_producer(Prepared& p)
{
    if (!p.producer) return;
    if (!p.producer->done) {
        p.stop_rows = true;
        join_producer(p);
    }
    p.producer.reset();
    p.stop_rows = false;
}
}   // namespace session_impl

Prepared::~Prepared()
{
    if (producer) {
        StackAnchor anchor;
        stop_producer(*this);
    }
}
}   // namespace memoria::sql

