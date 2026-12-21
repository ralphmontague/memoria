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

// The session (docs/sql-architecture-design.md, M1): foreign keys and a row's constraint checks.

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

std::string column_names(const Table& t, const std::vector<int>& cols)
{
    std::string r;
    for (int c: cols) r += (r.empty() ? "" : ", ") + (c >= 0 ? sql_ident(t.cols[size_t(c)].name) : std::string("?"));
    return r;
}

const char* fk_action_text(char a)
{
    switch (a) {
        case 'r': return "RESTRICT";
        case 'c': return "CASCADE";
        case 'n': return "SET NULL";
        case 'd': return "SET DEFAULT";
        default: return "NO ACTION";
    }
}
}   // namespace session_impl
   // namespace session_impl

std::string fk_definition(const Storage& st, const Table& child, const ForeignKey& fk, bool shown)
{
    auto parent = fk.parent == child.oid ? nullptr : st.table_of_rid(fk.parent);
    const Table& p = parent ? *parent : child;
    std::string pname = sql_ident(p.name);
    const bool qualify = shown ? st.resolve("", p.name) != rel_key(p.schema, p.name) : p.schema != child.schema;   // (generate_relation_name)
    if (qualify) pname = sql_ident(st.schema_name(p.schema)) + "." + pname;
    std::string r = std::format("FOREIGN KEY ({}) REFERENCES {}({})", column_names(child, fk_columns(child, fk)), pname,
                                column_names(p, fk_columns(p, fk, true)));
    if (fk.match == 'f') r += " MATCH FULL";
    if (fk.on_update != 'a') r += std::format(" ON UPDATE {}", fk_action_text(fk.on_update));
    if (fk.on_delete != 'a') {
        r += std::format(" ON DELETE {}", fk_action_text(fk.on_delete));
        if (!fk.delete_set_cols.empty()) {
            std::vector<int> cols;
            for (int16_t a: fk.delete_set_cols) cols.push_back(column_at(child, a));
            r += " (" + column_names(child, cols) + ")";
        }
    }
    if (fk.deferrable) r += " DEFERRABLE";
    if (fk.deferred) r += " INITIALLY DEFERRED";
    // ruleutils.c's: validity is irrelevant when NOT ENFORCED.
    if (!fk.enforced) r += " NOT ENFORCED";
    else if (!fk.validated) r += " NOT VALID";
    return r;
}
namespace session_impl {

// Whether a child column's values can reference the parent column's (an
// equality between the types: PostgreSQL's ri_triggers needs an operator).
bool fk_comparable(SqlType fk, SqlType pk)
{
    // ATAddForeignKeyConstraint: an equality of the parent key's operator
    // family over both types, or an implicit cast of the child's type to the
    // parent's (numeric references no integer key; an integer a numeric one).
    auto family = [](TypeId t) {
        if (is_integer(t)) return 1;
        if (is_float(t)) return 2;
        if (t == TypeId::date || t == TypeId::timestamp || t == TypeId::timestamptz) return 3;
        if (t == TypeId::text || t == TypeId::varchar) return 4;
        return 0;
    };
    if (fk.id == pk.id) return fk.id != TypeId::array || fk.elem == pk.elem;
    if (family(fk.id) && family(fk.id) == family(pk.id)) return true;
    if (is_integer(fk.id)) return pk.id == TypeId::numeric || is_float(pk.id);
    if (fk.id == TypeId::numeric) return is_float(pk.id);
    if (fk.id == TypeId::bpchar || fk.id == TypeId::name) return pk.id == TypeId::text || pk.id == TypeId::varchar;
    // K-R1: text to character(n), an implicit cast (bpchar's equality: no
    // trailing spaces compared; ChildRefs::pad).
    if (fk.id == TypeId::text || fk.id == TypeId::varchar) return pk.id == TypeId::bpchar;
    return false;
}
}   // namespace session_impl
   // namespace session_impl

Expected<FkTarget> fk_target(const Storage& st, const Table& child, const ForeignKey& fk)
{
    FkTarget r;
    r.parent = st.table_of_rid(fk.parent);
    if (!r.parent) return sql_error("XX000", std::format("foreign key \"{}\": its referenced table is gone", fk.name));
    r.child_cols = fk_columns(child, fk);
    r.parent_cols = fk_columns(*r.parent, fk, true);
    for (const auto& u: r.parent->uniques) {
        if (u.cols.size() != r.parent_cols.size()) continue;
        std::vector<size_t> order;
        for (int c: u.cols) {
            auto it = std::ranges::find(r.parent_cols, c);
            if (it == r.parent_cols.end()) break;
            order.push_back(size_t(it - r.parent_cols.begin()));
        }
        if (order.size() == u.cols.size()) {
            r.key = &u;
            r.order = std::move(order);
            return r;
        }
    }
    return sql_error("XX000", std::format("foreign key \"{}\": no unique key of \"{}\" for it", fk.name, r.parent->name));
}
namespace session_impl {

// A child row's key in the parent's key order and types; none: not checked
// (MATCH SIMPLE: a NULL; FULL: all NULL), or a value no parent row can have.
// `mixed`: MATCH FULL's NULL and non-NULL values.
struct ChildKey {
    std::optional<Row> key;
    bool mixed{};
    bool absent{};    // a value no parent row of its type can equal
};

Expected<ChildKey> child_key(const FkTarget& tg, const ForeignKey& fk, const Table& child, RowRef row, TextPool& pool)
{
    ChildKey r;
    size_t nulls = 0;
    for (int c: tg.child_cols) nulls += row[size_t(c)].null;
    if (nulls) {
        r.mixed = fk.match == 'f' && nulls != tg.child_cols.size();
        return r;
    }
    Row k;
    for (size_t i = 0; i < tg.key->cols.size(); i++) {
        const size_t at = tg.order[i];
        const Value& v = row[size_t(tg.child_cols[at])];
        const SqlType to = tg.parent->cols[size_t(tg.key->cols[i])].type;
        const SqlType from = child.cols[size_t(tg.child_cols[at])].type;
        if (to.id == from.id && (to.id != TypeId::bpchar || to.mod == from.mod)) {
            k.push_back(v);
            continue;
        }
        auto c = cast(v, SqlType{to.id, to.id == TypeId::bpchar ? to.mod : -1, to.elem}, pool, false);
        if (!c) {
            r.absent = true;
            return r;
        }
        // character(n)'s equality: trailing spaces not compared (K-R1).
        if (to.id == TypeId::bpchar && (from.id == TypeId::text || from.id == TypeId::varchar)) {
            k.push_back(*c);
            continue;
        }
        // Exact: the value back is the value (1.5 references no integer).
        auto back = cast(*c, unmodified(from), pool, false);
        if (!back || compare(*back, v) != 0) {
            r.absent = true;
            return r;
        }
        k.push_back(*c);
    }
    r.key = std::move(k);
    return r;
}

std::string fk_key_detail(const Table& t, const std::vector<int>& cols, RowRef row)
{
    std::string names, vals;
    for (size_t i = 0; i < cols.size(); i++) {
        names += (i ? ", " : "") + t.cols[size_t(cols[i])].name;
        vals += (i ? ", " : "") + format(row[size_t(cols[i])]).value_or("null");
    }
    return std::format("Key ({})=({})", names, vals);
}

// The parent's keys: by its key's index, else read once into a set (a key
// of several columns has no index, C10).
struct ParentKeys {
    std::optional<RowSet> set;
    // P1c4b: a partitioned parent's: its tree, each leaf's key (its index,
    // the key's columns in the index's order), the rows routed.
    struct LeafKey {
        uint64_t ctr{};               // 0: none (the whole table read)
        std::vector<uint32_t> from;   // the index's column j: the key's from[j]
    };
    std::shared_ptr<const PartTree> tree;
    bool tree_read{};
    std::unordered_map<uint64_t, LeafKey> leaves;
    Row row, in_root, k;
};

// P1c4b (docs/sql-fts-extensions-design.md): a partitioned table's key `key`
// (of tg.key's columns) looked up in the leaf its row goes to, by the leaf's
// key of those columns (RI_FKey_check's query on the partitioned table: its
// pruned scan); nullopt: no such key in the leaf (the whole table read).
Expected<std::optional<bool>> parent_has_parted(Storage& st, const FkTarget& tg, const Row& key, ParentKeys& c, Ctx& ctx)
{
    if (!c.tree_read) {
        LOGOS_TRY(c.tree, partition_tree(st, tg.parent->oid));
        c.tree_read = true;
        c.row.assign(tg.parent->cols.size(), Value{});
    }
    if (!c.tree) return std::optional<bool>{};
    const PartTree& tree = *c.tree;
    const Table& p = *tg.parent;
    for (size_t i = 0; i < tg.key->cols.size(); i++) c.row[size_t(tg.key->cols[i])] = key[i];
    const PartNode* failed = nullptr;
    LOGOS_TRY(uint64_t leaf, partition_route(tree, rel_row(tree, p.oid, tree.root->oid, c.row, c.in_root), ctx, &failed));
    if (!leaf) return std::optional<bool>{false};
    auto lk = c.leaves.find(leaf);
    if (lk == c.leaves.end()) {
        ParentKeys::LeafKey made;
        bool under = true;
        if (p.part_spec) {   // (a leaf of another subtree: not the referenced one's)
            auto sp = tree.spans.find(p.oid);
            auto tg_of = tree.tags.find(leaf);
            under = !(sp != tree.spans.end() && tg_of != tree.tags.end()
                      && (tg_of->second - 1 < sp->second.first || tg_of->second - 1 >= sp->second.second));
        }
        else {
            under = leaf == p.oid;
        }
        auto rel = tree.rels.find(leaf);
        if (!under) made.ctr = ~uint64_t(0);   // (no row of p)
        else if (rel != tree.rels.end() && rel->second.table) {
            const Table& lt = *rel->second.table;
            for (const auto& u: lt.uniques) {
                if (!u.ctr || u.invalid || u.cols.size() != tg.key->cols.size()) continue;
                std::vector<uint32_t> from;
                for (size_t j = 0; j < u.cols.size(); j++) {
                    const std::string& n = lt.cols[size_t(u.cols[j])].name;
                    auto at = std::ranges::find_if(tg.key->cols, [&](int x) { return p.cols[size_t(x)].name == n; });
                    if (at == tg.key->cols.end()) break;
                    from.push_back(uint32_t(at - tg.key->cols.begin()));
                }
                if (from.size() != u.cols.size()) continue;
                made.ctr = u.ctr;
                made.from = std::move(from);
                break;
            }
        }
        lk = c.leaves.emplace(leaf, std::move(made)).first;
    }
    const auto& [ctr, from] = lk->second;
    if (ctr == ~uint64_t(0)) return std::optional<bool>{false};
    if (!ctr) return std::optional<bool>{};
    c.k.resize(from.size());
    for (size_t j = 0; j < from.size(); j++) c.k[j] = key[from[j]];
    LOGOS_TRY(auto found, st.lookup(ctr, c.k));
    return std::optional<bool>{!found.empty()};
}

Expected<bool> parent_has(Storage& st, const FkTarget& tg, const Row& key, ParentKeys& cache, Ctx& ctx)
{
    if (tg.key->ctr) {
        LOGOS_TRY(auto found, st.lookup(tg.key->ctr, key));
        return !found.empty();
    }
    if (tg.parent->part_spec || tg.parent->partition()) [[unlikely]] {
        LOGOS_TRY(auto r, parent_has_parted(st, tg, key, cache, ctx));
        if (r) return *r;
    }
    if (!cache.set) {
        std::vector<SqlType> types;
        for (int c: tg.key->cols) types.push_back(tg.parent->cols[size_t(c)].type);
        cache.set.emplace(types);
        Row k(tg.key->cols.size());
        LOGOS_TRY_VOID(st.stream(*tg.parent, [&](int64_t, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            for (size_t i = 0; i < tg.key->cols.size(); i++) {
                k[i] = r[size_t(tg.key->cols[i])];
                if (k[i].null) return true;
            }
            LOGOS_TRY(bool fresh, cache.set->insert(k));
            (void)fresh;
            return true;
        }));
    }
    return cache.set->find(key) >= 0;
}

Unexpected fk_child_violation(const Storage& st, const Table& child, const ForeignKey& fk, const FkTarget& tg, RowRef row, bool mixed)
{
    const auto msg = std::format("insert or update on table \"{}\" violates foreign key constraint \"{}\"", child.name, fk.name);
    if (mixed) {
        return about(sql_error_detail("23503", msg, "MATCH FULL does not allow mixing of null and nonnull key values."),
                     rel_object(&st, child, {}, fk.name));
    }
    const bool hidden = st.hides_keys(child.oid);   // G16 (ri_ReportViolation: the referencing table's)
    return about(sql_error_detail("23503", msg, std::format("{} is not present in table \"{}\".",
                                                             hidden ? std::string("Key") : fk_key_detail(child, tg.child_cols, row), tg.parent->name)),
                 rel_object(&st, child, {}, fk.name));
}

// FK3: the transaction's deferred checks, when the statement is in a
// transaction block (outside one every check is the statement's).
FkDeferred* defer_of(Ctx& ctx)
{
    // K-R2: outside a block too: the statement's own transaction (a
    // function's, a procedure's between its COMMITs) checks them at its end.
    if (!ctx.session || !ctx.st) return nullptr;
    return ctx.session->fk_deferred();
}

// A deferred check's key kept (in the parent's key order and types).
Expected<void> defer_key(Ctx& ctx, FkDeferred& d, const ForeignKey& fk, char side, const FkTarget& tg, const Row& key)
{
    const auto at = std::make_tuple(fk.oid, side, ctx.session->subtransaction());
    auto it = d.pending.find(at);
    if (it == d.pending.end()) {
        std::vector<SqlType> types;
        for (int c: tg.key->cols) types.push_back(tg.parent->cols[size_t(c)].type);
        it = d.pending.emplace(at, Rows(types)).first;
    }
    LOGOS_TRY(uint32_t n, it->second.append(key));
    (void)n;
    return {};
}

// P1c4a: the foreign keys of each leaf under the partitioned `t` are the
// clones of `t`'s (no partition's own, none deferrable or not valid): `t`'s
// keys check its rows as the leaves' would, a violation named by its leaf.
bool fk_leaves_are_clones(Storage& st, const Table& t)
{
    for (const auto& f: t.fkeys) {
        if (f.deferrable || !f.validated) return false;
    }
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return false;
    auto sp = (*tree)->spans.find(t.oid);
    if (sp == (*tree)->spans.end()) return false;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto rel = (*tree)->rels.find((*tree)->leaves[i]);
        if (rel == (*tree)->rels.end() || !rel->second.table) return false;
        const auto& fks = rel->second.table->fkeys;
        if (fks.size() != t.fkeys.size() || std::ranges::any_of(fks, [](const ForeignKey& f) { return f.parent_fk.empty(); })) return false;
    }
    return true;
}

// P1c4a: a violation by `row` of the partitioned `t`'s key `fk`: its leaf's
// (the leaf's clone of `fk`, the row as the leaf's).
Unexpected fk_child_violation_parted(Storage& st, const Table& t, const ForeignKey& fk, const FkTarget& tg, const Row& row, bool mixed, Ctx& ctx)
{
    auto tree = partition_tree(st, t.oid);
    if (tree && *tree) {
        const PartTree& pt = **tree;
        Row in_root, in_leaf;
        auto leaf = partition_route(pt, rel_row(pt, t.oid, pt.root->oid, row, in_root), ctx, nullptr);
        auto rel = leaf && *leaf ? pt.rels.find(*leaf) : pt.rels.end();
        if (rel != pt.rels.end() && rel->second.table) {
            const Table& lt = *rel->second.table;
            for (const auto& g: lt.fkeys) {
                // Up the clones' parents to `t`'s.
                std::string n = g.parent_fk;
                for (auto at = st.table_of_rid(lt.part_parent); at && at->oid != t.oid;) {
                    auto f = std::ranges::find(at->fkeys, n, &ForeignKey::name);
                    if (f == at->fkeys.end()) break;
                    n = f->parent_fk;
                    at = at->partition() ? st.table_of_rid(at->part_parent) : nullptr;
                }
                if (n != fk.name) continue;
                auto ltg = fk_target(st, lt, g);
                if (!ltg) break;
                return fk_child_violation(st, lt, g, *ltg, rel_row(pt, t.oid, *leaf, row, in_leaf), mixed);
            }
        }
    }
    return fk_child_violation(st, t, fk, tg, row, mixed);
}

Expected<void> fk_check_children(Storage& st, const Table& child, const Rows& rows, const Rows* olds, Ctx& ctx, bool now)
{
    // P1c4a: a partitioned table's rows are checked by their leaves' keys
    // (by its own when the leaves' are their clones).
    const bool parted = child.part_spec != nullptr;
    if (parted) [[unlikely]] {
        if (!fk_leaves_are_clones(st, child)) return fk_check_parted(st, child, rows, olds, ctx, now);
    }
    if (child.fkeys.empty()) return {};
    auto violation = [&](const ForeignKey& fk, const FkTarget& tg, const Row& r, bool mixed) -> Unexpected {
        if (parted) [[unlikely]] return fk_child_violation_parted(st, child, fk, tg, r, mixed, ctx);
        return fk_child_violation(st, child, fk, tg, r, mixed);
    };
    // session_replication_role = replica: no check (a validation's is not a trigger's).
    if (!now && ctx.session && ctx.session->replica_role()) return {};
    Row r(child.cols.size()), o(child.cols.size());
    TextPool pool;
    // `now`: a validation of the rows there (ADD CONSTRAINT, VALIDATE), never deferred.
    FkDeferred* defer = now ? nullptr : defer_of(ctx);
    for (const auto& fk: child.fkeys) {
        if (!fk.enforced) continue;
        LOGOS_TRY(auto tg, fk_target(st, child, fk));
        const bool later = defer && defer->deferred(fk);
        ParentKeys cache;
        for (size_t i = 0; i < rows.size(); i++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows.decode(i, r);
            if (olds) {
                olds->decode(i, o);
                bool same = true;
                for (int c: tg.child_cols) same = same && compare(r[size_t(c)], o[size_t(c)]) == 0 && r[size_t(c)].null == o[size_t(c)].null;
                if (same) continue;
            }
            LOGOS_TRY(auto k, child_key(tg, fk, child, r, pool));
            if (k.mixed) return violation(fk, tg, r, true);
            if (k.absent) return violation(fk, tg, r, false);
            if (!k.key) continue;
            if (later) {
                LOGOS_TRY_VOID(defer_key(ctx, *defer, fk, 'c', tg, *k.key));
                continue;
            }
            LOGOS_TRY(bool there, parent_has(st, tg, *k.key, cache, ctx));
            if (!there) return violation(fk, tg, r, false);
        }
    }
    return {};
}

// P1c4a (docs/sql-fts-extensions-design.md): rows written through the
// partitioned table `t` checked by the foreign keys of their leaves (the
// parent's clones and the leaves' own: RI_FKey_check on the leaf, its errors
// naming it), each leaf's rows as its own, in the order of their leaves'
// first rows. An UPDATE's row that moved to another leaf is checked whole.
Expected<void> fk_check_parted(Storage& st, const Table& t, const Rows& rows, const Rows* olds, Ctx& ctx, bool now)
{
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return {};
    if (std::ranges::none_of(tree->rels, [](const auto& r) { return r.second.table && !r.second.table->fkeys.empty(); })) return {};
    struct Group {
        std::shared_ptr<const Table> leaf;
        Rows rows, olds;   // the rows staying in the leaf, and theirs before
        Rows moved;        // the rows come from another leaf (or inserted)
    };
    std::vector<Group> groups;
    std::unordered_map<uint64_t, size_t> at;
    Row r(t.cols.size()), o(t.cols.size()), in_root, in_leaf;
    auto route = [&](const Row& row) -> Expected<uint64_t> {
        return partition_route(*tree, rel_row(*tree, t.oid, tree->root->oid, row, in_root), ctx, nullptr);
    };
    for (size_t i = 0; i < rows.size(); i++) {
        rows.decode(i, r);
        LOGOS_TRY(uint64_t leaf, route(r));
        auto rel = tree->rels.find(leaf);
        if (!leaf || rel == tree->rels.end() || !rel->second.table || rel->second.table->fkeys.empty()) continue;
        auto [g, made] = at.try_emplace(leaf, groups.size());
        if (made) {
            const Table& lt = *rel->second.table;
            std::vector<SqlType> types;
            for (const auto& c: lt.cols) types.push_back(c.type);
            groups.push_back(Group{rel->second.table, Rows(types), Rows(types), Rows(types)});
        }
        Group& gr = groups[g->second];
        bool stays = false;
        if (olds) {
            olds->decode(i, o);
            LOGOS_TRY(uint64_t was, route(o));
            stays = was == leaf;
        }
        if (stays) {
            LOGOS_TRY(uint32_t n1, gr.rows.append(rel_row(*tree, t.oid, leaf, r, in_leaf)));
            LOGOS_TRY(uint32_t n2, gr.olds.append(rel_row(*tree, t.oid, leaf, o, in_leaf)));
            (void)n1, (void)n2;
        }
        else {
            LOGOS_TRY(uint32_t n, gr.moved.append(rel_row(*tree, t.oid, leaf, r, in_leaf)));
            (void)n;
        }
    }
    for (const auto& g: groups) {
        if (g.moved.size()) { LOGOS_TRY_VOID(fk_check_children(st, *g.leaf, g.moved, nullptr, ctx, now)); }
        if (g.rows.size()) { LOGOS_TRY_VOID(fk_check_children(st, *g.leaf, g.rows, &g.olds, ctx, now)); }
    }
    return {};
}

Expected<void> child_refs_init(Storage& st, ChildRefs& cr)
{
    LOGOS_TRY(cr.tg, fk_target(st, *cr.child, *cr.fk));
    const auto key = rel_key(cr.child->schema, cr.child->name);
    const size_t n = cr.tg.child_cols.size();
    cr.pad.assign(n, false);
    for (size_t i = 0; i < n; i++) {
        const TypeId c = cr.child->cols[size_t(cr.tg.child_cols[cr.tg.order[i]])].type.id;
        const TypeId p = cr.tg.parent->cols[size_t(cr.tg.key->cols[i])].type.id;
        cr.pad[i] = (c == TypeId::text || c == TypeId::varchar) && p == TypeId::bpchar;
        cr.any_pad |= cr.pad[i];
    }
    if (cr.any_pad) return {};
    auto try_cols = [&](const std::vector<int>& cols) -> std::optional<std::vector<size_t>> {
        if (cols.size() < n) return std::nullopt;
        std::vector<size_t> order;
        for (size_t i = 0; i < n; i++) {
            auto it = std::ranges::find(cr.tg.child_cols, cols[i]);
            if (it == cr.tg.child_cols.end()) return std::nullopt;
            const size_t fkpos = size_t(it - cr.tg.child_cols.begin());
            order.push_back(size_t(std::ranges::find(cr.tg.order, fkpos) - cr.tg.order.begin()));
        }
        return order;
    };
    for (const Index* ix: st.contents().indexes) {
        if (ix->table != key || !ix->ctr || ix->gin) continue;
        if (auto o = try_cols(ix->cols)) {
            cr.index = ix;
            cr.index_order = std::move(*o);
            return {};
        }
    }
    // A unique key of the child over them has an index too (one column's: C10).
    for (const auto& u: cr.child->uniques) {
        if (!u.ctr) continue;
        if (auto o = try_cols(u.cols)) {
            cr.unique_index.ctr = u.ctr;
            cr.unique_index.cols = u.cols;
            cr.index = &cr.unique_index;
            cr.index_order = std::move(*o);
            return {};
        }
    }
    return {};
}

// The child's rows that reference `key` (the parent's order and types).
Expected<std::vector<int64_t>> child_rows(Storage& st, ChildRefs& cr, const Row& key, Ctx& ctx)
{
    TextPool pool;
    const Table& child = *cr.child;
    // The key in the child's types (exact, else no child value equals it).
    Row in_child(key.size());
    auto trimmed = [](const Value& v) {
        std::string_view x = v.s;
        while (!x.empty() && x.back() == ' ') x.remove_suffix(1);
        return Value::of_text(v.type, x);
    };
    for (size_t i = 0; i < key.size(); i++) {
        const int cc = cr.tg.child_cols[cr.tg.order[i]];
        const SqlType to = child.cols[size_t(cc)].type;
        if (cr.any_pad && cr.pad[i]) {
            in_child[i] = trimmed(Value::of_text(to.id, key[i].s));
            continue;
        }
        if (to.id == key[i].type) {
            in_child[i] = key[i];
            continue;
        }
        auto c = cast(key[i], unmodified(to), pool, false);
        if (!c) return std::vector<int64_t>{};
        auto back = cast(*c, cr.tg.parent->cols[size_t(cr.tg.key->cols[i])].type, pool, false);
        if (!back || compare(*back, key[i]) != 0) return std::vector<int64_t>{};
        in_child[i] = *c;
    }
    if (cr.index) {
        Row probe;
        for (size_t i = 0; i < cr.index_order.size(); i++) probe.push_back(in_child[cr.index_order[i]]);
        if (probe.size() == cr.index->cols.size()) return st.lookup(cr.index->ctr, probe);
        return st.lookup(cr.index->ctr, probe, nullptr, false, nullptr, false);
    }
    if (!cr.set) {
        std::vector<SqlType> types;
        for (size_t i = 0; i < key.size(); i++) types.push_back(child.cols[size_t(cr.tg.child_cols[cr.tg.order[i]])].type);
        cr.set.emplace(types);
        Row k(key.size());
        LOGOS_TRY_VOID(st.stream(child, [&](int64_t id, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            for (size_t i = 0; i < key.size(); i++) {
                k[i] = r[size_t(cr.tg.child_cols[cr.tg.order[i]])];
                if (k[i].null) return true;
                if (cr.any_pad && cr.pad[i]) k[i] = trimmed(k[i]);
            }
            LOGOS_TRY(auto fi, cr.set->find_or_insert(k));
            if (cr.set_ids.size() <= fi.first) cr.set_ids.resize(fi.first + 1);
            cr.set_ids[fi.first].push_back(id);
            return true;
        }));
    }
    const int64_t at = cr.set->find(in_child);
    if (at < 0) return std::vector<int64_t>{};
    return cr.set_ids[size_t(at)];
}

// An UPDATE's rows written (`ids` changed from `olds` to `news`): their
// unique keys checked over the state after the update (by the index, or by
// `kept`, the rows not changed, read here when null), then the writes; rows
// whose RID changes (a clustered table's key) removed first, then inserted
// (T-f). `between`: run after the checks, before the writes (RETURNING).
// The new RIDs into `ids`.
// P1e (docs/sql-fts-extensions-design.md): a partitioned table's rows are its
// leaves'. The leaf a row goes to (the route's), its tag; none: no leaf.
Expected<PartRoute> row_route(Storage& st, const Table& t, const Row& row, Ctx& ctx)
{
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return PartRoute{};
    const PartNode* failed = nullptr;
    Row in_root;
    const Row& rr = rel_row(*tree, t.oid, tree->root->oid, row, in_root);
    LOGOS_TRY(uint64_t leaf, partition_route(*tree, rr, ctx, &failed));
    if (!leaf) {
        if (failed) return Unexpected(no_partition(t, rr, failed, ctx).error());
        return PartRoute{};
    }
    auto r = tree->rels.find(leaf);
    if (r == tree->rels.end()) return PartRoute{};
    return PartRoute{r->second.table, r->second.tag, !tree->orders.empty() && !col_map(*tree, t.oid, leaf).same()};
}

// E4: a row of `t` as its leaf's (`row` itself when the route says the same order).
const Row& leaf_row(Storage& st, const Table& t, const PartRoute& lf, const Row& row, Row& scratch)
{
    if (!lf.reordered) [[likely]] return row;
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return row;
    return rel_row(**tree, t.oid, lf.table->oid, row, scratch);
}

// P1c2a: a unique key's violation by `row` of `t`: a partitioned table's
// names its leaf's key (ExecInsertIndexTuples on the leaf: its index, its
// table, the row as the leaf's).
Unexpected duplicate_in(Storage* st, const Table& t, const UniqueKey& u, const Row& row, Ctx& ctx)
{
    if (t.part_spec && st) [[unlikely]] {
        auto lf = row_route(*st, t, row, ctx);
        if (lf && lf->table) {
            const Table& leaf = *lf->table;
            for (int pass = 0; pass < 2; pass++)   // (P1c2b: of its kind first; a UNIQUE may be attached to a PRIMARY KEY)
            for (const auto& lu: leaf.uniques) {
                if (lu.index != u.index || (pass == 0 && lu.primary != u.primary) || lu.cols.size() != u.cols.size()) continue;
                bool same = true;
                for (size_t j = 0; j < u.cols.size(); j++) same &= leaf.cols[size_t(lu.cols[j])].name == t.cols[size_t(u.cols[j])].name;
                if (!same) continue;
                Row scratch;
                return duplicate(st, leaf, lu, leaf_row(*st, t, *lf, row, scratch));
            }
        }
    }
    return duplicate(st, t, u, row);
}

Error no_leaf(const Table& t)
{
    return sql_error("23514", std::format("no partition of relation \"{}\" found for row", t.name)).error();
}

// A row written: a partitioned table's into its leaf (its RID tagged), the
// route check_row gave (Ctx::route_out) or its own.
Expected<int64_t> row_insert(Storage& st, Table& t, const Row& row, Ctx& ctx, const PartRoute* given)
{
    if (!t.part_spec) [[likely]] return st.insert(t, row);
    PartRoute lf;
    if (given && given->table) lf = *given;
    else { LOGOS_TRY(lf, row_route(st, t, row, ctx)); }
    if (!lf.table) return Unexpected(no_leaf(t));
    if (lf.reordered) [[unlikely]] {
        Row scratch;
        LOGOS_TRY(int64_t id, st.insert(*lf.table, leaf_row(st, t, lf, row, scratch)));
        return part_rid(lf.tag, id);
    }
    LOGOS_TRY(int64_t id, st.insert(*lf.table, row));
    return part_rid(lf.tag, id);
}

// A row replaced: a partitioned table's in its leaf, or (ExecCrossPartitionUpdate)
// removed from it and inserted into the leaf its new values go to.
Expected<int64_t> row_update(Storage& st, Table& t, int64_t rid, const Row& row, const Row& old, Ctx& ctx)
{
    if (!t.part_spec) [[likely]] return st.update(t, rid, row, old);
    LOGOS_TRY(auto lf, row_route(st, t, row, ctx));
    if (!lf.table) return Unexpected(no_leaf(t));
    if (lf.tag == part_tag(rid)) return st.update(t, rid, row, old);
    LOGOS_TRY_VOID(st.remove(t, rid, old));
    Row scratch;
    LOGOS_TRY(int64_t id, st.insert(*lf.table, leaf_row(st, t, lf, row, scratch)));
    return part_rid(lf.tag, id);
}

// n rows appended (C15): a partitioned table's each leaf's in a batch, by
// their routes' tags when given (check_row's), else routed here.
Expected<void> rows_append(Storage& st, Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at, Ctx& ctx,
                           const uint32_t* tags)
{
    if (!t.part_spec) [[likely]] return st.append_rows(t, n, row_at);
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return Unexpected(no_leaf(t));
    std::vector<std::pair<uint32_t, uint32_t>> at;   // (tag, row)
    at.reserve(n);
    if (tags) {
        for (size_t i = 0; i < n; i++) at.emplace_back(tags[i], uint32_t(i));
    }
    else {
        Row row(t.cols.size());
        for (size_t i = 0; i < n; i++) {
            row_at(i, row);
            LOGOS_TRY(auto lf, row_route(st, t, row, ctx));
            if (!lf.table) return Unexpected(no_leaf(t));
            at.emplace_back(lf.tag, uint32_t(i));
        }
    }
    std::ranges::stable_sort(at, {}, &std::pair<uint32_t, uint32_t>::first);
    for (size_t b = 0; b < at.size();) {
        size_t e = b;
        while (e < at.size() && at[e].first == at[b].first) e++;
        const uint32_t tag = at[b].first;
        if (!tag || tag > tree->leaves.size()) return Unexpected(no_leaf(t));
        auto r = tree->rels.find(tree->leaves[tag - 1]);
        if (r == tree->rels.end() || !r->second.table) return Unexpected(no_leaf(t));
        const auto m = tree->orders.empty() ? ColMap{} : col_map(*tree, t.oid, tree->leaves[tag - 1]);   // E4
        if (m.same()) [[likely]] {
            LOGOS_TRY_VOID(st.append_rows(*r->second.table, e - b, [&](size_t i, Row& x) { row_at(at[b + i].second, x); }));
        }
        else {
            Row tr(t.cols.size());
            LOGOS_TRY_VOID(st.append_rows(*r->second.table, e - b, [&](size_t i, Row& x) {
                row_at(at[b + i].second, tr);
                m.apply(tr, x);
            }));
        }
        b = e;
    }
    return {};
}

// A key of a partitioned table is its leaves' (it has their keys' columns:
// a row's key is in one leaf).
bool key_indexed(const Table& t, const UniqueKey& u) noexcept
{
    return u.ctr || t.part_spec;
}

// The rows whose key `u` is `key`: its index's; a partitioned table's its
// leaf's (its tag), the leaf read when its key has no index.
Expected<std::vector<int64_t>> key_rows_parted(Storage& st, const Table& t, const UniqueKey& u, std::span<const Value> key, Ctx& ctx)
{
    Row row(t.cols.size());
    for (size_t i = 0; i < t.cols.size(); i++) row[i] = Value::null_of(t.cols[i].type.id);
    for (size_t j = 0; j < u.cols.size(); j++) row[size_t(u.cols[j])] = key[j];
    auto lf = row_route(st, t, row, ctx);
    if (!lf || !lf->table) return std::vector<int64_t>{};
    const Table& leaf = *lf->table;
    // E4: the key's columns' positions in the leaf.
    std::vector<int> lcols = u.cols;
    if (lf->reordered) {
        for (auto& c: lcols) c = leaf.find(t.cols[size_t(c)].name);
    }
    std::vector<int64_t> r;
    for (const auto& lu: leaf.uniques) {
        if (lu.cols != lcols || !lu.ctr) continue;
        LOGOS_TRY(auto ids, st.lookup(lu.ctr, key));
        for (int64_t id: ids) r.push_back(part_rid(lf->tag, id));
        return r;
    }
    LOGOS_TRY_VOID(st.stream(leaf, [&](int64_t id, RowRef x) -> Expected<bool> {
        for (size_t j = 0; j < lcols.size(); j++) {
            if (lcols[j] < 0) return true;
            const Value& v = x[size_t(lcols[j])];
            if (v.null || compare(v, key[j]) != 0) return true;
        }
        r.push_back(part_rid(lf->tag, id));
        return true;
    }));
    return r;
}

Expected<void> write_updates(Storage& st, Table& t, std::vector<int64_t>& ids, const Rows& olds, const Rows& news,
                             const Rows* kept, Ctx& ctx, const std::function<Expected<void> ()>& between)
{
    Row r(t.cols.size()), nr(t.cols.size());
    std::unordered_set<int64_t> changed_ids(ids.begin(), ids.end());
    std::optional<Rows> read_kept;
    bool keep_needed = false;
    for (const auto& u: t.uniques) keep_needed |= !key_indexed(t, u);
    if (!kept && keep_needed) {
        read_kept.emplace(types_of(t));
        LOGOS_TRY_VOID(st.stream(t, [&](int64_t id, RowRef row) -> Expected<bool> {
            if (changed_ids.contains(id)) return true;
            LOGOS_TRY(uint32_t n, read_kept->append(row));
            (void)n;
            return true;
        }));
        kept = &*read_kept;
    }
    if (t.part_spec) [[unlikely]] {
        // P1c2b: a partitioned table's: its new rows' leaves' keys.
        LOGOS_TRY(auto lk, LeafKeys::of(st, t));
        for (size_t i = 0; lk.keyed && i < news.size(); i++) {
            news.decode(i, nr);
            LOGOS_TRY_VOID(lk.check(nr, ctx, nullptr, &changed_ids));
        }
    }
    for (const auto& u: t.uniques) {
        if (t.part_spec) break;   // (P1c2b: its leaves')
        RowSet set = key_set(t, u);
        if (!key_indexed(t, u)) {
            for (size_t i = 0; i < kept->size(); i++) {
                kept->decode(i, r);
                if (auto k = key_of(u, r)) {
                    LOGOS_TRY(bool fresh, set.insert(*k));
                    (void)fresh;
                }
            }
        }
        for (size_t i = 0; i < news.size(); i++) {
            news.decode(i, nr);
            if (auto k = key_of(u, nr)) {
                LOGOS_TRY(bool fresh, set.insert(*k));
                if (!fresh) return duplicate_in(&st, t, u, nr, ctx);
                if (key_indexed(t, u)) {
                    LOGOS_TRY(auto found, key_rows(st, t, u, *k, ctx));
                    for (auto x: found) {
                        if (!changed_ids.contains(x)) return duplicate_in(&st, t, u, nr, ctx);
                    }
                }
            }
        }
    }
    if (between) {
        LOGOS_TRY_VOID(between());
    }
    std::vector<uint8_t> moved(ids.size());
    for (size_t i = 0; i < ids.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        olds.decode(i, r);
        news.decode(i, nr);
        if (st.moves(t, r, nr)) {
            moved[i] = 1;
            LOGOS_TRY_VOID(st.remove(t, ids[i], r));
        }
    }
    for (size_t i = 0; i < ids.size(); i++) {
        if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        olds.decode(i, r);
        news.decode(i, nr);
        if (moved[i]) {
            LOGOS_TRY(ids[i], st.insert(t, nr));
        }
        else {
            LOGOS_TRY(ids[i], row_update(st, t, ids[i], nr, r, ctx));
        }
    }
    return {};
}

// P1c4b: the relations of `t`'s tree a write to `t` reaches that foreign keys
// reference: true when one does (a plain table: its own).
bool fk_referenced(Storage& st, const Table& t)
{
    if (!t.part_spec && !t.partition()) [[likely]] return !st.referencing(t.oid).empty();
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return !st.referencing(t.oid).empty();
    for (const auto& [oid, node]: (*tree)->nodes) {
        if (!st.referencing(oid).empty()) return true;
    }
    for (uint64_t leaf: (*tree)->leaves) {
        if (!st.referencing(leaf).empty()) return true;
    }
    return false;
}

Expected<void> fk_check_parent(Storage& st, const Table& parent, const Rows& olds, const Rows* news, Ctx& ctx, Prepared* p_stmt)
{
    if (!parent.part_spec && !parent.partition()) [[likely]] return fk_check_parent_of(st, parent, olds, news, ctx, p_stmt, nullptr);
    // P1c4b: each row by its leaf, checked by the foreign keys of the leaf
    // and of each of its ancestors (the row as theirs).
    if (!fk_referenced(st, parent)) return {};
    LOGOS_TRY(auto tree, partition_tree(st, parent.oid));
    if (!tree) return fk_check_parent_of(st, parent, olds, news, ctx, p_stmt, nullptr);
    // A row an UPDATE moves to another leaf: PostgreSQL fires its foreign
    // keys' update on the statement's relation (ExecCrossPartitionUpdateForeignKey:
    // its errors name it), a deletion on the levels below it.
    std::vector<std::pair<uint64_t, bool>> order;   // (leaf, moved)
    std::map<std::pair<uint64_t, bool>, std::vector<uint32_t>> by_leaf;
    Row o(parent.cols.size()), n(parent.cols.size()), in_root, x;
    for (size_t i = 0; i < olds.size(); i++) {
        olds.decode(i, o);
        LOGOS_TRY(uint64_t leaf, partition_route(*tree, rel_row(*tree, parent.oid, tree->root->oid, o, in_root), ctx, nullptr));
        if (!leaf) continue;
        bool moved = false;
        if (news) {
            news->decode(i, n);
            LOGOS_TRY(uint64_t to, partition_route(*tree, rel_row(*tree, parent.oid, tree->root->oid, n, in_root), ctx, nullptr));
            moved = to != leaf;
        }
        auto [it, made] = by_leaf.try_emplace({leaf, moved});
        if (made) order.push_back({leaf, moved});
        it->second.push_back(uint32_t(i));
    }
    for (const auto& [leaf, moved]: order) {
        auto rel = tree->rels.find(leaf);
        if (rel == tree->rels.end()) continue;
        const FkLeafNaming naming{rel->second.name, leaf}, at_target{parent.name, parent.oid, true};
        // The leaf, then its ancestors up to the root.
        std::vector<uint64_t> levels{leaf};
        for (uint64_t at = leaf;;) {
            auto up = tree->parent.find(at);
            if (up == tree->parent.end()) break;
            at = up->second.first->oid;
            levels.push_back(at);
        }
        bool above = false;   // a level at or above the statement's relation
        for (uint64_t lv: levels) {
            above = above || lv == parent.oid;
            if (st.referencing(lv).empty()) continue;
            if (moved && !above && lv != leaf) {   // ExecCrossPartitionUpdateForeignKey's
                auto at = st.table_of_rid(lv);
                return sql_error_detail_hint("0A000", "cannot move tuple across partitions when a non-root ancestor of the source partition is "
                                                      "directly referenced in a foreign key",
                                             std::format("A foreign key points to ancestor \"{}\" but not the root ancestor \"{}\".",
                                                         at ? at->name : std::string(), parent.name),
                                             std::format("Consider defining the foreign key on table \"{}\".", parent.name));
            }
            auto lt = st.table_of_rid(lv);
            if (!lt) continue;
            const bool update = news && (!moved || above);
            std::vector<SqlType> types;
            for (const auto& c: lt->cols) types.push_back(c.type);
            Rows lo(types), ln(types);
            for (uint32_t i: by_leaf[{leaf, moved}]) {
                olds.decode(i, o);
                LOGOS_TRY(uint32_t k, lo.append(rel_row(*tree, parent.oid, lv, o, x)));
                if (update) {
                    news->decode(i, n);
                    LOGOS_TRY(k, ln.append(rel_row(*tree, parent.oid, lv, n, x)));
                }
                (void)k;
            }
            LOGOS_TRY_VOID(fk_check_parent_of(st, *lt, lo, update ? &ln : nullptr, ctx, p_stmt, moved && above ? &at_target : &naming));
        }
    }
    return {};
}

Expected<void> fk_check_parent_of(Storage& st, const Table& parent, const Rows& olds, const Rows* news, Ctx& ctx, Prepared* p_stmt,
                                  const FkLeafNaming* naming)
{
    if (std::ranges::none_of(st.referencing(parent.oid), [](const auto& r) { return r.second->enforced; })) return {};
    // session_replication_role = replica: neither the checks nor the actions.
    if (ctx.session && ctx.session->replica_role()) return {};
    struct Item {
        std::shared_ptr<const Table> table;
        const Rows* olds{};
        const Rows* news{};
        std::shared_ptr<Rows> own_olds, own_news;   // a cascade's
    };
    std::vector<Item> work{{st.table_of_rid(parent.oid), &olds, news, {}, {}}};
    TextPool pool;
    std::vector<SqlType> pts;
    Binder binder(st, pool, pts);

    // A key of the parent's row `o` for the fk's unique key; none: a NULL.
    auto key_of_row = [](const FkTarget& tg, const Row& o) -> std::optional<Row> {
        Row key;
        for (int c: tg.key->cols) {
            if (o[size_t(c)].null) return std::nullopt;
            key.push_back(o[size_t(c)]);
        }
        return key;
    };
    // A parent's key changed: PostgreSQL's ri_KeysEqual of a referenced
    // table, by the values' images (datum_image_eq): -0 to 0, 1.0 to 1.00 is a
    // change a cascade takes to the children.
    auto changed = [](const FkTarget& tg, const Row& o, const Row& n) {
        for (int c: tg.key->cols) {
            const Value& a = n[size_t(c)];
            const Value& b = o[size_t(c)];
            if (a.null || b.null || compare(a, b) != 0) return true;
            if ((a.type == TypeId::float8 || a.type == TypeId::float4) && std::signbit(a.f) != std::signbit(b.f)) return true;
            if (a.type == TypeId::numeric && format(a) != format(b)) return true;
        }
        return false;
    };
    auto still_referenced = [&](const Table& p, const std::shared_ptr<const Table>& child, const ForeignKey* fk, const Row& o,
                                const FkTarget& tg, bool restrict, const std::string& context) -> Unexpected {
        // PostgreSQL's ri_ReportViolation: RESTRICT's own words.
        // P1c4b: a partition's: its leaf's name, the key's constraint for it.
        const bool first = naming && p.oid == parent.oid;
        const std::string& pname = first ? naming->shown : p.name;
        const std::string fname = first ? naming->name_for(*fk, p) : fk->name;
        auto e = restrict
            ? sql_error_detail("23503", std::format("update or delete on table \"{}\" violates RESTRICT setting of foreign key constraint \"{}\" on table \"{}\"",
                                                    pname, fname, child->name),
                               std::format("{} is referenced from table \"{}\".", fk_key_detail(p, tg.parent_cols, o), child->name))
            : sql_error_detail("23503", std::format("update or delete on table \"{}\" violates foreign key constraint \"{}\" on table \"{}\"",
                                                    pname, fname, child->name),
                               std::format("{} is still referenced from table \"{}\".",
                                           st.hides_keys(p.oid) ? std::string("Key") : fk_key_detail(p, tg.parent_cols, o), child->name));
        e = about(std::move(e), rel_object(&st, *child, {}, fk->name));   // ri_ReportViolation's: the referencing table's
        if (context.empty()) return e;
        return Unexpected(with_context(std::move(e.error()), context));
    };
    // The statement ri_triggers runs for an action (its CONTEXT line).
    auto action_sql = [&](const Table& child, const FkTarget& tg, const ForeignKey& fk, char action, bool update) {
        std::string t = "\"" + st.schema_name(child.schema) + "\".\"" + child.name + "\"";
        const size_t n = tg.child_cols.size();
        std::string r, where;
        size_t param = 1;
        if (action == 'c' && !update) {
            r = "DELETE FROM ONLY " + t;
        }
        else {
            r = "UPDATE ONLY " + t + " SET";
            std::vector<int> set_cols = tg.child_cols;
            if (action != 'c' && !update && !fk.delete_set_cols.empty()) {
                set_cols.clear();
                for (int16_t a: fk.delete_set_cols) set_cols.push_back(column_at(child, a));
            }
            for (size_t i = 0; i < set_cols.size(); i++) {
                r += std::format("{} \"{}\" = {}", i ? "," : "", child.cols[size_t(set_cols[i])].name,
                                 action == 'c' ? std::format("${}", param++) : action == 'n' ? "NULL" : "DEFAULT");
            }
        }
        // ri_GenerateQual: the child's column cast to the equality's type
        // when it is not it (the parent key's operator family has no
        // operator of the two types).
        auto cast_to = [](TypeId c, TypeId pk) -> std::string_view {
            const TypeId op = pk == TypeId::varchar ? TypeId::text : pk;
            if (c == op) return {};
            if ((is_integer(c) && is_integer(op)) || (is_float(c) && is_float(op))) return {};
            switch (op) {
                case TypeId::text: return "pg_catalog.text";
                case TypeId::bpchar: return "pg_catalog.bpchar";
                case TypeId::numeric: return "pg_catalog.\"numeric\"";
                case TypeId::float8: return "pg_catalog.float8";
                case TypeId::float4: return "pg_catalog.float4";
                default: return {};
            }
        };
        for (size_t i = 0; i < n; i++) {
            const int cc = tg.child_cols[i];
            const auto to = cast_to(child.cols[size_t(cc)].type.id, tg.parent->cols[size_t(tg.parent_cols[i])].type.id);
            where += std::format(" {} ${} OPERATOR(pg_catalog.=) \"{}\"{}{}", i ? "AND" : "WHERE", param++, child.cols[size_t(cc)].name,
                                 to.empty() ? "" : "::", to);
        }
        return "SQL statement \"" + r + where + "\"";
    };
    auto in_context = [](Expected<void> r, const std::string& context) -> Expected<void> {
        if (r || context.empty()) return r;
        return Unexpected(with_context(std::move(r.error()), context));
    };

    for (size_t w = 0; w < work.size(); w++) {
        const Table& p = *work[w].table;
        const Rows& wolds = *work[w].olds;
        const Rows* wnews = work[w].news;
        Row o(p.cols.size()), n(p.cols.size());
        auto refs = st.referencing(p.oid);
        std::erase_if(refs, [](const auto& r) { return !r.second->enforced; });
        std::ranges::sort(refs, {}, [](const auto& r) { return r.second->oid; });
        // The actions (L2).
        for (auto& [child_c, fk]: refs) {
            const char action = wnews ? fk->on_update : fk->on_delete;
            if (action == 'a' || action == 'r') continue;
            auto child = st.table(rel_key(child_c->schema, child_c->name));   // the writable one, as it is now
            ChildRefs cr{child, fk};
            LOGOS_TRY_VOID(child_refs_init(st, cr));
            // The child's rows to change, each once, with the parent's row that was theirs.
            std::vector<int64_t> ids;
            std::vector<size_t> from;
            std::unordered_set<int64_t> seen;
            bool keyed = false;   // a parent's key removed or changed: the action's statement runs
            for (size_t i = 0; i < wolds.size(); i++) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                wolds.decode(i, o);
                auto key = key_of_row(cr.tg, o);
                if (!key) continue;
                if (wnews) {
                    wnews->decode(i, n);
                    if (!changed(cr.tg, o, n)) continue;
                }
                keyed = true;
                LOGOS_TRY(auto found, child_rows(st, cr, *key, ctx));
                for (int64_t id: found) {
                    if (!seen.insert(id).second) continue;
                    ids.push_back(id);
                    from.push_back(i);
                }
            }
            if (!keyed) continue;
            // The columns an UPDATE of the child sets: the key's (CASCADE),
            // NULL's or the defaults' (SET NULL, SET DEFAULT, their lists).
            std::vector<int> set_cols;
            if (action != 'c' && !wnews && !fk->delete_set_cols.empty()) {
                for (int16_t a: fk->delete_set_cols) set_cols.push_back(column_at(*child, a));
            }
            else {
                set_cols = cr.tg.child_cols;
            }
            const bool del = action == 'c' && !wnews;
            // Its CONTEXT: the action's statement alone (a cascade's own
            // actions run from the outer statement's queue, not nested in it).
            const std::string context = action_sql(*child, cr.tg, *fk, action, wnews != nullptr);
            auto placed = [&]<class T>(Expected<T> x) -> Expected<T> {
                if (x || context.empty()) return x;
                return Unexpected(with_context(std::move(x.error()), context));
            };
            ActionFire fire;
            if (p_stmt && !child->triggers.empty()) {
                fire = action_fire(*p_stmt, ctx, *child, !del, del ? std::vector<int>{} : set_cols);
                LOGOS_TRY_VOID(placed(action_fire_statement(*fire, 'b')));
            }
            const bool br = fire && action_fire_rows(*fire, 'b');
            if (ids.empty()) {
                if (fire) {
                    LOGOS_TRY_VOID(placed(action_fire_statement(*fire, 'a')));
                }
                continue;
            }
            LOGOS_TRY(auto rows, st.read(*child, ids));
            auto cold = std::make_shared<Rows>(std::move(rows.first));
            ids = std::move(rows.second);
            Row r(child->cols.size());
            if (del) {
                // ON DELETE CASCADE: the child's rows removed (those its
                // BEFORE ROW triggers return NULL for, kept).
                if (br) {
                    Rows kept(types_of(*child));
                    std::vector<int64_t> kept_ids;
                    for (size_t i = 0; i < ids.size(); i++) {
                        cold->decode(i, r);
                        LOGOS_TRY(bool go, placed(action_fire_before(*fire, r, nullptr)));
                        if (!go) continue;
                        LOGOS_TRY(uint32_t k, kept.append(r));
                        (void)k;
                        kept_ids.push_back(ids[i]);
                    }
                    // A row a trigger changed or removed (GetTupleForTrigger's 27000).
                    LOGOS_TRY_VOID(placed(rows_unchanged(st, *child, kept_ids, kept, true)));
                    *cold = std::move(kept);
                    ids = std::move(kept_ids);
                }
                for (size_t i = 0; i < ids.size(); i++) {
                    if (ctx.due_write()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    cold->decode(i, r);
                    LOGOS_TRY_VOID(st.remove(*child, ids[i], r));
                }
                if (fire) {
                    LOGOS_TRY_VOID(placed(action_fire_after(*fire, *cold, nullptr)));
                    LOGOS_TRY_VOID(placed(action_fire_statement(*fire, 'a')));
                }
                work.push_back(Item{child, cold.get(), nullptr, cold, {}});
                continue;
            }
            std::vector<Value> defaults(child->cols.size());
            if (action == 'd') {
                for (int c: set_cols) {
                    const auto& col = child->cols[size_t(c)];
                    defaults[size_t(c)] = Value::null_of(col.type.id);
                    if (!col.default_) continue;
                    LOGOS_TRY(auto e, binder.bind_scalar(*col.default_));
                    LOGOS_TRY(e, binder.coerce_assign(e, col.type, col.name));
                    LOGOS_TRY(defaults[size_t(c)], eval(*e, RowRef{}, ctx));
                }
            }
            auto cnew = std::make_shared<Rows>(types_of(*child));
            LOGOS_TRY(auto checks, binder.bind_checks(*child));
            Rows kept(types_of(*child));   // the rows BEFORE ROW triggers let change
            std::vector<int64_t> kept_ids;
            for (size_t i = 0; i < ids.size(); i++) {
                cold->decode(i, r);
                Row nr = r;
                if (action == 'c') {
                    wolds.decode(from[i], o);
                    wnews->decode(from[i], n);
                    // The child's column of each key column: the new value, in its type.
                    for (size_t k = 0; k < cr.tg.key->cols.size(); k++) {
                        const int cc = cr.tg.child_cols[cr.tg.order[k]];
                        const Value& v = n[size_t(cr.tg.key->cols[k])];
                        const SqlType to = child->cols[size_t(cc)].type;
                        if (v.null) nr[size_t(cc)] = Value::null_of(to.id);
                        else {
                            LOGOS_TRY(nr[size_t(cc)], placed(cast(v, to, pool, true)));
                        }
                    }
                }
                else {
                    for (int c: set_cols) {
                        nr[size_t(c)] = action == 'n' ? Value::null_of(child->cols[size_t(c)].type.id) : defaults[size_t(c)];
                    }
                }
                if (br) {
                    LOGOS_TRY(bool go, placed(action_fire_before(*fire, r, &nr)));
                    if (!go) continue;
                    LOGOS_TRY(uint32_t k0, kept.append(r));
                    (void)k0;
                    kept_ids.push_back(ids[i]);
                }
                LOGOS_TRY_VOID(in_context(check_row(*child, nr, checks, ctx), context));
                LOGOS_TRY(uint32_t k, cnew->append(nr));
                (void)k;
            }
            if (br) {
                LOGOS_TRY_VOID(placed(rows_unchanged(st, *child, kept_ids, kept, false)));
                *cold = std::move(kept);
                ids = std::move(kept_ids);
            }
            LOGOS_TRY_VOID(in_context(write_updates(st, *child, ids, *cold, *cnew, nullptr, ctx), context));
            // The child's own foreign keys over the new values (SET DEFAULT's
            // default must be a parent's key; L1).
            // Its new keys checked after the action's statement, as PostgreSQL's
            // AFTER trigger of it: no CONTEXT.
            LOGOS_TRY_VOID(fk_check_children(st, *st.table(rel_key(child->schema, child->name)), *cnew, cold.get(), ctx));
            if (fire) {
                LOGOS_TRY_VOID(placed(action_fire_after(*fire, *cold, cnew.get())));
                LOGOS_TRY_VOID(placed(action_fire_statement(*fire, 'a')));
            }
            work.push_back(Item{st.table(rel_key(child->schema, child->name)), cold.get(), cnew.get(), cold, cnew});
        }
    }
    // At the end, in the constraints' order (PostgreSQL's AFTER triggers by
    // name): RESTRICT (L3: a child row referenced an old key), NO ACTION and
    // SET DEFAULT (L1: a key gone that a child row still references).
    for (const auto& item: work) {
        auto p = st.table_of_rid(item.table->oid);
        if (!p) continue;
        const Rows& wolds = *item.olds;
        const Rows* wnews = item.news;
        Row o(p->cols.size()), n(p->cols.size());
        auto refs = st.referencing(p->oid);
        std::erase_if(refs, [](const auto& r) { return !r.second->enforced; });
        std::ranges::sort(refs, {}, [](const auto& r) { return r.second->oid; });
        for (auto& [child, fk]: refs) {
            // SET DEFAULT too: a default equal to the key removed leaves the
            // row referencing it (ri_setdefault's lookup again).
            const char action = wnews ? fk->on_update : fk->on_delete;
            if (action != 'a' && action != 'd' && action != 'r') continue;
            // FK3: NO ACTION deferred (RESTRICT never is): the key kept.
            FkDeferred* defer = action == 'a' ? defer_of(ctx) : nullptr;
            if (defer && !defer->deferred(*fk)) defer = nullptr;
            ChildRefs cr{child, fk};
            LOGOS_TRY_VOID(child_refs_init(st, cr));
            ParentKeys pk;
            for (size_t i = 0; i < wolds.size(); i++) {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                wolds.decode(i, o);
                auto key = key_of_row(cr.tg, o);
                if (!key) continue;
                if (wnews) {
                    wnews->decode(i, n);
                    if (!changed(cr.tg, o, n)) continue;
                }
                if (defer) {
                    LOGOS_TRY_VOID(defer_key(ctx, *defer, *fk, naming && naming->moved ? 'm' : 'p', cr.tg, *key));
                    continue;
                }
                if (action != 'r') {
                    LOGOS_TRY(bool still, parent_has(st, cr.tg, *key, pk, ctx));
                    if (still) continue;
                }
                LOGOS_TRY(auto ids, child_rows(st, cr, *key, ctx));
                if (!ids.empty()) return still_referenced(*p, child, fk, o, cr.tg, action == 'r', {});   // the outer statement's queue: no CONTEXT
            }
        }
    }
    return {};
}

// FK3: the deferred checks of the foreign keys `which` accepts (at COMMIT,
// SET CONSTRAINTS ... IMMEDIATE), done and forgotten: a child's new key
// still in a child row must be a parent's (insert or update's error), a
// parent's old key gone must be in no child row (update or delete's).
Expected<void> fk_check_deferred(Storage& st, FkDeferred& d, Ctx& ctx, const std::function<bool (const ForeignKey&)>& which)
{
    // The foreign keys by RID, as they are now (one dropped: its checks go).
    std::map<uint64_t, std::pair<std::shared_ptr<const Table>, const ForeignKey*>> fks;
    for (const auto& t: st.contents().tables) {
        for (const auto& fk: t->fkeys) fks.emplace(fk.oid, std::pair{t, &fk});
    }
    // A check locks the parent's row (SELECT ... FOR KEY SHARE): refused in
    // a read-only transaction unless the parent is temporary (PostgreSQL's).
    bool read_only = false;
    if (ctx.session) {
        auto ro = ctx.session->show("transaction_read_only");
        read_only = ro && *ro == "on";
    }
    for (auto it = d.pending.begin(); it != d.pending.end();) {
        const auto [oid, side, sub] = it->first;
        auto f = fks.find(oid);
        if (f == fks.end()) {
            it = d.pending.erase(it);
            continue;
        }
        const auto& [child, fk] = f->second;
        if (!fk->enforced) {
            it = d.pending.erase(it);
            continue;
        }
        if (!which(*fk)) {
            ++it;
            continue;
        }
        ChildRefs cr{child, fk};
        LOGOS_TRY_VOID(child_refs_init(st, cr));
        if (read_only && !it->second.empty() && !Storage::is_temp_schema(st.schema_name(cr.tg.parent->schema))) {
            return sql_error("25006", "cannot execute SELECT FOR KEY SHARE in a read-only transaction");
        }
        ParentKeys pk;
        const Rows& keys = it->second;
        Row key(keys.arity());
        for (size_t i = 0; i < keys.size(); i++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            keys.decode(i, key);
            LOGOS_TRY(bool there, parent_has(st, cr.tg, key, pk, ctx));
            if (there) continue;
            LOGOS_TRY(auto ids, child_rows(st, cr, key, ctx));
            if (ids.empty()) continue;
            if (side == 'c') {
                LOGOS_TRY(auto rows, st.read(*child, std::span<const int64_t>(ids.data(), 1)));
                Row r(child->cols.size());
                rows.first.decode(0, r);
                return fk_child_violation(st, *child, *fk, cr.tg, r, false);
            }
            const Table& p = *cr.tg.parent;
            Row o(p.cols.size());
            for (size_t k = 0; k < cr.tg.key->cols.size(); k++) o[size_t(cr.tg.key->cols[k])] = key[k];
            // P1c4b: a partitioned table's: the leaf the key's row was in, the
            // key's constraint for it.
            std::string pname = p.name, fname = fk->name;
            if (p.part_spec && side == 'p') {   // ('m': a move's, the referenced table's)
                if (auto tree = partition_tree(st, p.oid); tree && *tree) {
                    Row in_root;
                    auto leaf = partition_route(**tree, rel_row(**tree, p.oid, (*tree)->root->oid, o, in_root), ctx, nullptr);
                    if (auto rel = leaf && *leaf ? (*tree)->rels.find(*leaf) : (*tree)->rels.end(); rel != (*tree)->rels.end()) {
                        const FkLeafNaming nm{rel->second.name, *leaf};
                        pname = nm.shown;
                        fname = nm.name_for(*fk, p);
                    }
                }
            }
            return about(sql_error_detail("23503", std::format("update or delete on table \"{}\" violates foreign key constraint \"{}\" on table \"{}\"",
                                                               pname, fname, child->name),
                                          std::format("{} is still referenced from table \"{}\".",
                                                      st.hides_keys(p.oid) ? std::string("Key") : fk_key_detail(p, cr.tg.parent_cols, o), child->name)),
                         rel_object(&st, *child, {}, fk->name));
        }
        it = d.pending.erase(it);
    }
    return {};
}
}   // namespace session_impl

}   // namespace memoria::sql

