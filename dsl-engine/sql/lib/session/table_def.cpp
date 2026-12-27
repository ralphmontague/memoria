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

// The session (docs/sql-architecture-design.md, M1): the declared table: columns, keys, checks, LIKE, partition specs.

#include "internal.hpp"

namespace memoria::sql {

// ---- the declared table

namespace session_impl {

}   // namespace session_impl

namespace session_impl {

}   // namespace session_impl

namespace session_impl {

}   // namespace session_impl

namespace session_impl {

}   // namespace session_impl

namespace session_impl {

}   // namespace session_impl

namespace session_impl {

// A relation of that name in the schema (relations share one namespace a schema).
bool name_taken(const Storage& st, uint64_t schema, std::string_view name)
{
    const auto key = rel_key(schema, name);
    return st.catalog().table(key) || st.catalog().view(key) || st.catalog().index(key) || st.catalog().sequence(key) || st.catalog().external(key) || st.catalog().key_named(schema, name);
}

std::string index_name(const Table& t, const std::vector<std::string>& cols, const Storage& st)
{
    // H-R7: ChooseIndexColumnNames: a name met before gets a number ("expr",
    // "expr1").
    ColNames joined;
    for (const auto& c: cols) joined.add(c);
    return choose_name(t.name, joined, "idx", [&](const std::string& n) { return name_taken(st, t.schema, n); });
}

// Unique keys: the key's values of a row, or none when a value is NULL.
std::optional<Row> key_of(const UniqueKey& u, RowRef row)
{
    Row k;
    for (int c: u.cols) {
        if (row[size_t(c)].null) return std::nullopt;
        k.push_back(row[size_t(c)]);
    }
    return k;
}

std::string key_text(const Table& t, const UniqueKey& u, const Row& row)
{
    std::string cols, vals;
    for (size_t i = 0; i < u.cols.size(); i++) {
        cols += (i ? ", " : "") + t.cols[size_t(u.cols[i])].name;
        vals += (i ? ", " : "") + format(row[size_t(u.cols[i])]).value_or("null");
    }
    return std::format("Key ({})=({}) already exists.", cols, vals);
}

// F14: a table's error's object (errtable, errtablecol, errtableconstraint).
ErrorObject rel_object(const Storage* st, const Table& t, std::string_view column, std::string_view constraint)
{
    return ErrorObject{st ? st->catalog().schema_name(t.schema) : std::string(), t.name, std::string(column), std::string(constraint), {}};
}

Unexpected duplicate(const Storage* st, const Table& t, const UniqueKey& u, const Row& row)
{
    return about(sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", u.name),
                                  st && st->hides_keys(t.oid) ? std::string() : key_text(t, u, row)),
                 rel_object(st, t, {}, u.name));
}

// PostgreSQL's DETAIL of a row refused by a constraint.
std::string failing_row(const Row& row)
{
    std::string r = "Failing row contains (";
    for (size_t i = 0; i < row.size(); i++) r += (i ? ", " : "") + format(row[i]).value_or("null");
    return r + ").";
}

// A unique key's values of the statement's rows (6.3).
// A new row's constraints, PostgreSQL's ExecConstraints: NOT NULL, then CHECK
// (NULL passes).
// G3b: a domain's constraint's name in a table's checks (Binder::bind_checks):
// (domain, constraint; empty: its NOT NULL).
std::optional<std::pair<std::string_view, std::string_view>> domain_of_check(std::string_view n)
{
    if (!n.starts_with('\x01')) return std::nullopt;
    const auto sep = n.find('\x01', 1);
    const auto col = n.find('\x01', sep + 1);   // (S6b2: the column's position after it)
    return std::pair{n.substr(1, sep - 1), n.substr(sep + 1, col == std::string_view::npos ? std::string_view::npos : col - sep - 1)};
}

// S6b2: an error of a column's domain CHECK in t's checks (`name` domain_of_check's, the
// column's position last) placed in the CHECK's source, the value the row's column.
[[gnu::noinline, gnu::cold]] static Error domain_entry_error(Error e, const Table& t, std::string_view name, const Row& row, Ctx& ctx)
{
    const auto d = domain_of_check(name);
    const auto at = name.rfind('\x01');
    if (!d || d->second.empty() || at == std::string_view::npos || at <= 1 + d->first.size()) return e;
    size_t i = 0;
    for (char c: name.substr(at + 1)) {
        if (c < '0' || c > '9') return e;
        i = i * 10 + size_t(c - '0');
    }
    if (i >= t.cols.size() || i >= row.size() || !t.cols[i].domain) return e;
    return placed_domain_check(std::move(e), *ctx.st, t.cols[i].domain, d->second, t.cols[i].type, row[i], ctx);
}

// The error of a domain's constraint a value violates.
Unexpected domain_violation(std::string_view domain, std::string_view constraint)
{
    if (constraint.empty()) return about(sql_error("23502", std::format("domain {} does not allow null values", domain)), domain_object(domain));
    return about(sql_error("23514", std::format("value for domain {} violates check constraint \"{}\"", domain, constraint)),
                 domain_object(domain, constraint));
}

// G16: row security's checks of `checks` (PostgreSQL's WithCheckOptions:
// before the constraints; NULL fails).
Expected<void> rls_check_row(const Table& t, const Row& row, const RowChecks& checks, Ctx& ctx, size_t from)
{
    for (size_t k = from; k < checks.size(); k++) {
        const auto& [name, e] = checks[k];
        if (!name.starts_with('\x03')) continue;
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (!v.null && v.b) continue;
        const bool using_ = name.size() > 1 && (name[1] == '\x04' || name[1] == '\x05');
        const char* what = using_ && name[1] == '\x05' ? "target" : "new";
        const std::string pol = name.substr(using_ ? 2 : 1);
        const char* u = using_ ? " (USING expression)" : "";
        return sql_error("42501", pol.empty() ? std::format("{} row violates row-level security policy{} for table \"{}\"", what, u, t.name)
                                              : std::format("{} row violates row-level security policy \"{}\"{} for table \"{}\"", what, pol, u, t.name));
    }
    return {};
}

// P1a: the views' WITH CHECK OPTION ("\x06" and the view's name, the
// innermost first; PostgreSQL's WCO_VIEW_CHECK: NULL fails).
Expected<void> view_check_row(const Row& row, const RowChecks& checks, Ctx& ctx)
{
    for (const auto& [name, e]: checks) {
        if (!name.starts_with('\x06')) continue;
        LOGOS_TRY(auto v, eval(*e, row, ctx));
        if (v.null || !v.b) {
            return sql_error_detail("44000", std::format("new row violates check option for view \"{}\"", name.substr(1)), failing_row(row));
        }
    }
    return {};
}

// P1b: no leaf for a row: 23514 (ExecFindPartition's) naming the node it fell out of.
Expected<void> no_partition(const Table& t, const Row& row, const PartNode* failed, Ctx& ctx)
{
    std::string name = t.name;
    if (auto ft = ctx.st->catalog().table(failed->key)) name = ft->name;
    const auto msg = std::format("no partition of relation \"{}\" found for row", name);
    // ExecBuildSlotPartitionKeyDescription: none of a key of an expression,
    // of a table under row security, of columns the user may not read.
    if (ctx.session) {
        const uint64_t rid = failed->oid;
        LOGOS_TRY(bool rls, ctx.session->rls_applies(rid, std::nullopt, true));
        if (rls) return sql_error("23514", msg);
        Session::PrivAsk q;
        q.what = 't';
        q.oid = ctx.st->catalog().pg_oid(rid);
        q.privs = "SELECT";
        LOGOS_TRY(auto whole, ctx.session->has_privilege(q));
        if (!whole || !*whole) {
            q.what = 'c';
            for (const auto& k: failed->keys) {
                if (k.expr) return sql_error("23514", msg);
                const int tc = t.find(k.name);   // (E4: the key's column by name: `t` may be of another order)
                q.attnum = int32_t(tc >= 0 ? attnum_of(t, size_t(tc)) : int16_t(k.col + 1));
                LOGOS_TRY(auto col, ctx.session->has_privilege(q));
                if (!col || !*col) return sql_error("23514", msg);
            }
        }
    }
    std::vector<Value> keys;
    LOGOS_TRY_VOID(partition_keys(*failed, row, ctx, keys));
    std::string cols, vals;
    for (size_t i = 0; i < keys.size(); i++) {
        const auto& k = failed->keys[i];
        cols += (i ? ", " : "") + (k.expr ? expr_sql_text(*k.expr) : k.name);
        vals += (i ? ", " : "") + format(keys[i]).value_or("null");
    }
    return sql_error_detail("23514", msg, std::format("Partition key of the failing row contains ({}) = ({}).", cols, vals));
}

// P1e: a partition's constraint (ExecPartitionCheck's): the route from its
// root reaches it.
Expected<void> partition_constraint_row(const Table& t, const Row& row, Ctx& ctx)
{
    LOGOS_TRY(auto tree, partition_tree(*ctx.st, t.oid));
    if (!tree) return {};
    Row scratch;
    LOGOS_TRY(bool in, partition_row_in(*tree, rel_row(*tree, t.oid, tree->root->oid, row, scratch), ctx, t.oid));
    if (in) return {};
    return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", t.name), failing_row(row));
}

// S6a (docs/sql-stored-expressions-design.md, D7): an error of t's CHECK `name` or of its
// generated column `col` placed in the expression's source, the object in CONTEXT.
[[gnu::noinline, gnu::cold]] static Error check_error(Error e, const Table& t, std::string_view name, const Row& row, Ctx& ctx)
{
    auto c = std::ranges::find_if(t.checks, [&](const auto& x) { return x.name == name; });
    if (c == t.checks.end() || !c->expr) return e;
    return placed_in_source(std::move(e), *ctx.st, c->expr, row, ctx,
                            std::format("check constraint \"{}\" of relation \"{}\"", name, t.name),
                            [&](Binder& b, ExprRef x) { return compile(b.bind_table_check(t, x)); });
}

[[gnu::noinline, gnu::cold]] static Error generated_error(Error e, const Table& t, size_t col, const Row& row, Ctx& ctx)
{
    if (col >= t.cols.size() || !t.cols[col].generated) return e;
    return placed_in_source(std::move(e), *ctx.st, t.cols[col].generated, row, ctx,
                            std::format("generation expression of column \"{}\" of relation \"{}\"", t.cols[col].name, t.name),
                            [&](Binder& b, ExprRef x) -> Expected<BExprP> {
                                LOGOS_TRY(auto e, b.bind_over_base(x, t, "", nullptr, "column generation expressions"));
                                return compile(std::move(e));
                            });
}

// P1b, P1c1, P1e: a row written to a partitioned table: its leaf's checks, in
// ExecInsert's order: a partitioned partition's own constraint
// (ExecFindPartition's), the route, row security, the leaf's NOT NULLs and
// CHECKs (by name; the errors naming the leaf), a view's CHECK OPTION.
// E4: `Ordered`, a tree of partitions of other column orders: the route's
// and the partition constraint's row is the root's, the leaf's NOT NULLs'
// and CHECKs' the leaf's (a tree of one order: the row itself, no cost).
template <bool Ordered>
Expected<void> partition_check_row_of(const Table& t, const Row& row, const RowChecks& checks, Ctx& ctx, size_t at, const PartTree* tree)
{
    Row in_root;
    const Row& rr = Ordered ? rel_row(*tree, t.oid, tree->root->oid, row, in_root) : row;
    if (t.partition()) {
        LOGOS_TRY(bool in, partition_row_in(*tree, rr, ctx, t.oid));
        if (!in) {
            return sql_error_detail("23514", std::format("new row for relation \"{}\" violates partition constraint", t.name), failing_row(row));
        }
    }
    const PartNode* failed = nullptr;
    uint64_t leaf = ctx.route_leaf;
    if (!leaf) {
        LOGOS_TRY(leaf, partition_route(*tree, rr, ctx, &failed));
    }
    if (!leaf) return failed ? no_partition(t, rr, failed, ctx) : Expected<void>{};
    LOGOS_TRY_VOID(rls_check_row(t, row, checks, ctx, at));
    auto it = tree->rels.find(leaf);
    if (it == tree->rels.end()) return {};
    const PartRel& rel = it->second;
    Row in_leaf;
    const Row& lr = Ordered ? rel_row(*tree, t.oid, leaf, row, in_leaf) : row;
    if (ctx.route_out) *ctx.route_out = PartRoute{rel.table, rel.tag, Ordered && &lr != &row};
    const Table& lt = Ordered && rel.table ? *rel.table : t;
    for (size_t i = 0; i < lr.size() && i < rel.not_null.size() && i < lt.cols.size(); i++) {
        if (lr[i].null && rel.not_null[i]) {
            return about(sql_error_detail("23502", std::format("null value in column \"{}\" of relation \"{}\" violates not-null constraint",
                                                               lt.cols[i].name, rel.name),
                                          failing_row(row)),
                         rel_object(storage_of(ctx.st), t, lt.cols[i].name));
        }
    }
    for (const auto& [name, e]: rel.checks) {
        auto ev = eval(*e, lr, ctx);
        if (!ev) [[unlikely]] return Unexpected(check_error(std::move(ev.error()), lt, name, lr, ctx));
        const Value& v = *ev;
        if (!v.null && !v.b) {
            return about(sql_error_detail("23514", std::format("new row for relation \"{}\" violates check constraint \"{}\"", rel.name, name),
                                          failing_row(row)),
                         rel_object(storage_of(ctx.st), t, {}, name));
        }
    }
    for (const auto& [name, e]: checks) {
        if (name.starts_with('\x06')) return view_check_row(row, checks, ctx);
    }
    return {};
}

Expected<void> partition_check_row(const Table& t, const Row& row, const RowChecks& checks, Ctx& ctx, size_t at)
{
    LOGOS_TRY(auto tree, partition_tree(*ctx.st, t.oid));
    if (!tree) return {};
    if (!tree->orders.empty()) [[unlikely]] return partition_check_row_of<true>(t, row, checks, ctx, at, tree.get());
    return partition_check_row_of<false>(t, row, checks, ctx, at, tree.get());
}

// G3b: the columns' domains' constraints of `checks` from `at` (S6b2: an error placed).
[[gnu::noinline]] static Expected<void> domain_check_row(const Table& t, const Row& row, const RowChecks& checks, Ctx& ctx, size_t at)
{
    for (size_t k = at; k < checks.size(); k++) {
        const auto& [name, e] = checks[k];
        auto d = domain_of_check(name);
        if (!d) break;
        auto ev = eval(*e, row, ctx);
        if (!ev) [[unlikely]] return Unexpected(domain_entry_error(std::move(ev.error()), t, name, row, ctx));
        const Value& v = *ev;
        if (!v.null && !v.b) return domain_violation(d->first, d->second);
    }
    return {};
}

Expected<void> computed_row(const Table& t, Row& row, const RowChecks& computed, Ctx& ctx)
{
    size_t at = 0;
    for (; at < computed.size() && computed[at].first.starts_with('\x02'); at++) {
        const size_t c = size_t(std::stoul(computed[at].first.substr(1)));
        auto ev = eval(*computed[at].second, row, ctx);
        if (!ev) return Unexpected(generated_error(std::move(ev.error()), t, c, row, ctx));
        row[c] = std::move(*ev);
    }
    return domain_check_row(t, row, computed, ctx, at);
}

Expected<void> check_row(const Table& t, Row& row, const RowChecks& checks, Ctx& ctx)
{
    // G4: the generated columns' values (first in `checks`), in the columns' order.
    size_t at = 0;
    for (; at < checks.size() && checks[at].first.starts_with('\x02'); at++) {
        const size_t c = size_t(std::stoul(checks[at].first.substr(1)));
        auto ev = eval(*checks[at].second, row, ctx);
        if (!ev) [[unlikely]] return Unexpected(generated_error(std::move(ev.error()), t, c, row, ctx));
        row[c] = std::move(*ev);
    }
    // The domains' are next (S6b2: out of the row's path when there are none).
    if (at < checks.size() && checks[at].first.starts_with('\x01')) [[unlikely]] { LOGOS_TRY_VOID(domain_check_row(t, row, checks, ctx, at)); }
    if (t.part_spec) [[unlikely]] return partition_check_row(t, row, checks, ctx, at);
    // P1e: a leaf partition written to: its constraint (ExecUpdate's first,
    // ExecInsert's after the table's).
    bool part_update = false;
    if (t.part_parent) [[unlikely]] {
        for (const auto& [name, e]: checks) part_update = part_update || name == "\x09u";
        if (part_update) { LOGOS_TRY_VOID(partition_constraint_row(t, row, ctx)); }
    }
    LOGOS_TRY_VOID(rls_check_row(t, row, checks, ctx, at));
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (row[i].null && t.cols[i].not_null) {
            return about(sql_error_detail("23502", std::format("null value in column \"{}\" of relation \"{}\" violates not-null constraint",
                                                               t.cols[i].name, t.name),
                                          failing_row(row)),
                         rel_object(storage_of(ctx.st), t, t.cols[i].name));
        }
    }
    bool view = false;   // P1a: a view's CHECK OPTION after the table's (a call a row less without)
    for (const auto& [name, e]: checks) {
        if (name.starts_with('\x06')) {
            view = true;
            continue;
        }
        if (name.starts_with('\x01') || name.starts_with('\x02') || name.starts_with('\x03') || name.starts_with('\x09')) continue;
        auto ev = eval(*e, row, ctx);
        if (!ev) [[unlikely]] return Unexpected(check_error(std::move(ev.error()), t, name, row, ctx));
        const Value& v = *ev;
        if (!v.null && !v.b) {
            return about(sql_error_detail("23514", std::format("new row for relation \"{}\" violates check constraint \"{}\"", t.name, name),
                                          failing_row(row)),
                         rel_object(storage_of(ctx.st), t, {}, name));
        }
    }
    if (t.part_parent && !part_update) [[unlikely]] { LOGOS_TRY_VOID(partition_constraint_row(t, row, ctx)); }
    if (view) return view_check_row(row, checks, ctx);
    return {};
}

// P1a: a target view's privileges (PostgreSQL's rewriteTargetView): `top`
// the current user's on the view (its columns'); on each relation a level
// reads, the same as the level's owner (a security_invoker view: the current
// user's, checkAsUser InvalidOid), its columns mapped; the table's read
// columns `reads[l]`, all its definition reads (selectedCols: the view's
// owner reads them all, whatever of them the statement uses).
Expected<void> view_perm_needs(Storage& st, const TargetView& tv, PermNeed top,
                               std::vector<std::shared_ptr<std::vector<uint8_t>>> reads, std::vector<PermNeed>& out)
{
    std::optional<uint64_t> as;
    std::vector<int> ins, upd;   // the level's view columns
    for (int16_t a: top.inserted) ins.push_back(a - 1);
    for (int16_t a: top.updated) upd.push_back(a - 1);
    const uint32_t privs = top.privs;
    out.push_back(std::move(top));
    for (size_t l = 0; l < tv.levels.size(); l++) {
        const ViewLevel& lv = tv.levels[l];
        as = lv.view->security_invoker() ? std::nullopt : std::optional<uint64_t>(st.catalog().owner_of(lv.view->oid));
        const bool last = l + 1 == tv.levels.size();
        std::shared_ptr<const Table> rt = tv.table;
        if (!last) { LOGOS_TRY(rt, view_table(st, lv.key)); }
        auto map = [&](std::vector<int>& cols) {
            std::vector<int> r;
            for (int c: cols) {
                if (c >= 0 && size_t(c) < lv.src.size() && lv.src[size_t(c)] >= 0) r.push_back(lv.src[size_t(c)]);
            }
            cols = std::move(r);
        };
        map(ins);
        map(upd);
        PermNeed n;
        n.rid = rt->oid;
        n.what = last ? "table" : "view";
        n.name = rt->name;
        n.table = rt;
        n.privs = privs;
        n.as = as;
        for (int c: ins) n.inserted.push_back(attnum_of(*rt, size_t(c)));
        for (int c: upd) n.updated.push_back(attnum_of(*rt, size_t(c)));
        if (privs & priv::select) n.read = std::move(reads[l]);
        out.push_back(std::move(n));
    }
    return {};
}

// P1a: a target view's WITH CHECK OPTIONs appended to `out` (PostgreSQL's
// rewriteTargetView: a level checked when it has the option or the level
// above checked CASCADED; the innermost first).
Expected<void> view_checks(Binder& b, const TargetView& tv, RowChecks& out)
{
    std::vector<SExpr> qs;
    bool any = false;
    for (const auto& lv: tv.levels) {
        for (const auto& [n, v]: lv.view->options) any = any || n == "check_option";
    }
    if (!any) return {};
    LOGOS_TRY(qs, b.target_view_quals());
    RowChecks wcos;
    bool parent_cascaded = false;
    for (size_t l = 0; l < tv.levels.size(); l++) {
        const View& v = *tv.levels[l].view;
        bool has = false, cascaded = false;
        for (const auto& [n, val]: v.options) {
            if (n != "check_option") continue;
            has = true;
            cascaded = val == "cascaded";
        }
        if (parent_cascaded) has = cascaded = true;
        if (!has || !(cascaded || qs[l])) continue;
        parent_cascaded = cascaded;
        if (qs[l]) {
            LOGOS_TRY(auto e, compile(qs[l]));
            wcos.emplace_back("\x06" + v.name, std::move(e));
        }
    }
    out.insert(out.end(), wcos.rbegin(), wcos.rend());
    return {};
}

RowSet key_set(const Table& t, const UniqueKey& u)
{
    std::vector<SqlType> types;
    for (int c: u.cols) types.push_back(t.cols[size_t(c)].type);
    return RowSet(types);
}

std::vector<SqlType> types_of(const Table& t)
{
    std::vector<SqlType> r;
    for (const auto& c: t.cols) r.push_back(c.type);
    return r;
}
}   // namespace session_impl

}   // namespace memoria::sql

