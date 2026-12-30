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

// changes_of, the statement that goes on (docs/sql-changes-design.md): what it may stand in, and
// its run, by turns with the transactions that it tells of.

#include "internal.hpp"

#include "../storage/changes.hpp"

namespace memoria::sql {
namespace session_impl {

namespace {

bool asks(const BExprP& e)
{
    if (!e) return false;
    const auto any = [](const std::vector<BExprP>& v) { return std::ranges::any_of(v, asks); };
    return e->sub || any(e->args) || any(e->items) || asks(e->else_) || asks(e->lhs);
}

Unexpected not_alone(std::string_view what)
{
    return sql_error_detail_hint("0A000", std::format("changes_of does not end, and {}", what), "",
                                 "Beside it may be WHERE, computed columns, OFFSET and LIMIT. Listen to a materialized view WITH (incremental = true) that has "
                                 "the rest of the query.");
}

int64_t changes_work_mem(const Engine& e)
{
    std::optional<int64_t> kb;
    if (const auto it = e.settings.find("changes_work_mem"); it != e.settings.end()) kb = setting_integer("changes_work_mem", it->second);
    if (!kb) kb = setting_integer("changes_work_mem", find_param("changes_work_mem")->value);
    return kb.value_or(0) * 1024;
}

}

Expected<void> listens_alone(const Plan& p)
{
    const Plan* at = &p;
    while (!listens(*at)) {
        const bool passes = at->kind == PK::filter || at->kind == PK::project || at->kind == PK::limit;
        if (!passes || at->in2 || !at->in) return not_alone("the statement needs all of its rows before it gives one, or has other relations");
        if (at->kind == PK::limit && at->with_ties) return not_alone("WITH TIES needs an order");
        const auto of = {&at->exprs, &at->exprs2};
        if (asks(at->pred) || asks(at->limit) || asks(at->offset)
            || std::ranges::any_of(of, [](const auto* v) { return std::ranges::any_of(*v, asks); })) {
            return not_alone("a subquery beside it would be of one moment");
        }
        at = at->in.get();
    }
    return {};
}

Expected<bool> EngineSession::changes_of(uint64_t table, bool rows, Ctx& ctx, const ChangeSink& sink)
{
    Prepared* const p = std::exchange(listener_, nullptr);
    if (!p) return sql_error("0A000", "changes_of does not end, so it can only be in a SELECT that is sent to its client");
    auto& st = *e_.st;
    if (st.in_transaction() || e_.implicit_block) {
        return sql_error_detail_hint("25001", "changes_of cannot run inside a transaction block", "",
                                     "The transaction would be open for as long as it listens. Drivers that begin one by themselves have a setting for it, "
                                     "`autocommit`.");
    }
    // A function's writes would be gone with the first wait, and a sequence's numbers be given again.
    struct Listens {
        Engine& e;
        explicit Listens(Engine& of): e(of) { e.hears_changes = true; }
        ~Listens() { e.hears_changes = false; }
    } listens(e_);
    ctx.read_only.reset();
    const auto may = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(check_perms(e_, p->perms));
        LOGOS_TRY(const bool hides, rls_applies_for(e_, table, std::nullopt, true));
        if (!hides) return {};
        const auto t = st.catalog().table_of_rid(table);
        return sql_error("0A000", std::format("changes_of \"{}\" is not possible under its row security", t ? t->name : ""));
    };
    LOGOS_TRY_VOID(may());
    const auto t = st.catalog().table_of_rid(table);
    if (!t) return sql_error("42P01", "the relation of changes_of does not exist");
    const std::string name = t->name;
    if (st.stands_by()) return st.standby_error("begin changes_of");
    set_writer_timeouts(e_);
    LOGOS_TRY(const auto ear, st.listen_changes(*t, size_t(changes_work_mem(e_))));
    LOGOS_TRY_VOID(may());
    uint64_t version = st.version();

    bool more = true;
    if (rows) {
        const auto now = st.catalog().table_of_rid(table);
        const auto at = int64_t(st.view_number());
        LOGOS_TRY_VOID(st.stream(*now, [&](int64_t, RowRef row) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(more, sink(true, at, row));
            return more;
        }));
    }
    const RowCodec codec(ear->shape().types());
    Row row(ear->shape().cols.size());
    bool open = true;                            // a view is, and may have been left by nobody
    while (more) {
        ChangesEar::End end{};
        uint64_t missed = 0;
        const auto c = ear->next(end, missed);
        if (c) {
            if (!open) {
                LOGOS_TRY_VOID(st.begin_statement(false));
                open = true;
                if (st.version() != version) {
                    version = st.version();
                    LOGOS_TRY_VOID(may());
                }
            }
            for (const auto& r: c->rows) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                codec.decode(c->row(r), row);
                LOGOS_TRY(more, sink(r.there, int64_t(c->number), row));
                if (!more) break;
            }
            continue;
        }
        switch (end) {
            case ChangesEar::End::none: break;
            case ChangesEar::End::dropped: return sql_error("42P01", std::format("\"{}\" was dropped", name));
            case ChangesEar::End::altered:
                return sql_error_detail_hint("55000", std::format("the columns or the values of \"{}\" are others now", name), "", "Begin changes_of again.");
            case ChangesEar::End::led_elsewhere: return st.standby_error("go on with changes_of");
            case ChangesEar::End::lost:
                return sql_error_detail_hint("53400", std::format("{} changes of \"{}\" did not wait for this statement", missed, name),
                                             std::format("More than changes_work_mem, {} kB, would have waited.", changes_work_mem(e_) / 1024),
                                             "Begin changes_of again, raise changes_work_mem, or read faster.");
        }
        // Nothing to give: what was given goes out, and nothing of the database is held.
        if (open) {
            st.leave_view();
            open = false;
        }
        if (p->producer) {
            hand_over(*p);
            if (p->stop_rows) return false;
            if (p->producer->drain) return sql_error("55000", "changes_of ended: its session ran another statement");
        }
        {
            StackSuspend suspend;
            waits_for("ChangesOf");
            ear->wait(std::chrono::milliseconds(100));
            waits_for({});
        }
        LOGOS_TRY_VOID(ctx.poll_interrupt());
    }
    return false;
}

}   // namespace session_impl
}   // namespace memoria::sql
