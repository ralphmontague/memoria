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

// The session (docs/sql-architecture-design.md, M1): partitions (docs/sql-fts-extensions-design.md, P1b).

#include "internal.hpp"
#include "../storage/keeper.hpp"
#include "../ir/l2_write.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

// PARTITION BY's checks over the root table's columns (PostgreSQL's
// transformPartitionSpec, ComputePartitionAttrs).
// ResolveOpClass: PostgreSQL's operator classes of btree or hash (pg_opclass.dat),
// pg_catalog's name qualified or not.
bool btree_hash_opclass(bool hash, std::string_view name)
{
    if (name.starts_with("pg_catalog.")) name.remove_prefix(11);
    static constexpr std::string_view btree_ops[] = {
        "array_ops", "bit_ops", "bool_ops", "bpchar_ops", "bpchar_pattern_ops", "bytea_ops", "char_ops", "cidr_ops", "date_ops",
        "enum_ops", "float4_ops", "float8_ops", "inet_ops", "int2_ops", "int4_ops", "int8_ops", "interval_ops", "jsonb_ops",
        "macaddr8_ops", "macaddr_ops", "money_ops", "multirange_ops", "name_ops", "numeric_ops", "oid8_ops", "oid_ops",
        "oidvector_ops", "pg_lsn_ops", "range_ops", "record_image_ops", "record_ops", "text_ops", "text_pattern_ops", "tid_ops",
        "time_ops", "timestamp_ops", "timestamptz_ops", "timetz_ops", "tsquery_ops", "tsvector_ops", "uuid_ops", "varbit_ops",
        "varchar_ops", "varchar_pattern_ops", "xid8_ops"};
    static constexpr std::string_view hash_ops[] = {
        "aclitem_ops", "array_ops", "bool_ops", "bpchar_ops", "bpchar_pattern_ops", "bytea_ops", "char_ops", "cid_ops", "cidr_ops",
        "date_ops", "enum_ops", "float4_ops", "float8_ops", "inet_ops", "int2_ops", "int4_ops", "int8_ops", "interval_ops",
        "jsonb_ops", "macaddr8_ops", "macaddr_ops", "multirange_ops", "name_ops", "numeric_ops", "oid8_ops", "oid_ops",
        "oidvector_ops", "pg_lsn_ops", "range_ops", "record_ops", "text_ops", "text_pattern_ops", "tid_ops", "time_ops",
        "timestamp_ops", "timestamptz_ops", "timetz_ops", "uuid_ops", "varchar_ops", "varchar_pattern_ops", "xid8_ops", "xid_ops"};
    const std::span<const std::string_view> known = hash ? std::span<const std::string_view>(hash_ops) : std::span<const std::string_view>(btree_ops);
    return std::ranges::find(known, name) != known.end();
}

Expected<void> check_part_spec(Storage& st, const Table& t, const PartSpecDef& spec)
{
    if (spec.strategy != "list" && spec.strategy != "range" && spec.strategy != "hash") {
        return sql_error_at("22023", std::format("unrecognized partitioning strategy \"{}\"", spec.strategy), uint32_t(spec.pos));
    }
    if (spec.strategy == "list" && spec.keys.size() != 1) {
        return sql_error("42P17", "cannot use \"list\" partition strategy with more than one column");
    }
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    for (const auto& k: spec.keys) {
        SqlType type;
        if (!k.col.empty()) {
            const int c = t.find(k.col);
            if (c < 0) {
                if (is_system_column(k.col)) {
                    return sql_error_at("42P17", std::format("cannot use system column \"{}\" in partition key", k.col), uint32_t(k.pos));
                }
                return sql_error_at("42703", std::format("column \"{}\" named in partition key does not exist", k.col), uint32_t(k.pos));
            }
            if (t.cols[size_t(c)].generated) {
                return Unexpected(with_position(std::move(sql_error_detail("42P17", "cannot use generated column in partition key",
                                                                         std::format("Column \"{}\" is a generated column.", k.col)).error()),
                                                uint32_t(k.pos)));
            }
            type = t.cols[size_t(c)].type;
        }
        else {
            // PostgreSQL's transformPartitionSpec: no source text, no positions.
            if (first_subquery(*k.expr)) return sql_error("0A000", "cannot use subquery in partition key expression");
            auto used = std::make_shared<std::vector<uint8_t>>();
            auto bound = b.bind_over_table(*k.expr, t, t.name, used, "partition key expressions");
            if (!bound) return Unexpected(placeless(std::move(bound.error())));
            const SExpr e = *bound;
            if (e->get_type().id == TypeId::record || e->get_type().id == TypeId::unknown) {   // CheckAttributeType's
                return sql_error("42804", std::format("partition key column {} has pseudo-type {}", size_t(&k - spec.keys.data()) + 1,
                                                      e->get_type().id == TypeId::record ? "record" : "unknown"));
            }
            for (size_t i = 0; i < t.cols.size() && i < used->size(); i++) {
                if ((*used)[i] && t.cols[i].generated) {
                    return Unexpected(with_position(std::move(sql_error_detail("42P17", "cannot use generated column in partition key",
                                                                             std::format("Column \"{}\" is a generated column.", t.cols[i].name)).error()),
                                                    uint32_t(k.pos)));
                }
            }
            if (!immutable_after_planning(st, e)) return sql_error("42P17", "functions in partition key expression must be marked IMMUTABLE");
            auto refs = [](this auto& self, ExprRef x) -> bool {
                if (x.kind() == EK::column) return true;
                for (const auto& a: x.args()) {
                    if (a && self(a)) return true;
                }
                return x.else_() && self(x.else_());
            };
            if (!refs(*k.expr)) {
                return sql_error("42P17", "cannot use constant expression as partition key");
            }
            type = e->get_type();
        }
        const bool hash = spec.strategy == "hash";
        const bool ok = (type.elem == TypeId::unknown || !(spec.strategy == "hash")) && type.id != TypeId::json && type.id != TypeId::jsonpath
                        && type.id != TypeId::record
                        && (!hash || type.id == TypeId::int2 || type.id == TypeId::int4 || type.id == TypeId::int8 || type.id == TypeId::oid
                            || type.id == TypeId::date || type.id == TypeId::timestamp || type.id == TypeId::timestamptz || type.id == TypeId::time
                            || type.id == TypeId::boolean || type.id == TypeId::float4 || type.id == TypeId::float8 || type.id == TypeId::text
                            || type.id == TypeId::varchar || type.id == TypeId::bpchar || type.id == TypeId::name || type.id == TypeId::bytea
                            || type.id == TypeId::uuid);
        if (!k.opclass.empty()) {
            if (!btree_hash_opclass(hash, k.opclass)) {
                return sql_error("42704", std::format("operator class \"{}\" does not exist for access method \"{}\"", k.opclass, hash ? "hash" : "btree"));
            }
        }
        if (!ok) {
            return sql_error_detail_hint("42704", std::format("data type {} has no default operator class for access method \"{}\"",
                                                              type_name(type), hash ? "hash" : "btree"),
                                         "", std::format("You must specify a {} operator class or define a default {} operator class for the data type.",
                                                         hash ? "hash" : "btree", hash ? "hash" : "btree"));
        }
    }
    return {};
}

// A unique key of a partitioned table includes each level's partition key
// (PostgreSQL's DefineIndex, each partitioned table of the tree in turn): its
// columns `cols` of the root table's row; `what` UNIQUE, PRIMARY KEY.
Expected<void> check_part_unique(Storage& st, const Table& t, const PartSpecDef* spec, const std::vector<int>& cols, const char* what)
{
    auto check = [&](const std::string& name, const PartSpecDef& sp) -> Expected<void> {
        for (const auto& k: sp.keys) {
            if (k.col.empty()) {
                return sql_error_detail("0A000", std::format("unsupported {} constraint with partition key definition", what),
                                        std::format("{} constraints cannot be used when partition keys include expressions.", what));
            }
            const int c = t.find(k.col);
            if (std::ranges::find(cols, c) == cols.end()) {
                return sql_error_detail("0A000", std::format("{} constraint on partitioned table must include all partitioning columns", what),
                                        std::format("{} constraint on table \"{}\" lacks column \"{}\" which is part of the partition key.", what, name,
                                                    k.col));
            }
        }
        return {};
    };
    if (spec) return check(t.name, *spec);   // a table being made
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return {};
    std::vector<const PartNode*> order{tree->root.get()};
    for (size_t i = 0; i < order.size(); i++) {
        const PartNode& n = *order[i];
        std::string name = t.name;
        std::shared_ptr<const PartSpecDef> sp = t.part_spec;
        if (auto v = st.catalog().table(n.key)) {
            name = v->name;
            sp = v->part_spec;
        }
        if (sp) { LOGOS_TRY_VOID(check(name, *sp)); }
        for (const auto& c: n.children) {
            if (c.sub) order.push_back(c.sub.get());
        }
    }
    return {};
}

std::string part_literal(const PartDatum& d)
{
    if (d.kind == 'n') return "MINVALUE";
    if (d.kind == 'x') return "MAXVALUE";
    if (d.null) return "NULL";
    std::string r = "'";
    for (char c: d.text) {
        if (c == '\'') r += '\'';
        r += c;
    }
    return r + "'";
}

// A range bound's order against another (partition_rbound_cmp's over the
// values: MINVALUE first, MAXVALUE last, the rest after one of them equal);
// `col` the 1-based column where they differ.
int rbound_cmp(const std::vector<PartDatum>& a, const std::vector<PartDatum>& b, size_t* col = nullptr)
{
    auto rank = [](char k) { return k == 'n' ? 0 : k == 'v' ? 1 : 2; };
    for (size_t i = 0; i < a.size() && i < b.size(); i++) {
        if (col) *col = i + 1;
        if (rank(a[i].kind) != rank(b[i].kind)) return rank(a[i].kind) < rank(b[i].kind) ? -1 : 1;
        if (a[i].kind != 'v') return 0;
        const int c = compare(a[i].value, b[i].value);
        if (c) return c < 0 ? -1 : 1;
    }
    return 0;
}

std::string rbound_text(const std::vector<PartDatum>& ds, const PartNode& n)
{
    std::string r = "(";
    for (size_t i = 0; i < ds.size(); i++) {
        if (i) r += ", ";
        r += partition_value_text(ds[i], n.keys[std::min(i, n.keys.size() - 1)].type);
    }
    return r + ")";
}

// The relation's name of a tree's child.
std::string child_name(Storage& st, const PartChild& c)
{
    if (auto t = st.catalog().table(c.key)) return t->name;
    return c.key;
}

// P1c1: a partition's own options and CHECKs made `cols` and `checks`
// (P1c2b: its keys `keys`; none given: its own).
// S4d: its SQL from its table (partition_sql), `own` in place of its own options.
Expected<void> set_partition_own(Storage& st, const Table& v, const std::vector<ColumnDef>& cols, const std::vector<CheckDef>& checks,
                                 const std::vector<PartKeySql>* keys = nullptr)
{
    auto parent = st.catalog().table_of_rid(v.part_parent);
    if (!parent) return sql_error("XX000", std::format("partition \"{}\": no parent", v.name));
    const std::string own = partition_own_sql(cols, checks, keys ? *keys : partition_keys_sql(v));
    const std::string schema = st.catalog().schema_name(v.schema), pschema = st.catalog().schema_name(parent->schema);
    std::string sql = partition_sql(v, schema, *parent, pschema, &own);
    if (sql == partition_sql(v, schema, *parent, pschema)) return {};
    return st.set_partition_sql(rel_key(v.schema, v.name), std::move(sql));
}

// P1c2b: a partition's keys made `keys` (its options and CHECKs kept).
Expected<void> set_partition_keys(Storage& st, const Table& v, const std::vector<PartKeySql>& keys)
{
    const auto own = partition_own_of(v);   // S4d
    return set_partition_own(st, v, own.cols, own.checks, &keys);
}

// P1c1: every partition under `root`'s own options and CHECKs passed through
// `fn` (it changes them; a NOTICE or an error its own), the parents first
// (P1c2b: its keys too, by its columns' names).
Expected<void> each_partition_own(Storage& st, uint64_t root,
                                  const std::function<Expected<void>(const Table&, std::vector<ColumnDef>&, std::vector<CheckDef>&,
                                                                     std::vector<PartKeySql>&)>& fn)
{
    std::vector<uint64_t> level{root};
    for (int d = 0; d < 1000 && !level.empty(); d++) {
        std::vector<std::string> keys;
        {
            const auto c = st.catalog().contents();
            for (const auto& t: c.tables) {
                if (t->partition() && std::ranges::contains(level, t->part_parent)) keys.push_back(rel_key(t->schema, t->name));
            }
        }
        level.clear();
        for (const auto& k: keys) {
            auto v = st.catalog().table(k);
            if (!v) continue;
            level.push_back(v->oid);
            auto [cols, checks] = partition_own_of(*v);   // S4d
            auto keys = partition_keys_sql(*v);
            LOGOS_TRY_VOID(fn(*v, cols, checks, keys));
            LOGOS_TRY_VOID(set_partition_own(st, *v, cols, checks, &keys));
        }
    }
    return {};
}

// P1e: an index of the leaf `leaf` made like `model` (an index or unique key
// of a partitioned table above it: PostgreSQL's partitioned index's
// partition), named ChooseRelationName's way (`suffix` pkey, key, idx).
// E4: an index of `from` with its columns' positions in `to` (by name: a
// partition may be of another column order).
Index index_cols_as(Index ix, const Table& from, const Table& to)
{
    for (auto& c: ix.cols) {
        if (c >= 0 && size_t(c) < from.cols.size()) c = to.find(from.cols[size_t(c)].name);
    }
    for (auto& c: ix.include) {   // PB4
        if (c >= 0 && size_t(c) < from.cols.size()) c = to.find(from.cols[size_t(c)].name);
    }
    return ix;
}

// An index key's name in its index's name (ChooseIndexColumnNames): a
// column's (G15: under its COLLATE too: PostgreSQL's IndexElem keeps the
// collation apart), a call's function's, else "expr".
std::string index_key_label(ExprRef e0)
{
    ExprRef e = e0;
    if (e.kind() == EK::collate && !e.args().empty() && e.args()[0]) e = e.args()[0];
    if (e.kind() == EK::column && e.qual().empty() && !e.star()) return e.text();
    // A function by its name alone, whatever schema it is written with.
    return e.kind() == EK::func ? std::string(e.op().substr(e.op().rfind('.') + 1)) : std::string("expr");
}

// P1c2a: an index of `t` made like `ix` (its parent `ix.parent`), named
// ChooseRelationName's way (`suffix` pkey, key, idx): a leaf's filled
// (a unique one's rows checked), a partitioned table's an index of none.
Expected<std::string> partition_index_made(Storage& st, const Table& t, Index ix, std::string_view suffix)
{
    ix.oid = 0;
    ix.ctr = 0;
    ix.schema = t.schema;
    ix.table = rel_key(t.schema, t.name);
    ColNames joined;
    if (suffix != "pkey") {
        for (size_t k = 0; k < ix.cols.size(); k++) {
            ExprRef e = k < ix.exprs.size() ? ExprRef(ix.exprs[k]) : ExprRef();
            const std::string n = e ? index_key_label(e) : t.cols[size_t(ix.cols[k])].name;
            joined.add(n);
        }
        for (int c: ix.include) joined.add(t.cols[size_t(c)].name);   // PB4
    }
    ix.name = choose_name(t.name, joined, suffix, [&](const std::string& n) { return name_taken(st, t.schema, n); });
    ix.sql = index_sql(ix, t, st.catalog().schema_name(t.schema));
    if (ix.unique && !ix.derived() && !t.part_spec) {
        UniqueKey u{ix.name, ix.cols};
        RowSet set = key_set(t, u);
        bool dup = false;
        std::string detail;
        LOGOS_TRY_VOID(st.stream(t, [&](int64_t, RowRef r) -> Expected<bool> {
            if (auto k = key_of(u, r)) {
                LOGOS_TRY(bool fresh, set.insert(*k));
                if (!fresh) {
                    dup = true;
                    Row full(t.cols.size());
                    for (size_t j = 0; j < u.cols.size(); j++) full[size_t(u.cols[j])] = (*k)[j];
                    detail = std::format("{} is duplicated.", fk_key_detail(t, u.cols, full));
                    return false;
                }
            }
            return true;
        }));
        if (dup) {
            return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", ix.name), detail),
                         rel_object(&st, t, {}, ix.name));
        }
    }
    const std::string key = rel_key(ix.schema, ix.name);
    LOGOS_TRY_VOID(st.create_index(std::move(ix)));
    return key;
}

// P1e: an index of a leaf made for `ix` (its definition's; P1c2a:
// CompareIndexInfo's: not the keys' order options nor storage parameters).
bool same_index_def(const Index& a, const Index& b, const Table& t)
{
    if (a.cols != b.cols || a.include != b.include || a.unique != b.unique || a.gin != b.gin || a.gist != b.gist || a.opclass != b.opclass
        || a.opclasses != b.opclasses || a.nulls_not_distinct != b.nulls_not_distinct
        || a.opclass_params != b.opclass_params || a.exprs.size() != b.exprs.size() || bool(a.where) != bool(b.where)) {
        return false;
    }
    // The expressions and predicates as trees over t (D5).
    const l3::Scope scope{&t};
    for (size_t i = 0; i < a.exprs.size(); i++) {
        if (bool(a.exprs[i]) != bool(b.exprs[i])) return false;
        if (a.exprs[i] && !l3::same(*a.exprs[i], *b.exprs[i], scope)) return false;
    }
    return !a.where || l3::same(*a.where, *b.where, scope);
}

// P1c2a: an index by its RID (none: nullptr).
const Index* index_of_rid(Storage& st, uint64_t rid)
{
    if (!rid) return nullptr;
    for (const Index* x: st.catalog().contents().indexes) {
        if (x->oid == rid) return x;
    }
    return nullptr;
}

// P1c2a: the indexes attached to the index `rid`.
std::vector<const Index*> index_children(Storage& st, uint64_t rid)
{
    std::vector<const Index*> r;
    for (const Index* x: st.catalog().contents().indexes) {
        if (x->parent == rid) r.push_back(x);
    }
    return r;
}

// P1c2a: a partitioned table's partitions' keys in partition-bound order.
Expected<std::vector<std::string>> partition_keys_of(Storage& st, const Table& t)
{
    std::vector<std::string> r;
    if (!t.part_spec) return r;
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return r;
    auto it = tree->nodes.find(t.oid);
    if (it == tree->nodes.end()) return r;
    const PartNode& n = *it->second;
    for (size_t i: n.order) r.push_back(n.children[i].key);
    return r;
}

// P1c2a: validatePartitionedIndex: the index `key` of a partitioned table
// valid when each of its partitions has a valid index attached to it; its
// parent tried then.
Expected<void> validate_part_index(Storage& st, std::string key)
{
    for (int depth = 0; depth < 1000; depth++) {
        const Index* ix = st.catalog().index(key);
        if (!ix || ix->valid) return {};
        auto t = st.catalog().table(ix->table);
        if (!t) return {};
        LOGOS_TRY(auto parts, partition_keys_of(st, *t));
        size_t valid = 0;
        for (const Index* c: index_children(st, ix->oid)) valid += c->valid;
        if (valid != parts.size()) return {};
        const uint64_t parent = ix->parent;
        LOGOS_TRY_VOID(st.set_index_tree(key, parent, true));
        const Index* up = index_of_rid(st, parent);
        if (!up) return {};
        key = rel_key(up->schema, up->name);
    }
    return {};
}

// P1c2a: DefineIndex's step for a partition `c` of `t` and t's index
// `pkey`: c's index of its definition (columns by name) with no parent
// attached to it, else one made (a partitioned c's: its partitions' too);
// its key. `attaching` (AttachPartitionEnsureIndexes): an invalid one not
// taken.
Expected<std::string> partition_index_ensured(Storage& st, const Table& t, const std::string& pkey, const Table& c, bool attaching = false)
{
    const Index* pix = st.catalog().index(pkey);
    if (!pix) return sql_error("XX000", "a partitioned index not found");
    const Index want = index_cols_as(*pix, t, c);
    const uint64_t prid = pix->oid;
    const auto ckey = rel_key(c.schema, c.name);
    std::vector<const Index*> own;
    for (const Index* x: st.catalog().contents().indexes) {
        if (x->table == ckey && !x->parent && (x->valid || !attaching) && same_index_def(want, *x, c)) own.push_back(x);
    }
    if (!own.empty()) {
        std::ranges::sort(own, {}, &Index::oid);
        const auto k = rel_key(own[0]->schema, own[0]->name);
        LOGOS_TRY_VOID(st.set_index_tree(k, prid, own[0]->valid));
        return k;
    }
    Index nx = want;
    nx.parent = prid;
    nx.valid = true;
    LOGOS_TRY(auto k, partition_index_made(st, c, std::move(nx), "idx"));
    if (c.part_spec) { LOGOS_TRY_VOID(index_partitions(st, c, k)); }
    return k;
}

// P1c2a: the index `pkey` of the partitioned table `t` in each of its
// partitions (DefineIndex's recursion); invalid when one attached is.
Expected<void> index_partitions(Storage& st, const Table& t, std::string pkey)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    bool invalid = false;
    for (const auto& k: parts) {
        auto c = st.catalog().table(k);
        if (!c) continue;
        LOGOS_TRY(auto ck, partition_index_ensured(st, t, pkey, *c));
        if (const Index* cx = st.catalog().index(ck); cx && !cx->valid) invalid = true;
    }
    if (invalid) {
        const Index* pix = st.catalog().index(pkey);
        if (pix) { LOGOS_TRY_VOID(st.set_index_tree(pkey, pix->parent, false)); }
    }
    return {};
}

// P1c2a: a new partition `c` of `t` (CREATE TABLE ... PARTITION OF, ATTACH
// PARTITION): t's indexes in it (AttachPartitionEnsureIndexes).
Expected<void> partition_indexes_ensured(Storage& st, const Table& t, const Table& c)
{
    const auto tkey = rel_key(t.schema, t.name);
    std::vector<std::pair<uint64_t, std::string>> ixs;
    for (const Index* ix: st.catalog().contents().indexes) {
        if (ix->table == tkey) ixs.emplace_back(ix->oid, rel_key(ix->schema, ix->name));
    }
    std::ranges::sort(ixs);
    for (const auto& [oid, k]: ixs) {
        LOGOS_TRY(auto ck, partition_index_ensured(st, t, k, c, true));
        (void)ck;
    }
    return {};
}

// P1c2a: the indexes of the tree under the index `key` (its own last).
void index_subtree(Storage& st, const std::string& key, std::vector<std::string>& out)
{
    const Index* ix = st.catalog().index(key);
    if (!ix) return;
    for (const Index* c: index_children(st, ix->oid)) index_subtree(st, rel_key(c->schema, c->name), out);
    out.push_back(key);
}

// P1b, P1d (E3): a new partition `cname`'s bound `bd` under `node`
// (transformPartitionBound, check_new_partition_bound); its SQL: FOR VALUES
// ... | DEFAULT, its values literals.
Expected<std::string> partition_bound_checked(Storage& st, Ctx& ctx, const PartTree& tree, const PartNode& node, const PartBoundDef& bd,
                                              const std::string& cname)
{
    // The bound's values (transformPartitionBound).
    const char strat = node.strategy;
    PartChild nc;
    nc.kind = bd.kind;
    auto key_name = [&](size_t i) {
        const auto& k = node.keys[std::min(i, node.keys.size() - 1)];
        return k.expr ? expr_sql_text(*k.expr) : k.name;
    };
    if (bd.kind == 'd') {
        if (strat == 'h') return sql_error("42P16", "a hash-partitioned table may not have a default partition");
    }
    else if (strat == 'h') {
        if (bd.kind != 'h') return sql_error_at("42P16", "invalid bound specification for a hash partition", uint32_t(bd.pos));
        int64_t m = -1, r = -1;
        for (size_t hi = 0; hi < bd.hash.size(); hi++) {
            const auto& [name, val] = bd.hash[hi];
            // N-R5: a sign, -1 too (once the unset mark); no integer constant.
            if (val.first == -2) return sql_error_at("42601", "syntax error at or near \"-\"", uint32_t(val.second));
            if (val.first < 0) {
                return sql_error_at("42601", std::format("syntax error at or near \"{}\"", hi < bd.hash_text.size() ? bd.hash_text[hi] : ""),
                                    uint32_t(val.second));
            }
            if (name == "modulus") {
                if (m != -1) return sql_error_at("42710", "modulus for hash partition provided more than once", uint32_t(val.second));
                m = val.first;
            }
            else if (name == "remainder") {
                if (r != -1) return sql_error_at("42710", "remainder for hash partition provided more than once", uint32_t(val.second));
                r = val.first;
            }
            else {
                return sql_error_at("42601", std::format("unrecognized hash partition bound specification \"{}\"", name), uint32_t(val.second));
            }
        }
        if (m == -1) return sql_error_at("42601", "modulus for hash partition must be specified", uint32_t(bd.pos));
        if (r == -1) return sql_error_at("42601", "remainder for hash partition must be specified", uint32_t(bd.pos));
        if (m <= 0) return sql_error("42P16", "modulus for hash partition must be an integer value greater than zero");
        if (r >= m) return sql_error("42P16", "remainder for hash partition must be less than modulus");
        nc.modulus = m;
        nc.remainder = r;
    }
    else {
        if (bd.kind != strat) {
            return sql_error_at("42P16", std::format("invalid bound specification for a {} partition", strat == 'l' ? "list" : "range"),
                                uint32_t(bd.pos));
        }
        if (strat == 'r') {
            if (bd.lower.size() != node.keys.size()) return sql_error("42P16", "FROM must specify exactly one value per partitioning column");
            if (bd.upper.size() != node.keys.size()) return sql_error("42P16", "TO must specify exactly one value per partitioning column");
        }
        TextPool& pool = *tree.pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        auto value = [&](ExprRef e, size_t i, bool range) -> Expected<PartDatum> {
            PartDatum d;
            if (range && e.kind() == EK::column && e.qual().empty() && (e.text() == "minvalue" || e.text() == "maxvalue")) {
                d.kind = e.text() == "minvalue" ? 'n' : 'x';
                return d;
            }
            // transformPartitionBoundValue: a column reference, a subquery at its place.
            auto column = [](this auto& self, ExprRef x) -> ExprRef {
                if (x.kind() == EK::column) return x;
                for (const auto& a: x.args()) {
                    if (a) {
                        if (auto c = self(a)) return c;
                    }
                }
                return x.else_() ? self(x.else_()) : ExprRef();
            };
            if (const ExprRef c = column(e)) {
                return sql_error_at("42P10", "cannot use column reference in partition bound expression", uint32_t(c.pos()));
            }
            if (ExprRef q = first_subquery(e)) {
                return sql_error_at("0A000", "cannot use subquery in partition bound", uint32_t(q.pos()));
            }
            const auto& k = node.keys[std::min(i, node.keys.size() - 1)];
            LOGOS_TRY(auto x, b.bind_scalar(e, "partition bound"));
            auto c = b.coerce_assign(x, k.type, key_name(i));
            if (!c) {
                if (sqlstate(c.error()) != "42804") return Unexpected(std::move(c.error()));
                return sql_error_at("42804", std::format("specified value cannot be cast to type {} for column \"{}\"", type_name(k.type),
                                                         key_name(i)),
                                    uint32_t(e.pos()));
            }
            LOGOS_TRY(auto cx, compile(std::move(*c)));
            LOGOS_TRY(d.value, eval(*cx, {}, ctx));
            if (d.value.null) {
                if (range) return sql_error("42P17", "cannot specify NULL in range bound");
                d.null = true;
                return d;
            }
            d.text = format(d.value).value_or("");
            // In the tree's pool, of the key's type.
            LOGOS_TRY(d.value, parse_value(pool.keep(d.text), k.type, pool));
            dense::key_append(d.value, d.bytes);
            return d;
        };
        if (strat == 'l') {
            for (const auto& e: bd.values) {
                LOGOS_TRY(auto d, value(*e, 0, false));
                if (std::ranges::any_of(nc.values, [&](const PartDatum& o) { return o.null == d.null && o.bytes == d.bytes; })) continue;
                nc.values.push_back(std::move(d));
            }
        }
        else {
            for (size_t i = 0; i < bd.lower.size(); i++) {
                LOGOS_TRY(auto d, value(*bd.lower[i], i, true));
                nc.lower.push_back(std::move(d));
            }
            for (size_t i = 0; i < bd.upper.size(); i++) {
                LOGOS_TRY(auto d, value(*bd.upper[i], i, true));
                nc.upper.push_back(std::move(d));
            }
            // validateInfiniteBounds
            for (const auto* ds: {&bd.lower, &bd.upper}) {
                const auto& v = ds == &bd.lower ? nc.lower : nc.upper;
                char kind = 'v';
                for (size_t i = 0; i < v.size(); i++) {
                    if (v[i].kind == kind) continue;
                    if (kind == 'v') kind = v[i].kind;
                    else {
                        return sql_error_at("42804", std::format("every bound following {} must also be {}", kind == 'x' ? "MAXVALUE" : "MINVALUE",
                                                                 kind == 'x' ? "MAXVALUE" : "MINVALUE"),
                                            uint32_t((*ds)[i]->pos()));
                    }
                }
            }
        }
    }
    // check_new_partition_bound
    if (bd.kind == 'd') {
        if (node.def >= 0) {
            return sql_error_at("42P17", std::format("partition \"{}\" conflicts with existing default partition \"{}\"", cname,
                                                     child_name(st, node.children[size_t(node.def)])),
                                uint32_t(bd.pos));
        }
    }
    else if (strat == 'h') {
        // Every modulus a factor of the next larger one.
        std::vector<std::pair<std::pair<int64_t, int64_t>, size_t>> hs;
        for (size_t i = 0; i < node.children.size(); i++) {
            if (node.children[i].kind == 'h') hs.push_back({{node.children[i].modulus, node.children[i].remainder}, i});
        }
        std::ranges::sort(hs);
        if (!hs.empty()) {
            const std::pair<int64_t, int64_t> me{nc.modulus, nc.remainder};
            int off = -1;
            for (size_t i = 0; i < hs.size(); i++) {
                if (hs[i].first <= me) off = int(i);
            }
            auto bad = [&](int64_t other, size_t child, bool divisible) {
                return sql_error_detail("42P17", "every hash partition modulus must be a factor of the next larger modulus",
                                        std::format("The new modulus {} is not {} {}, the modulus of existing partition \"{}\".", nc.modulus,
                                                    divisible ? "divisible by" : "a factor of", other,
                                                    child_name(st, node.children[child])));
            };
            if (off < 0) {
                if (hs[0].first.first % nc.modulus != 0) return bad(hs[0].first.first, hs[0].second, false);
            }
            else {
                if (nc.modulus % hs[size_t(off)].first.first != 0) return bad(hs[size_t(off)].first.first, hs[size_t(off)].second, true);
                if (size_t(off) + 1 < hs.size() && hs[size_t(off) + 1].first.first % nc.modulus != 0) {
                    return bad(hs[size_t(off) + 1].first.first, hs[size_t(off) + 1].second, false);
                }
            }
            const int64_t greatest = int64_t(node.hash.size());
            int64_t r = nc.remainder;
            if (r >= greatest) r %= greatest;
            do {
                if (node.hash[size_t(r)] >= 0) {
                    return sql_error_at("42P17", std::format("partition \"{}\" would overlap partition \"{}\"", cname,
                                                             child_name(st, node.children[size_t(node.hash[size_t(r)])])),
                                        uint32_t(bd.pos));
                }
                r += nc.modulus;
            } while (r < greatest);
        }
    }
    else if (strat == 'l') {
        for (size_t i = 0; i < nc.values.size(); i++) {
            const auto& d = nc.values[i];
            int with = -1;
            if (d.null) with = node.list_null;
            else if (auto it = node.list.find(d.bytes); it != node.list.end()) with = int(it->second);
            if (with >= 0) {
                return sql_error_at("42P17", std::format("partition \"{}\" would overlap partition \"{}\"", cname,
                                                         child_name(st, node.children[size_t(with)])),
                                    uint32_t(bd.values[i]->pos()));
            }
        }
    }
    else {
        size_t col = 1;
        if (rbound_cmp(nc.lower, nc.upper, &col) >= 0) {
            return Unexpected(with_position(std::move(sql_error_detail("42P17", std::format("empty range bound specified for partition \"{}\"", cname),
                                                                       std::format("Specified lower bound {} is greater than or equal to upper bound {}.",
                                                                                   rbound_text(nc.lower, node), rbound_text(nc.upper, node))).error()),
                                            uint32_t(bd.lower[col - 1]->pos())));
        }
        // check_new_partition_bound's: the bounds as its PartitionBoundInfo
        // (sorted, an upper and an equal lower one bound), the new lower one
        // searched as partition_range_bsearch does; the datum named is its.
        auto pg_cmp = [](const std::vector<PartDatum>& a, bool lower1, const std::vector<PartDatum>& b, bool lower2) {
            auto rank = [](char k) { return k == 'n' ? 0 : k == 'v' ? 1 : 2; };
            int colnum = 0, cmpval = 0;
            for (size_t i = 0; i < a.size() && i < b.size(); i++) {
                colnum++;
                if (rank(a[i].kind) != rank(b[i].kind)) return rank(a[i].kind) < rank(b[i].kind) ? -colnum : colnum;
                if (a[i].kind != 'v') break;
                cmpval = compare(a[i].value, b[i].value);
                if (cmpval) break;
            }
            if (cmpval == 0 && lower1 != lower2) cmpval = lower1 ? 1 : -1;
            return cmpval == 0 ? 0 : (cmpval < 0 ? -colnum : colnum);
        };
        struct Bound {
            const std::vector<PartDatum>* d;
            bool lower;
            size_t child;
        };
        std::vector<Bound> all;
        for (size_t i: node.ranges) {
            all.push_back({&node.children[i].lower, true, i});
            all.push_back({&node.children[i].upper, false, i});
        }
        std::ranges::stable_sort(all, [&](const Bound& x, const Bound& y) { return pg_cmp(*x.d, x.lower, *y.d, y.lower) < 0; });
        std::vector<Bound> bounds;   // distinct; `lower` its indexes[] -1
        for (const auto& b: all) {
            bool distinct = bounds.empty();
            for (size_t j = 0; !distinct && j < b.d->size(); j++) {
                const auto& x = (*bounds.back().d)[j];
                const auto& y = (*b.d)[j];
                if (x.kind != y.kind) distinct = true;
                else if (y.kind != 'v') break;
                else if (compare(x.value, y.value) != 0) distinct = true;
            }
            if (distinct) bounds.push_back(b);
        }
        auto index_at = [&](ptrdiff_t i) -> ptrdiff_t {   // -1: a gap's (indexes[ndatums] too)
            if (i < 0 || size_t(i) >= bounds.size() || bounds[size_t(i)].lower) return -1;
            return ptrdiff_t(bounds[size_t(i)].child);
        };
        int cmpval = 0;
        ptrdiff_t lo = -1, hi = ptrdiff_t(bounds.size()) - 1;
        while (lo < hi) {
            const ptrdiff_t mid = (lo + hi + 1) / 2;
            cmpval = pg_cmp(*bounds[size_t(mid)].d, index_at(mid) == -1, nc.lower, true);
            if (cmpval <= 0) {
                lo = mid;
                if (cmpval == 0) break;
            }
            else {
                hi = mid - 1;
            }
        }
        const ptrdiff_t offset = lo;
        if (!bounds.empty() && index_at(offset + 1) < 0) {
            if (size_t(offset + 1) < bounds.size()) {
                const auto& nb = bounds[size_t(offset + 1)];
                cmpval = pg_cmp(*nb.d, index_at(offset + 1) == -1, nc.upper, false);
                if (cmpval < 0) {
                    const ptrdiff_t with = index_at(offset + 2);
                    return sql_error_at("42P17", std::format("partition \"{}\" would overlap partition \"{}\"", cname,
                                                             with >= 0 ? child_name(st, node.children[size_t(with)]) : std::string()),
                                        uint32_t(bd.upper[size_t(std::abs(cmpval)) - 1]->pos()));
                }
            }
        }
        else if (!bounds.empty()) {
            const ptrdiff_t with = index_at(offset + 1);
            return sql_error_at("42P17", std::format("partition \"{}\" would overlap partition \"{}\"", cname,
                                                     child_name(st, node.children[size_t(with)])),
                                uint32_t(bd.lower[cmpval == 0 ? 0 : size_t(std::abs(cmpval)) - 1]->pos()));
        }
    }
    auto list = [](const std::vector<PartDatum>& ds) {
        std::string r;
        for (size_t i = 0; i < ds.size(); i++) r += (i ? ", " : "") + part_literal(ds[i]);
        return r;
    };
    switch (bd.kind) {
        case 'l': return "FOR VALUES IN (" + list(nc.values) + ")";
        case 'r': return "FOR VALUES FROM (" + list(nc.lower) + ") TO (" + list(nc.upper) + ")";
        case 'h': return std::format("FOR VALUES WITH (MODULUS {}, REMAINDER {})", nc.modulus, nc.remainder);
        default: return std::string("DEFAULT");
    }
}

Expected<void> create_partition(Prepared& p, Ctx& ctx, uint64_t schema)
{
    auto& st = storage_of(*ctx.st);
    const Stmt& s = *p.stmt;
    const CreateTableRef ts(s);   // B5g2
    const auto ts_part_bound = ts.part_bound();
    const auto ts_columns = ts.columns();
    const auto ts_likes = ts.likes();
    const auto ts_checks = ts.checks();
    const auto ts_part_spec = ts.part_spec();
    const auto ts_unique_keys = ts.unique_keys();
    const auto ts_key_names = ts.key_names();
    const auto ts_key_includes = ts.key_includes();
    const auto ts_fkeys = ts.fkeys();
    const auto& bd = *ts_part_bound;
    const auto pkey = st.catalog().resolve(ts.part_parent_schema(), ts.part_parent());
    std::shared_ptr<const PartSpecDef> pspec;
    uint64_t poid = 0;
    std::string pname = ts.part_parent();
    std::shared_ptr<Table> parent = pkey.empty() ? nullptr : st.catalog().table(pkey);
    if (parent) {
        poid = parent->oid;
        pspec = parent->part_spec;
        pname = parent->name;
    }
    else if (pkey.empty() || !st.catalog().view(pkey)) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", ts.part_parent()));   // RangeVarGetRelid without a ParseState
    }
    else {
        return sql_error("42809", std::format("cannot inherit from non-table relation \"{}\"", ts.part_parent()));
    }
    if (!pspec) return sql_error("42P17", std::format("\"{}\" is not partitioned", ts.part_parent()));
    LOGOS_TRY_VOID(must_own(*p.engine, poid, "table", ts.part_parent()));
    if (std::ranges::find(p.engine->busy, poid) != p.engine->busy.end()) {   // CheckTableNotInUse
        return sql_error("55006", std::format("cannot CREATE TABLE .. PARTITION OF \"{}\" because it is being used by active queries in this session",
                                              pname));
    }
    {
        const bool ptemp = SessionCatalog::is_temp_schema(st.catalog().schema_name(key_schema(pkey)));
        const bool ctemp = SessionCatalog::is_temp_schema(st.catalog().schema_name(schema));
        if (ctemp && !ptemp) {
            return sql_error("42P16", std::format("cannot create a temporary relation as partition of permanent relation \"{}\"", ts.part_parent()));
        }
        if (!ctemp && ptemp) {
            return sql_error("42P16", std::format("cannot create a permanent relation as partition of temporary relation \"{}\"", ts.part_parent()));
        }
    }
    // MergeAttributes' order: a column's options named twice first.
    for (size_t i = 0; i < ts_columns.size(); i++) {
        for (size_t j = i + 1; j < ts_columns.size(); j++) {
            if (ts_columns[j].name == ts_columns[i].name) {
                return sql_error("42701", std::format("column \"{}\" specified more than once", ts_columns[i].name));
            }
        }
    }
    if (!ts_likes.empty()) {
        return sql_error("0A000", "LIKE in a partition's definition is not supported");
    }
    if (ts.multiple_pk()) {
        const auto m = std::format("multiple primary keys for table \"{}\" are not allowed", ts.name());
        return ts.multiple_pk_pos() ? sql_error_at("42P16", m, ts.multiple_pk_pos()) : sql_error("42P16", m);
    }
    LOGOS_TRY(auto tree, partition_tree(st, poid));
    if (!tree) return sql_error("XX000", "a partitioned table without its tree");
    const PartNode& node = *tree->nodes.at(poid);
    auto root = st.catalog().table(tree->root->key);
    // P1c1: its columns' options (the parent's columns'; COLLATE ignored, as
    // MergeAttributes does) and CHECKs (one of an inherited one's name and
    // expression merged into it, another 42710).
    std::vector<ColumnDef> own_cols;
    std::vector<CheckDef> own_checks;
    {
        std::vector<SqlType> pts;
        Binder b(st, p.plan_pool, pts);
        for (const auto& c: ts_columns) {
            const int ci = root->find(c.name);
            if (ci < 0) return sql_error("42703", std::format("column \"{}\" does not exist", c.name));
            if (c.generated || c.identity) {
                return sql_error("0A000", std::format("a partition's own generation expression or identity of column \"{}\" is not supported", c.name));
            }
            if (c.default_) {
                const auto& col = root->cols[size_t(ci)];
                if (col.generated) {
                    return sql_error("42611", std::format("column \"{}\" inherits from generated column but specifies default", c.name));
                }
                LOGOS_TRY(auto e, b.bind_scalar(*c.default_, "DEFAULT"));
                LOGOS_TRY_VOID(b.coerce_assign(e, col.type, col.name));
            }
            if (!c.not_null && !c.default_) continue;
            ColumnDef o;
            o.name = root->cols[size_t(ci)].name;
            o.options_only = true;
            o.not_null = c.not_null;
            o.default_ = c.default_;
            own_cols.push_back(std::move(o));
        }
        std::vector<CheckDef> inherited;
        for (const auto& c: parent->checks) inherited.push_back(CheckDef{c.name, c.expr, !c.validated});
        Table names = *root;   // the names taken: its inherited and own CHECKs'
        names.checks.clear();
        for (const auto& c: inherited) names.checks.push_back(Table::Check{c.name, c.expr});
        for (const auto& c: ts_checks) {
            if (expr_has_subquery(*c.expr)) return sql_error("0A000", "cannot use subquery in check constraint");
            LOGOS_TRY_VOID(b.bind_check_over(*c.expr, *root));
            std::string name = c.name;
            if (name.empty()) name = check_name(names, ts.name(), *c.expr);
            if (auto it = std::ranges::find(inherited, name, &CheckDef::name); it != inherited.end()) {
                if (!l3::same(*it->expr, *with_schemas(st, c.expr, *root), l3::Scope{root.get()})) {
                    return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, ts.name()));
                }
                notice(p, "00000", std::format("merging constraint \"{}\" with inherited definition", name), {}, "NOTICE");
                continue;
            }
            if (std::ranges::find(own_checks, name, &CheckDef::name) != own_checks.end()) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, ts.name()));
            }
            names.checks.push_back(Table::Check{name, c.expr});
            own_checks.push_back(CheckDef{name, c.expr});
        }
    }
    LOGOS_TRY(const std::string bound_sql, partition_bound_checked(st, ctx, *tree, node, bd, ts.name()));
    if (ts_part_spec) {
        LOGOS_TRY_VOID(check_part_spec(st, *root, *ts_part_spec));
    }
    // P1c2b: its own keys (named as a table's: ChooseConstraintName, unique
    // among the schema's relations); a partitioned one's of its partition
    // key's columns.
    std::vector<PartKeySql> own_keys;
    for (size_t k = 0; k < ts_unique_keys.size(); k++) {
        PartKeySql d;
        d.primary = ts.has_pk() && k == 0;
        std::vector<int> cols;
        ColNames joined;
        for (const auto& n: ts_unique_keys[k]) {
            const int ci = root->find(n);
            if (ci < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
            cols.push_back(ci);
            d.cols.push_back(root->cols[size_t(ci)].name);
            joined.add(d.cols.back());
        }
        if (const auto* inc = key_include(ts_key_includes, k)) {   // PB4
            for (const auto& n: *inc) {
                const int ci = root->find(n);
                if (ci < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
                d.include.push_back(root->cols[size_t(ci)].name);
                joined.add(d.include.back());
            }
        }
        d.name = k < ts_key_names.size() ? ts_key_names[k] : std::string();
        auto taken = [&](const std::string& n) {
            return n == ts.name() || name_taken(st, schema, n) || std::ranges::any_of(own_keys, [&](const PartKeySql& x) { return x.name == n; })
                || std::ranges::any_of(own_checks, [&](const CheckDef& x) { return x.name == n; });
        };
        if (d.name.empty()) d.name = choose_name(ts.name(), d.primary ? std::string_view{} : std::string_view(joined), d.primary ? "pkey" : "key", taken);
        else if (taken(d.name)) return sql_error("42P07", std::format("relation \"{}\" already exists", d.name));
        if (ts_part_spec) {
            Table named = *root;
            named.name = ts.name();
            LOGOS_TRY_VOID(check_part_unique(st, named, ts_part_spec.get(), cols, d.primary ? "PRIMARY KEY" : "UNIQUE"));
        }
        own_keys.push_back(std::move(d));
    }
    // The partition's SQL: its bound's values literals.
    std::string sql = std::format("CREATE {}TABLE {}.{} PARTITION OF {}.{} ", ts.unlogged() ? "UNLOGGED " : "", sql_ident(st.catalog().schema_name(schema)),
                                  sql_ident(ts.name()), sql_ident(st.catalog().schema_name(key_schema(pkey))), sql_ident(pname));
    sql += partition_own_sql(own_cols, own_checks, own_keys);   // P1c1, P1c2b
    sql += bound_sql;
    if (ts_part_spec) sql += part_spec_sql(*ts_part_spec);
    LOGOS_TRY(auto stmts, parse_sql(sql));
    // P1e: a table (a leaf's containers; a partitioned one's none).
    LOGOS_TRY(auto nt0, partition_table_of(*parent, stmts.at(0), nullptr));
    nt0->name = ts.name();
    nt0->schema = schema;
    nt0->sql = sql;
    LOGOS_TRY_VOID(st.create_table(nt0));
    auto made = st.catalog().table(rel_key(schema, ts.name()));
    LOGOS_TRY_VOID(partition_indexes_ensured(st, *parent, *made));   // P1c2a
    LOGOS_TRY_VOID(partition_keys_ensured(st, *parent, rel_key(schema, ts.name())));   // P1c2b
    LOGOS_TRY_VOID(partition_triggers_cloned(st, *parent, rel_key(schema, ts.name())));   // P1c3
    // P1c4a: its parent's foreign keys cloned (DefineRelation's
    // CloneForeignKeyConstraints), then its own (ALTER TABLE ADD's).
    LOGOS_TRY_VOID(partition_fkeys_cloned(st, *parent, rel_key(schema, ts.name()), false, ctx));
    if (!ts_fkeys.empty() && !p.fkeys_later) { LOGOS_TRY_VOID(create_fkeys(st, rel_key(schema, ts.name()), ts_fkeys, false, ctx)); }
    LOGOS_TRY_VOID(fk_ref_parts_refreshed(st));   // P1c4b: a referenced tree's new partition
    made = st.catalog().table(rel_key(schema, ts.name()));
    // check_default_partition_contents: no row of the default fits the new one.
    if (node.def >= 0) {
        LOGOS_TRY(auto nt, partition_tree(st, made->oid));
        const std::string dname = child_name(st, node.children[size_t(node.def)]);
        auto def = st.catalog().table(node.children[size_t(node.def)].key);
        bool bad = false;
        if (def) {
            Row scratch;
            LOGOS_TRY_VOID(st.stream(*def, [&](int64_t, RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                Row row(r.begin(), r.end());
                LOGOS_TRY(bad, partition_row_in(*nt, rel_row(*nt, def->oid, nt->root->oid, row, scratch), ctx, made->oid));
                return !bad;
            }));
        }
        if (bad) {
            return sql_error("23514", std::format("updated partition constraint for default partition \"{}\" would be violated by some row", dname));
        }
    }
    return {};
}

// P1d (E3): a table's SQL written out of its definition (DETACH PARTITION: a
// partition's, its inherited columns, NOT NULLs, defaults, CHECKs and keys its
// own).
std::string table_definition_sql(Storage& st, const Table& t)
{
    std::vector<std::string> elems;
    for (const auto& c: t.cols) {
        std::string e = sql_ident(c.name) + " " +
                        (c.domain || c.domain_elem ? type_sql(st, c.type, c.domain ? c.domain : c.domain_elem) : type_name(c.type) + collate_sql(c.type));
        if (c.generated) e += std::format(" GENERATED ALWAYS AS ({}) {}", expr_text(*c.generated), c.gen_kind == 'v' ? "VIRTUAL" : "STORED");
        else if (c.default_ && !c.identity && !c.domain_default) e += " DEFAULT " + expr_text(*c.default_);
        if (c.not_null) e += (c.nn_name.empty() ? "" : " CONSTRAINT " + sql_ident(c.nn_name)) + " NOT NULL";
        elems.push_back(std::move(e));
    }
    std::string alters;   // (a key of an earlier one's columns: an ALTER of its own; CREATE's makes one)
    for (size_t k = 0; k < t.uniques.size(); k++) {
        const auto& u = t.uniques[k];
        if (u.index) continue;
        std::string cols;
        for (int i: u.cols) cols += (cols.empty() ? "" : ", ") + sql_ident(t.cols[size_t(i)].name);
        const std::string e = std::format("CONSTRAINT {} {} ({}){}", sql_ident(u.name), u.primary ? "PRIMARY KEY" : "UNIQUE", cols,
                                          include_sql(t, u.include));
        const bool dup = std::ranges::any_of(t.uniques.begin(), t.uniques.begin() + ptrdiff_t(k),
                                             [&](const UniqueKey& x) { return !x.index && x.cols == u.cols && x.include == u.include; });
        if (dup) alters += std::format(";\nALTER TABLE {} ADD {}", sql_ident(t.name), e);
        else elems.push_back(e);
    }
    for (const auto& k: t.checks) elems.push_back(std::format("CONSTRAINT {} CHECK ({})", sql_ident(k.name), expr_text(*k.expr)));
    std::string sql = std::format("CREATE {}TABLE {}.{} (", t.unlogged ? "UNLOGGED " : "", sql_ident(st.catalog().schema_name(t.schema)), sql_ident(t.name));
    for (size_t i = 0; i < elems.size(); i++) sql += (i ? ", " : "") + elems[i];
    sql += ")";
    if (t.part_spec) sql += part_spec_sql(*t.part_spec);
    if (!t.reloptions.empty()) {
        sql += " WITH (";
        for (size_t i = 0; i < t.reloptions.size(); i++) sql += std::format("{}{} = {}", i ? ", " : "", t.reloptions[i].first, t.reloptions[i].second);
        sql += ")";
    }
    return sql + alters;
}

// A column's type as its SQL names it (a domain's its name).
std::string column_type_text(Storage& st, const Column& c)
{
    return c.domain || c.domain_elem ? type_sql(st, c.type, c.domain ? c.domain : c.domain_elem) : type_name(c.type);
}

// The leaves of a table: itself, or a partitioned one's (its span's).
Expected<std::vector<std::shared_ptr<Table>>> leaves_of(Storage& st, const Table& t)
{
    std::vector<std::shared_ptr<Table>> r;
    if (!t.part_spec) {
        if (auto x = st.catalog().table(rel_key(t.schema, t.name))) r.push_back(x);
        return r;
    }
    LOGOS_TRY(auto tree, partition_tree(st, t.oid));
    if (!tree) return r;
    auto sp = tree->spans.find(t.oid);
    if (sp == tree->spans.end()) return r;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto rel = tree->rels.find(tree->leaves[i]);
        if (rel != tree->rels.end() && rel->second.table) r.push_back(rel->second.table);
    }
    return r;
}

// A key's uniqueness over a table's rows (the columns by name): 23505 as
// DefineIndex's of the index `name`.
Expected<void> rows_unique(Storage& st, const Table& t, const std::vector<std::string>& cols, const std::string& name)
{
    UniqueKey u{name, {}};
    for (const auto& c: cols) {
        const int i = t.find(c);
        if (i < 0) return {};
        u.cols.push_back(i);
    }
    RowSet set = key_set(t, u);
    bool dup = false;
    std::string detail;
    LOGOS_TRY_VOID(st.stream(t, [&](int64_t, RowRef r) -> Expected<bool> {
        if (auto k = key_of(u, r)) {
            LOGOS_TRY(bool fresh, set.insert(*k));
            if (!fresh) {
                dup = true;
                Row full(t.cols.size());
                for (size_t j = 0; j < u.cols.size(); j++) full[size_t(u.cols[j])] = (*k)[j];
                detail = std::format("{} is duplicated.", fk_key_detail(t, u.cols, full));
                return false;
            }
        }
        return true;
    }));
    if (dup) return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", name), detail), rel_object(&st, t, {}, name));
    return {};
}

// P1c2b: a key's columns' names in its table.
std::vector<std::string> key_col_names(const Table& t, const UniqueKey& u)
{
    std::vector<std::string> r;
    for (int c: u.cols) r.push_back(t.cols[size_t(c)].name);
    return r;
}

// P1c2b: the constraint key `name` of `t` (none: nullptr).
const UniqueKey* key_of_name(const Table& t, std::string_view name)
{
    for (const auto& u: t.uniques) {
        if (!u.index && u.name == name) return &u;
    }
    return nullptr;
}

// P1c2b: a key's index by its name (`schema` empty: a table's on the
// search path): its table and key (none: nullptr).
std::pair<std::shared_ptr<const Table>, const UniqueKey*> key_index_named(Storage& st, std::string_view schema, std::string_view name)
{
    std::vector<uint64_t> in;
    if (schema.empty()) in = st.catalog().search_schema_oids();
    else if (auto o = st.catalog().schema_oid(schema)) in.push_back(*o);
    const auto all = st.catalog().contents();
    for (const uint64_t o: in) {   // (S16: the index's own place on the path, not its table's)
        for (const auto& t: all.tables) {
            if (t->schema != o) continue;
            if (const UniqueKey* u = key_of_name(*t, name)) return {t, u};
        }
    }
    return {nullptr, nullptr};
}

// P1c2b: DefineIndex's step for the key `pname` of `t` in its partition
// `ckey`: the partition's key of its columns (by name; CompareIndexInfo:
// primary or not) with no parent attached to it, else one made (a primary
// key in a table with one 42P16; a partitioned partition's must hold its
// partition key's columns; a leaf's rows checked), a partitioned
// partition's in its partitions then. Whether the partition's key is valid.
Expected<bool> partition_key_ensured(Storage& st, const Table& t, const std::string& pname, const std::string& ckey, bool same_kind)
{
    const UniqueKey* pu = key_of_name(t, pname);
    auto c = st.catalog().table(ckey);
    if (!pu || !c) return sql_error("XX000", "a partitioned key or its partition not found");
    const auto names = key_col_names(t, *pu);
    const bool primary = pu->primary;
    // PB4: and its INCLUDE columns (CompareIndexInfo's).
    auto inc_names = [](const Table& x, const UniqueKey& u) {
        std::vector<std::string> r;
        for (int c: u.include) r.push_back(x.cols[size_t(c)].name);
        return r;
    };
    const auto incs = inc_names(t, *pu);
    std::vector<const UniqueKey*> own;
    for (const auto& u: c->uniques) {
        // (`same_kind`, a partition new or attached: AttachPartitionEnsureIndexes'
        // "the same type of constraint", a UNIQUE not for a PRIMARY KEY; DefineIndex
        // takes either.)
        if (!u.index && u.parent.empty() && (!same_kind || u.primary == primary) && key_col_names(*c, u) == names && inc_names(*c, u) == incs) {
            own.push_back(&u);
        }
    }
    if (!own.empty()) {
        const UniqueKey& u = *own[0];
        LOGOS_TRY_VOID(st.set_key_tree(ckey, u.name, pname, u.made_inh, u.invalid));
        return !u.invalid;
    }
    if (primary && std::ranges::any_of(c->uniques, [](const UniqueKey& u) { return !u.index && u.primary; })) {
        return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", c->name));
    }
    std::vector<int> ccols;
    ColNames joined;
    for (const auto& n: names) {
        const int i = c->find(n);
        if (i < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
        ccols.push_back(i);
        joined.add(n);
    }
    for (const auto& n: incs) {
        if (c->find(n) < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", n));
        joined.add(n);
    }
    if (c->part_spec) { LOGOS_TRY_VOID(check_part_unique(st, *c, c->part_spec.get(), ccols, primary ? "PRIMARY KEY" : "UNIQUE")); }
    const std::string name = choose_name(c->name, primary ? std::string_view{} : std::string_view(joined), primary ? "pkey" : "key",
                                         [&](const std::string& n) { return name_taken(st, c->schema, n); });
    if (!c->part_spec) { LOGOS_TRY_VOID(rows_unique(st, *c, names, name)); }
    auto keys = partition_keys_sql(*c);
    keys.push_back(PartKeySql{name, names, primary, incs});
    LOGOS_TRY_VOID(set_partition_keys(st, *c, keys));
    LOGOS_TRY_VOID(st.set_key_tree(ckey, name, pname, true, false));
    if (!c->part_spec) return true;
    auto c2 = st.catalog().table(ckey);
    LOGOS_TRY(bool valid, key_partitions(st, *c2, name));
    if (!valid) { LOGOS_TRY_VOID(st.set_key_tree(ckey, name, pname, true, true)); }
    return valid;
}

// P1c2b: the key `name` of the partitioned table `t` in each of its
// partitions (DefineIndex's recursion); whether each attached one is valid.
Expected<bool> key_partitions(Storage& st, const Table& t, const std::string& name)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    bool valid = true;
    for (const auto& k: parts) {
        auto t2 = st.catalog().table(rel_key(t.schema, t.name));
        if (!t2) break;
        LOGOS_TRY(bool v, partition_key_ensured(st, *t2, name, k));
        valid &= v;
    }
    return valid;
}

// P1c2b: a new partition `ckey` of `t` (CREATE TABLE ... PARTITION OF, ATTACH
// PARTITION): t's keys in it.
Expected<void> partition_keys_ensured(Storage& st, const Table& t, const std::string& ckey)
{
    std::vector<std::string> names;
    for (const auto& u: t.uniques) {
        if (!u.index) names.push_back(u.name);
    }
    const auto tkey = rel_key(t.schema, t.name);
    for (const auto& n: names) {
        auto t2 = st.catalog().table(tkey);
        if (!t2) break;
        LOGOS_TRY(bool valid, partition_key_ensured(st, *t2, n, ckey, true));
        (void)valid;   // (an invalid attached key leaves t's as it is: AttachPartitionEnsureIndexes)
    }
    return {};
}

// P1c2b: validatePartitionedIndex for the key `name` of the partitioned
// table `tkey`: valid when each partition has a valid key attached to it;
// its parent's tried then.
Expected<void> validate_part_key(Storage& st, std::string tkey, std::string name)
{
    for (int depth = 0; depth < 1000; depth++) {
        auto t = st.catalog().table(tkey);
        if (!t) return {};
        const UniqueKey* u = key_of_name(*t, name);
        if (!u || !u->invalid) return {};
        LOGOS_TRY(auto parts, partition_keys_of(st, *t));
        for (const auto& k: parts) {
            auto c = st.catalog().table(k);
            if (!c) return {};
            const bool ok = std::ranges::any_of(c->uniques, [&](const UniqueKey& x) { return !x.index && x.parent == name && !x.invalid; });
            if (!ok) return {};
        }
        LOGOS_TRY_VOID(st.set_key_tree(tkey, name, u->parent, u->made_inh, false));
        if (!t->partition() || u->parent.empty()) return {};
        auto up = st.catalog().table_of_rid(t->part_parent);
        if (!up) return {};
        tkey = rel_key(up->schema, up->name);
        name = u->parent;
    }
    return {};
}

// P1c2b: the keys attached to the key `name` of the partitioned table `t`,
// down its tree, dropped (its own drop: RemoveConstraintById's dependents).
Expected<void> drop_attached_keys(Storage& st, const Table& t, const std::string& name)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& k: parts) {
        auto c = st.catalog().table(k);
        if (!c) continue;
        std::vector<std::string> gone;
        for (const auto& u: c->uniques) {
            if (!u.index && u.parent == name) gone.push_back(u.name);
        }
        if (gone.empty()) continue;
        if (c->part_spec) {
            for (const auto& n: gone) { LOGOS_TRY_VOID(drop_attached_keys(st, *c, n)); }
            c = st.catalog().table(k);
        }
        auto keys = partition_keys_sql(*c);
        std::erase_if(keys, [&](const PartKeySql& d) { return std::ranges::contains(gone, d.name); });
        LOGOS_TRY_VOID(set_partition_keys(st, *c, keys));
    }
    return {};
}

// P1c2b: the keys attached to the key `before` of `t` attached to `after`
// (its RENAME CONSTRAINT).
Expected<void> relink_keys(Storage& st, const Table& t, const std::string& before, const std::string& after)
{
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& k: parts) {
        auto c = st.catalog().table(k);
        if (!c) continue;
        for (const auto& u: c->uniques) {
            if (!u.index && u.parent == before) { LOGOS_TRY_VOID(st.set_key_tree(k, u.name, after, u.made_inh, u.invalid)); }
        }
    }
    return {};
}

// S16: a constraint's rename in the definition of a table that is no partition.
Expected<void> rename_by_text(Storage& st, const Table& t, std::string_view name, std::string_view now)
{
    return alter_by_text(st, t, std::format("ALTER TABLE {} RENAME CONSTRAINT {} TO {}", sql_ident(t.name), sql_ident(name), sql_ident(now)));
}

// S16: the CHECK or NOT NULL `name` of a table renamed: what is kept by its name, in its partitions too.
Expected<void> constraint_tree_renamed(Storage& st, const std::string& key, const std::string& name, const std::string& now)
{
    auto t = st.catalog().table(key);
    LOGOS_TRY_VOID(st.constraint_renamed(t->oid, name, now));
    if (!t->part_spec) return {};
    LOGOS_TRY(auto parts, partition_keys_of(st, *t));
    for (const auto& pk: parts) { LOGOS_TRY_VOID(constraint_tree_renamed(st, pk, name, now)); }
    return {};
}

// S16 (docs/sql-stored-expressions-design.md): the key `name` of a table, partitioned or a partition or neither,
// renamed, and its index with it, by RENAME CONSTRAINT and by a rename of the index (RenameConstraintById's checks).
Expected<void> rename_key(Storage& st, const std::string& key, const std::string& name, const std::string& now)
{
    auto t = st.catalog().table(key);
    const UniqueKey was = *key_of_name(*t, name);
    if (name_taken(st, t->schema, now)) return sql_error("42P07", std::format("relation \"{}\" already exists", now));
    if (std::ranges::contains(t->checks, now, &Table::Check::name) || std::ranges::contains(t->fkeys, now, &ForeignKey::name)
        || std::ranges::contains(t->cols, now, &Column::nn_name)) {
        return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", now, t->name));
    }
    if (t->partition()) {
        auto keys = partition_keys_sql(*t);
        for (auto& k: keys) {
            if (k.name == name) k.name = now;
        }
        LOGOS_TRY_VOID(set_partition_keys(st, *t, keys));
    }
    else { LOGOS_TRY_VOID(rename_by_text(st, *t, name, now)); }
    LOGOS_TRY_VOID(st.set_key_tree(key, now, was.parent, was.made_inh, was.invalid));
    if (t->part_spec) { LOGOS_TRY_VOID(relink_keys(st, *st.catalog().table(key), name, now)); }
    LOGOS_TRY_VOID(st.constraint_renamed(t->oid, name, now));
    return st.rename_constraint_uses(t->oid, name, now);
}

// P1d (E3): ATTACH's and DETACH's partitioned table (ATSimplePermissions'
// ATT_PARTITIONED_TABLE).
Expected<std::shared_ptr<const Table>> partition_command_target(Storage& st, const std::string& key, const Stmt& s)
{
    const AlterRef ar(s);   // B5g3
    auto t = st.catalog().table(key);
    if (t && t->part_spec) return std::shared_ptr<const Table>(t);
    const char* kind = !t ? "views" : t->matview() ? "materialized views" : "tables";
    return sql_error_detail("42809", std::format("ALTER action {} PARTITION cannot be performed on relation \"{}\"", ar.alter_op() == "attach" ? "ATTACH" : "DETACH",
                                                 t ? t->name : ar.name()),
                            std::format("This operation is not supported for {}.", kind));
}

// P1d (E3): ALTER TABLE parent ATTACH PARTITION child FOR VALUES ... | DEFAULT
// (ATExecAttachPartition): the table becomes a partition, its rows staying in
// its containers, checked against its bound.
Expected<void> attach_partition(Prepared& p, Ctx& ctx, const std::string& pkey)
{
    auto& st = storage_of(*ctx.st);
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    const auto ar_part_bound = ar.part_bound();
    LOGOS_TRY(auto parent, partition_command_target(st, pkey, s));
    LOGOS_TRY_VOID(must_own(*p.engine, parent->oid, "table", parent->name));
    const auto ckey = st.catalog().resolve(ar.part_child_schema(), ar.part_child());
    auto child = ckey.empty() ? nullptr : st.catalog().table(ckey);
    // N-R6: ATTACH of a view, a materialized view (ATSimplePermissions' words).
    auto not_attachable = [&](const std::string& name, const char* kind) {
        return sql_error_detail("42809", std::format("ALTER action {} PARTITION cannot be performed on relation \"{}\"", ar.alter_op() == "attach" ? "ATTACH" : "DETACH", name),
                                std::format("This operation is not supported for {}.", kind));
    };
    if (!child) {
        if (!ckey.empty() && st.catalog().view(ckey)) return not_attachable(ar.part_child(), "views");
        return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(ar.part_child_schema(), ar.part_child())));
    }
    if (child->matview()) return not_attachable(child->name, "materialized views");
    LOGOS_TRY_VOID(must_own(*p.engine, child->oid, "table", child->name));
    for (uint64_t o: {parent->oid, child->oid}) {
        if (std::ranges::find(p.engine->busy, o) != p.engine->busy.end()) {   // CheckTableNotInUse
            return sql_error("55006", std::format("cannot ALTER TABLE \"{}\" because it is being used by active queries in this session",
                                                  o == parent->oid ? parent->name : child->name));
        }
    }
    if (child->partition()) return sql_error("42809", std::format("\"{}\" is already a partition", child->name));
    // Circularity: the parent the table or one of its partitions.
    {
        bool circular = child->oid == parent->oid;
        for (std::shared_ptr<const Table> up = parent; !circular && up && up->partition();) {
            up = st.catalog().table_of_rid(up->part_parent);
            circular = up && up->oid == child->oid;
        }
        if (circular) {
            return sql_error_detail("42P07", "circular inheritance not allowed",
                                    std::format("\"{}\" is already a child of \"{}\".", parent->name, child->name));
        }
    }
    {
        const bool ptemp = SessionCatalog::is_temp_schema(st.catalog().schema_name(parent->schema));
        const bool ctemp = SessionCatalog::is_temp_schema(st.catalog().schema_name(child->schema));
        if (ctemp && !ptemp) {
            return sql_error("42P16", std::format("cannot attach a temporary relation as partition of permanent relation \"{}\"", parent->name));
        }
        if (!ctemp && ptemp) {
            return sql_error("42P16", std::format("cannot attach a permanent relation as partition of temporary relation \"{}\"", parent->name));
        }
    }
    for (const auto& c: child->cols) {
        if (c.identity) {
            return sql_error_detail("42P16", std::format("table \"{}\" being attached contains an identity column \"{}\"", child->name, c.name),
                                    "The new partition may not contain an identity column.");
        }
    }
    for (const auto& c: child->cols) {
        if (parent->find(c.name) < 0) {
            return sql_error_detail("42804", std::format("table \"{}\" contains column \"{}\" not found in parent \"{}\"", child->name, c.name,
                                                         parent->name),
                                    "The new partition may contain only the columns present in parent.");
        }
    }
    LOGOS_TRY(auto tree, partition_tree(st, parent->oid));
    if (!tree) return sql_error("XX000", "a partitioned table without its tree");
    const PartNode& node = *tree->nodes.at(parent->oid);
    LOGOS_TRY(const std::string bound_sql, partition_bound_checked(st, ctx, *tree, node, *ar_part_bound, child->name));
    // MergeAttributesIntoExisting
    for (const auto& pc: parent->cols) {
        const int ci = child->find(pc.name);
        if (ci < 0) return sql_error("42804", std::format("child table is missing column \"{}\"", pc.name));
        const auto& cc = child->cols[size_t(ci)];
        if (column_type_text(st, cc) != column_type_text(st, pc)) {
            return sql_error("42804", std::format("child table \"{}\" has different type for column \"{}\"", child->name, pc.name));
        }
        if (cc.type.coll != pc.type.coll) {
            return sql_error("42804", std::format("child table \"{}\" has different collation for column \"{}\"", child->name, pc.name));
        }
        if (pc.not_null && !cc.not_null) {
            return sql_error("42804", std::format("column \"{}\" in child table \"{}\" must be marked NOT NULL", pc.name, child->name));
        }
        if (pc.generated && !cc.generated) return sql_error("42804", std::format("column \"{}\" in child table must be a generated column", pc.name));
        if (!pc.generated && cc.generated) return sql_error("42804", std::format("column \"{}\" in child table must not be a generated column", pc.name));
    }
    // MergeConstraintsIntoExisting
    for (const auto& pk: parent->checks) {
        auto it = std::ranges::find(child->checks, pk.name, &Table::Check::name);
        if (it == child->checks.end()) return sql_error("42804", std::format("child table is missing constraint \"{}\"", pk.name));
        if (!l3::same(*it->expr, *pk.expr, l3::Scope{child.get()})) {
            return sql_error("42804", std::format("child table \"{}\" has different definition for check constraint \"{}\"", child->name, pk.name));
        }
    }
    LOGOS_TRY(auto child_leaves, leaves_of(st, *child));
    // Its SQL: a partition's, its own NOT NULLs, defaults and CHECKs (all of
    // its: local), its PARTITION BY.
    // A column of a default in the parent and none in the table: DEFAULT NULL
    // (none: an attached table's defaults are its own, a write through the
    // parent its).
    ast::Expr null_v;
    null_v.kind = EK::literal;
    null_v.lit = Lit::null;
    const ExprH null_lit = make_node(std::move(null_v));
    std::vector<ColumnDef> own_cols;
    for (const auto& c: child->cols) {
        const bool own_default = c.default_ && !c.generated && !c.domain_default;
        const auto& pc = parent->cols[size_t(parent->find(c.name))];
        const bool parents = pc.default_ && !pc.generated;
        // Its NOT NULLs its own (one the parent's has merged into it keeps its
        // name: MergeConstraintsIntoExisting; conislocal, coninhcount 1).
        const bool own_nn = c.not_null;
        if (!own_nn && !own_default && !parents) continue;
        ColumnDef o;
        o.name = c.name;
        o.options_only = true;
        o.not_null = own_nn;
        if (own_nn) o.nn_name = c.nn_name;
        if (own_default) o.default_ = c.default_;
        else if (parents) o.default_ = null_lit;
        own_cols.push_back(std::move(o));
    }
    std::vector<CheckDef> own_checks;
    for (const auto& k: child->checks) {   // the parent's merged into them (not local)
        if (!std::ranges::any_of(parent->checks, [&](const Table::Check& x) { return x.name == k.name; })) {
            own_checks.push_back(CheckDef{k.name, k.expr, !k.validated});
        }
    }
    std::string sql = std::format("CREATE {}TABLE {}.{} PARTITION OF {}.{} ", child->unlogged ? "UNLOGGED " : "", sql_ident(st.catalog().schema_name(child->schema)),
                                  sql_ident(child->name), sql_ident(st.catalog().schema_name(parent->schema)), sql_ident(parent->name));
    sql += partition_own_sql(own_cols, own_checks, partition_keys_sql(*child));   // P1c2b: its keys its own
    sql += bound_sql;
    if (child->part_spec) sql += part_spec_sql(*child->part_spec);
    if (!child->reloptions.empty()) {
        sql += " WITH (";
        for (size_t i = 0; i < child->reloptions.size(); i++) sql += std::format("{}{} = {}", i ? ", " : "", child->reloptions[i].first, child->reloptions[i].second);
        sql += ")";
    }
    LOGOS_TRY(auto stmts, parse_sql(sql));
    LOGOS_TRY(auto nt, partition_table_of(*parent, stmts.at(0), nullptr));
    nt->sql = sql;
    for (auto& c: nt->cols) {   // P1c2b: its NOT NULLs merged into the parent's (MergeConstraintsIntoExisting: not local)
        const int pc = parent->find(c.name);
        c.nn_merged = c.not_null && pc >= 0 && parent->cols[size_t(pc)].not_null;
    }
    LOGOS_TRY_VOID(st.reparent(ckey, std::move(nt)));
    auto made = st.catalog().table(ckey);
    if (!made) return sql_error("XX000", "an attached partition not found");
    // AttachPartitionEnsureIndexes: the parent's indexes in it (one of the
    // same definition and no parent attached; P1c2a), its keys (P1c2b).
    LOGOS_TRY_VOID(partition_indexes_ensured(st, *parent, *made));
    LOGOS_TRY_VOID(partition_keys_ensured(st, *parent, ckey));
    LOGOS_TRY_VOID(partition_triggers_cloned(st, *parent, ckey));   // P1c3
    LOGOS_TRY_VOID(partition_fkeys_cloned(st, *parent, ckey, true, ctx));   // P1c4a: its rows checked
    LOGOS_TRY_VOID(fk_ref_parts_refreshed(st));   // P1c4b
    made = st.catalog().table(ckey);
    // Its rows checked against its partition constraint, then the DEFAULT's
    // against the DEFAULT's (ATRewriteTables' phase 3).
    LOGOS_TRY(auto nt2, partition_tree(st, made->oid));
    LOGOS_TRY(child_leaves, leaves_of(st, *made));
    for (const auto& lf: child_leaves) {
        bool bad = false;
        Row scratch;
        LOGOS_TRY_VOID(st.stream(*lf, [&](int64_t, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            Row row(r.begin(), r.end());
            LOGOS_TRY(bool in, partition_row_in(*nt2, rel_row(*nt2, lf->oid, nt2->root->oid, row, scratch), ctx, made->oid));
            bad = !in;
            return in;
        }));
        if (bad) return sql_error("23514", std::format("partition constraint of relation \"{}\" is violated by some row", lf->name));
    }
    if (ar_part_bound->kind != 'd' && node.def >= 0) {
        const std::string dname = child_name(st, node.children[size_t(node.def)]);
        auto def = st.catalog().table(node.children[size_t(node.def)].key);
        bool bad = false;
        if (def) {
            Row scratch;
            LOGOS_TRY_VOID(st.stream(*def, [&](int64_t, RowRef r) -> Expected<bool> {
                if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                Row row(r.begin(), r.end());
                LOGOS_TRY(bad, partition_row_in(*nt2, rel_row(*nt2, def->oid, nt2->root->oid, row, scratch), ctx, made->oid));
                return !bad;
            }));
        }
        if (bad) {
            return sql_error("23514", std::format("updated partition constraint for default partition \"{}\" would be violated by some row", dname));
        }
    }
    return {};
}

// P1d (E3): ALTER TABLE parent DETACH PARTITION child [CONCURRENTLY |
// FINALIZE] (ATExecDetachPartition): the partition becomes a table, its
// rows staying in its containers; what it inherited its own (its columns,
// NOT NULLs, defaults, CHECKs, keys, indexes). CONCURRENTLY is the plain
// detach here (no reader waits for it); FINALIZE has no detach pending.
Expected<void> detach_partition(Prepared& p, Ctx& ctx, const std::string& pkey)
{
    auto& st = storage_of(*ctx.st);
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    LOGOS_TRY(auto parent, partition_command_target(st, pkey, s));
    LOGOS_TRY_VOID(must_own(*p.engine, parent->oid, "table", parent->name));
    const auto ckey = st.catalog().resolve(ar.part_child_schema(), ar.part_child());
    auto child = ckey.empty() ? nullptr : st.catalog().table(ckey);
    if (!child) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(ar.part_child_schema(), ar.part_child())));
    if (child->part_parent != parent->oid) {
        return sql_error("42P01", std::format("relation \"{}\" is not a partition of relation \"{}\"", child->name, parent->name));
    }
    if (ar.part_detach() == "finalize") {
        return sql_error_detail("55000", std::format("cannot complete detaching partition \"{}\"", child->name), "There's no pending concurrent detach.");
    }
    if (ar.part_detach() == "concurrently") {
        if (st.in_transaction() || p.engine->implicit_block) {
            return sql_error("25001", "ALTER TABLE ... DETACH CONCURRENTLY cannot run inside a transaction block");
        }
        LOGOS_TRY(auto tree, partition_tree(st, parent->oid));
        if (tree && tree->nodes.at(parent->oid)->def >= 0) {
            return sql_error("55000", "cannot detach partitions concurrently when a default partition exists");
        }
    }
    for (uint64_t o: {parent->oid, child->oid}) {
        if (std::ranges::find(p.engine->busy, o) != p.engine->busy.end()) {
            return sql_error("55006", std::format("cannot ALTER TABLE \"{}\" because it is being used by active queries in this session",
                                                  o == parent->oid ? parent->name : child->name));
        }
    }
    LOGOS_TRY_VOID(fk_partition_removable(st, *child, ctx));   // P1c4b
    const std::string sql = table_definition_sql(st, *child);
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.empty() || stmts[0]->kind != SK::create_table) return sql_error("XX000", std::format("a detached partition's SQL: {}", sql));
    LOGOS_TRY(auto nt, table_of(*stmts[0], &st.catalog()));
    for (size_t i = 1; i < stmts.size(); i++) {   // (P1c2b: its keys of another's columns)
        LOGOS_TRY_VOID(apply_alter(*nt, *stmts[i], &st.catalog()));
    }
    nt->sql = sql;
    nt->schema = child->schema;
    // P1c2a: its indexes attached to the parent's are detached.
    const auto parent_key = rel_key(parent->schema, parent->name);
    std::vector<std::string> attached;
    for (const Index* ix: st.catalog().contents().indexes) {
        if (ix->table != ckey || !ix->parent) continue;
        const Index* up = index_of_rid(st, ix->parent);
        if (up && up->table == parent_key) attached.push_back(rel_key(ix->schema, ix->name));
    }
    LOGOS_TRY_VOID(st.reparent(ckey, std::move(nt)));
    for (const auto& k: attached) {
        if (const Index* ix = st.catalog().index(k)) { LOGOS_TRY_VOID(st.set_index_tree(k, 0, ix->valid)); }
    }
    LOGOS_TRY_VOID(partition_fkeys_detached(st, *parent, ckey));   // P1c4a: its clones its own
    LOGOS_TRY_VOID(fk_ref_parts_refreshed(st));   // P1c4b
    return partition_trigger_clones_dropped(st, ckey);   // P1c3
}

// P1c1: ALTER TABLE of a partition: its own CHECKs, NOT NULLs and defaults
// (ATExecAddConstraint, ATExecDropConstraint, ATExecSetNotNull, ... of a
// partition), its rows checked by what it adds.
Expected<void> alter_partition(Prepared& p, const std::string& key, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    const auto ar_default_ = ar.default_();
    const auto ar_unique_keys = ar.unique_keys();
    const auto ar_checks = ar.checks();
    const auto ar_key_names = ar.key_names();
    const auto ar_fkeys = ar.fkeys();
    auto pv = st.catalog().table(key);
    const std::string name = pv->name;
    const uint64_t oid = pv->oid;
    LOGOS_TRY_VOID(must_own(*p.engine, oid, "table", name));
    auto parent = st.catalog().table_of_rid(pv->part_parent);
    if (!parent) return sql_error("XX000", "a partition without its parent");
    const auto root = pv;   // (its columns: the root's)
    auto [cols, checks] = partition_own_of(*pv);   // S4d
    std::vector<CheckDef> inherited;
    for (const auto& c: parent->checks) inherited.push_back(CheckDef{c.name, c.expr, !c.validated});
    auto parent_nn = [&](size_t i) {   // (E4: by name: the partition may be of another order)
        const int c = parent->find(root->cols[i].name);
        return c >= 0 && parent->cols[size_t(c)].not_null;
    };
    // Its rows (its leaves'), `f` false stops.
    auto rows = [&](const std::function<Expected<bool>(const Row&)>& f) -> Expected<void> {
        return st.stream(*pv, [&](int64_t, RowRef r) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            Row row(r.begin(), r.end());
            return f(row);
        });
    };
    auto column = [&](const std::string& c) -> Expected<size_t> {
        const int i = root->find(c);
        if (i < 0) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c, name));
        return size_t(i);
    };
    auto own_col = [&](size_t i) -> ColumnDef& {
        for (auto& c: cols) {
            if (c.name == root->cols[i].name) return c;
        }
        ColumnDef c;
        c.name = root->cols[i].name;
        c.options_only = true;
        cols.push_back(std::move(c));
        return cols.back();
    };
    auto check_failing = [&](ExprRef e, const std::string& cname) -> Expected<void> {
        std::vector<SqlType> pts;
        Binder b(st, p.plan_pool, pts);
        LOGOS_TRY(auto check, b.bind_check_over(e, *root));
        LOGOS_TRY(auto be, compile(std::move(check)));
        bool bad = false;
        Row failing;
        LOGOS_TRY_VOID(rows([&](const Row& row) -> Expected<bool> {
            LOGOS_TRY(auto v, eval(*be, row, ctx));
            bad = !v.null && !v.b;
            if (bad) failing = row;
            return !bad;
        }));
        if (bad) {   // (its leaf's name: PostgreSQL validates each)
            return sql_error("23514", std::format("check constraint \"{}\" of relation \"{}\" is violated by some row", cname,
                                                  row_relation(st, *pv, failing, ctx)));
        }
        return {};
    };
    const bool own_check = std::ranges::find(checks, ar.column(), &CheckDef::name) != checks.end();
    const bool inh_check = std::ranges::find(inherited, ar.column(), &CheckDef::name) != inherited.end();
    const std::string& o = ar.alter_op();
    if (o == "default") {
        LOGOS_TRY(const size_t i, column(ar.column()));
        const auto& col = root->cols[i];
        if (col.identity || col.generated) {
            return sql_error("42601", std::format("column \"{}\" of relation \"{}\" is {} column", ar.column(), name,
                                                  col.identity ? "an identity" : "a generated"));
        }
        ExprH d = ar_default_;
        if (d) {
            std::vector<SqlType> pts;
            Binder b(st, p.plan_pool, pts);
            LOGOS_TRY(auto e, b.bind_scalar(*d, "DEFAULT"));
            LOGOS_TRY_VOID(b.coerce_assign(e, col.type, col.name));
        }
        else {   // DROP DEFAULT: none, the inherited one too
            ast::Expr n;
            n.kind = EK::literal;
            n.lit = Lit::null;
            n.text = "NULL";
            d = make_node(std::move(n));
        }
        own_col(i).default_ = d;
    }
    else if (o == "set_not_null") {
        LOGOS_TRY(const size_t i, column(ar.column()));
        auto& c = own_col(i);
        if (!c.not_null) {
            bool null = false;
            Row failing;
            LOGOS_TRY_VOID(rows([&](const Row& row) -> Expected<bool> {
                null = row[i].null;
                if (null) failing = row;
                return !null;
            }));
            if (null) {
                return sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", ar.column(),
                                                      row_relation(st, *pv, failing, ctx)));
            }
            c.not_null = true;
        }
    }
    else if (o == "drop_not_null") {
        LOGOS_TRY(const size_t i, column(ar.column()));
        if (parent_nn(i)) return sql_error("42P16", std::format("column \"{}\" is marked NOT NULL in parent table", ar.column()));
        own_col(i).not_null = false;
    }
    else if (o == "add_constraint" && !ar_unique_keys.empty()) {
        // P1c2b: its own key (ATExecAddIndexConstraint of a partition): named
        // as a table's, its rows checked; a partitioned partition's in its
        // partitions (ONLY: none, invalid).
        if (ar_unique_keys.size() != 1 || !ar_checks.empty()) return sql_error("42601", "ADD CONSTRAINT adds one constraint");
        const bool pk = ar.has_pk();
        std::vector<int> kcols;
        PartKeySql d{{}, {}, pk};
        ColNames joined;
        for (const auto& c: ar_unique_keys[0]) {
            const int i = root->find(c);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
            kcols.push_back(i);
            d.cols.push_back(root->cols[size_t(i)].name);
            joined.add(d.cols.back());
        }
        const auto ar_key_includes = ar.key_includes();   // (kept: key_include points into it)
        if (const auto* inc = key_include(ar_key_includes, 0)) {   // PB4
            for (const auto& c: *inc) {
                const int i = root->find(c);
                if (i < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
                d.include.push_back(root->cols[size_t(i)].name);
                joined.add(d.include.back());
            }
        }
        if (pk && std::ranges::any_of(pv->uniques, [](const UniqueKey& u) { return !u.index && u.primary; })) {
            return sql_error("42P16", std::format("multiple primary keys for table \"{}\" are not allowed", name));
        }
        d.name = ar_key_names.empty() ? std::string() : ar_key_names[0];
        if (!d.name.empty() && name_taken(st, pv->schema, d.name)) return sql_error("42P07", std::format("relation \"{}\" already exists", d.name));
        if (d.name.empty()) {
            d.name = choose_name(name, pk ? std::string_view{} : std::string_view(joined), pk ? "pkey" : "key",
                                 [&](const std::string& n) { return n == name || name_taken(st, pv->schema, n); });
        }
        if (pv->part_spec) { LOGOS_TRY_VOID(check_part_unique(st, *pv, pv->part_spec.get(), kcols, pk ? "PRIMARY KEY" : "UNIQUE")); }
        if (pk) {
            for (int c: kcols) {
                if (pv->cols[size_t(c)].not_null) continue;
                bool null = false;
                Row failing;
                LOGOS_TRY_VOID(rows([&](const Row& row) -> Expected<bool> {
                    null = row[size_t(c)].null;
                    if (null) failing = row;
                    return !null;
                }));
                if (null) {
                    return sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", pv->cols[size_t(c)].name,
                                                          row_relation(st, *pv, failing, ctx)));
                }
            }
        }
        if (!pv->part_spec) { LOGOS_TRY_VOID(rows_unique(st, *pv, d.cols, d.name)); }
        auto keys = partition_keys_sql(*pv);
        keys.push_back(d);
        LOGOS_TRY_VOID(set_partition_own(st, *st.catalog().table(key), cols, checks, &keys));
        if (!pv->part_spec) return {};
        LOGOS_TRY(auto parts, partition_keys_of(st, *pv));
        bool valid = parts.empty();
        if (!ar.only() && !parts.empty()) { LOGOS_TRY(valid, key_partitions(st, *st.catalog().table(key), d.name)); }
        if (!valid) { LOGOS_TRY_VOID(st.set_key_tree(key, d.name, {}, false, true)); }
        return {};
    }
    else if (o == "add_constraint" && !ar_fkeys.empty()) {
        // P1c4a: a partition's own foreign key (a partitioned one's cloned below).
        return create_fkeys(st, key, ar_fkeys, true, ctx, ar.only());
    }
    else if (o == "add_constraint") {
        if (ar_checks.empty()) return sql_error("0A000", "this form of ADD CONSTRAINT is not supported on a partition");
        const auto& k = ar_checks[0];
        if (expr_has_subquery(*k.expr)) return sql_error("0A000", "cannot use subquery in check constraint");
        Table names = *root;
        names.checks.clear();
        for (const auto& c: inherited) names.checks.push_back(Table::Check{c.name, c.expr});
        for (const auto& c: checks) names.checks.push_back(Table::Check{c.name, c.expr});
        std::string cname = k.name.empty() ? check_name(names, name, *k.expr) : k.name;
        if (std::ranges::any_of(names.checks, [&](const Table::Check& c) { return c.name == cname; })) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", cname, name));
        }
        if (!ar.not_valid()) { LOGOS_TRY_VOID(check_failing(*k.expr, cname)); }
        else {
            std::vector<SqlType> pts;
            Binder b(st, p.plan_pool, pts);
            LOGOS_TRY_VOID(b.bind_check_over(*k.expr, *root));
        }
        checks.push_back(CheckDef{cname, k.expr, ar.not_valid()});
    }
    else if ((o == "drop_constraint" || o == "validate_constraint" || o == "rename_constraint" || o == "alter_constraint"
              || o == "alter_constraint_inherit")
             && std::ranges::find(pv->fkeys, ar.column(), &ForeignKey::name) != pv->fkeys.end()) {
        return alter_constraint(p, key, ctx);   // P1c4a: a partition's foreign keys (its own, its clones)
    }
    else if (o == "drop_constraint" || o == "validate_constraint" || o == "rename_constraint") {
        // A NOT NULL of its own: <partition>_<column>_not_null.
        int nn = -1;
        for (size_t i = 0; i < root->cols.size(); i++) {
            if (ar.column() == std::format("{}_{}_not_null", name, root->cols[i].name)) nn = int(i);
        }
        const UniqueKey* uk = key_of_name(*pv, ar.column());
        if (nn >= 0 && o == "drop_constraint") {
            if (parent_nn(size_t(nn))) {
                return sql_error("42P16", std::format("cannot drop inherited constraint \"{}\" of relation \"{}\"", ar.column(), name));
            }
            own_col(size_t(nn)).not_null = false;
        }
        else if (uk) {
            // P1c2b: a key: one attached to its parent's not dropped alone;
            // its own dropped with those attached to it.
            if (o == "validate_constraint") return {};
            const std::string before = ar.column();
            if (o == "rename_constraint") return rename_key(st, key, before, ar.target());   // S16
            if (!uk->parent.empty()) {
                return sql_error("42P16", std::format("cannot drop inherited constraint \"{}\" of relation \"{}\"", ar.column(), name));
            }
            auto keys = partition_keys_sql(*pv);
            {
                LOGOS_TRY_VOID(not_in_use(p, *pv, "ALTER TABLE"));
                std::vector<std::string> gone;   // S9c: the bodies whose ON CONFLICT names it
                LOGOS_TRY_VOID(drop_objects(st, &p, &ctx, {DepObject{DepObject::K::key, pv->oid, before}}, ar.cascade(), &gone));
                cascade_notice(p, gone);
                if (pv->part_spec) { LOGOS_TRY_VOID(drop_attached_keys(st, *pv, before)); }
                std::erase_if(keys, [&](const PartKeySql& d) { return d.name == before; });
                return set_partition_own(st, *st.catalog().table(key), cols, checks, &keys);
            }
        }
        else if (own_check) {
            auto it = std::ranges::find(checks, ar.column(), &CheckDef::name);
            if (o == "drop_constraint") checks.erase(it);
            else if (o == "validate_constraint") {
                if (!it->not_valid) return {};
                LOGOS_TRY_VOID(check_failing(*it->expr, it->name));
                it->not_valid = false;
            }
            else {
                const bool taken = std::ranges::any_of(checks, [&](const CheckDef& c) { return c.name == ar.target(); })
                                || std::ranges::any_of(inherited, [&](const CheckDef& c) { return c.name == ar.target(); });
                if (taken) return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", ar.target(), name));
                it->name = ar.target();
                LOGOS_TRY_VOID(set_partition_own(st, *st.catalog().table(key), cols, checks));
                return constraint_tree_renamed(st, key, ar.column(), ar.target());   // S16
            }
        }
        else if (inh_check) {
            if (o == "validate_constraint") return {};
            return sql_error("42P16", o == "drop_constraint"
                                          ? std::format("cannot drop inherited constraint \"{}\" of relation \"{}\"", ar.column(), name)
                                          : std::format("cannot rename inherited constraint \"{}\"", ar.column()));
        }
        else if (o == "drop_constraint" && ar.column_if()) {
            notice(p, "00000", std::format("constraint \"{}\" of relation \"{}\" does not exist, skipping", ar.column(), name), {}, "NOTICE");
            return {};
        }
        else {
            return sql_error("42704", o == "rename_constraint" ? std::format("constraint \"{}\" for table \"{}\" does not exist", ar.column(), name)
                                                               : std::format("constraint \"{}\" of relation \"{}\" does not exist", ar.column(), name));
        }
    }
    else {
        return sql_error("0A000", std::format("this form of ALTER TABLE is not supported on partition \"{}\"", name));
    }
    return set_partition_own(st, *st.catalog().table(key), cols, checks);
}

Expected<void> create_table_as(Prepared& p, Ctx& ctx)
{
    auto& st = storage_of(*ctx.st);
    const Stmt& s = *p.stmt;
    const CreateTableRef ts(s);   // B5g2
    const auto ts_args = ts.args();
    const auto ts_names = ts.names();
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    if (ts.matview()) {
        for (const CteRef c: statement_query(s)->with()) {
            if (c.modifies()) return sql_error("0A000", "materialized views must not use data-modifying statements in WITH");
        }
        b.check_populated = !ts.no_data();
    }
    // G13: AS EXECUTE name(args): the prepared statement's columns and rows.
    std::shared_ptr<Prepared> target;
    std::vector<BExprP> exec_args;
    PlanP plan;
    std::shared_ptr<const logos::writ::WritCtr> mv_def;
    QueryH mv_query = statement_query(s);      // QC1: its programs with what they lacked
    if (!ts.exec_name().empty()) {
        LOGOS_TRY(target, find_prepared(*p.engine, ts.exec_name()));
        if (target->stmt->kind != SK::select) return sql_error("42809", "prepared statement is not a SELECT");
        LOGOS_TRY(exec_args, bind_exec_args(p, Exprs(ts_args), ts.exec_name(), *target));
        if (target->version != st.version()) {
            LOGOS_TRY_VOID(rebind(*target));
        }
        plan = std::make_shared<Plan>();
        plan->names = target->names;
        plan->types = target->types;
    }
    else {
        Resolutions rec;   // M3 Q3b: a materialized view's query's names, for its tree
        if (ts.matview()) b.resolutions = &rec, b.defines = std::string(ts.name());
        LOGOS_TRY(plan, compile(b.bind_query(*statement_query(s))));
        b.resolutions = nullptr;
        LOGOS_TRY_VOID(check_perms(*p.engine, b.perms));   // G7b2
        if (ts.matview()) {
            l3::Scope sc;
            sc.cat = &st.catalog().cat();
            sc.rec = &rec;
            const auto path = st.catalog().search_schema_oids();   // S8
            sc.path = &path;
            LOGOS_TRY(auto doc, l3::query_of(*statement_query(s), sc));
            mv_def = std::make_shared<const logos::writ::WritCtr>(std::move(doc));
            if (!rec.programs.empty()) { LOGOS_TRY(mv_query, l3::query_l2(*mv_def, sc)); }
        }
    }
    if (ts_names.size() > plan->types.size()) {
        return sql_error("42601", "too many column names were specified");
    }
    if (ts.matview()) {   // G11: transformCreateTableAsStmt's checks
        if (!pts.empty()) return sql_error("0A000", "materialized views may not be defined using bound parameters");
        for (const auto& [schema, name]: query_relations(*mv_query)) {
            const auto key = st.catalog().resolve(schema, name);
            if (key.empty()) continue;
            uint64_t oid = 0;
            const char* what = "table";
            if (auto x = st.catalog().table(key)) oid = x->oid;
            else if (const auto* v = st.catalog().view(key)) oid = v->oid, what = "view";
            if (oid && SessionCatalog::is_temp_id(oid)) {
                return sql_error_detail("0A000", "materialized views must not use temporary objects",
                                        std::format("This view depends on temporary {} {}.", what, name));
            }
        }
    }
    auto t = std::make_shared<Table>();
    t->name = ts.name();
    t->unlogged = ts.unlogged();   // H-R8
    LOGOS_TRY(t->schema, creation_schema(st, ts, ts.temp()));
    std::string sql = std::string(ts.unlogged() ? "CREATE UNLOGGED TABLE " : "CREATE TABLE ") + sql_ident(ts.name()) + " (";
    for (size_t i = 0; i < plan->types.size(); i++) {
        Column col;
        col.name = i < ts_names.size() ? ts_names[i] : plan->names[i];
        col.type = plan->types[i].id == TypeId::unknown ? SqlType{TypeId::text} : plan->types[i];
        LOGOS_TRY_VOID(storable(col.name, col.type));
        if (t->find(col.name) >= 0) {
            return sql_error("42701", std::format("column \"{}\" specified more than once", col.name));
        }
        LOGOS_TRY_VOID(not_system_column(col.name));
        if (col.type.coll == CollIndeterminate) {
            // G15: CheckAttributeType's.
            return sql_error_detail_hint("42P16", std::format("no collation was derived for column \"{}\" with collatable type {}",
                                                              col.name, type_name(col.type)),
                                         "", "Use the COLLATE clause to set the collation explicitly.");
        }
        sql += (i ? ", " : "") + sql_ident(col.name) + " " + type_name(col.type) + collate_sql(col.type);
        t->cols.push_back(std::move(col));
    }
    t->sql = sql + ")";
    if (ts.matview()) {
        t->mv_sql = s.text;   // qualified by create_table
        t->mv_def = std::move(mv_def);
        t->populated = !ts.no_data();
        // V-b: its options are its table's.
        t->reloptions = ts.reloptions();
        LOGOS_TRY_VOID(check_reloptions(t->reloptions, 'm'));
        std::erase_if(t->reloptions, [](const auto& o) { return o.first.starts_with("toast."); });
        for (size_t i = 0; i < t->reloptions.size(); i++) {
            t->sql += std::format("{}{} = '{}'", i ? ", " : " WITH (", t->reloptions[i].first, t->reloptions[i].second);   // checked: no quotes in it
        }
        if (!t->reloptions.empty()) t->sql += ")";
        if (t->incremental()) {
            LOGOS_TRY_VOID(view_keeping()->check(st, *t, is_program(*statement_query(s)) ? *statement_query(s) : *mv_query));   // a program as written: its places
            number_columns(*t);
            LOGOS_TRY_VOID(st.create_table(t));
            p.engine->created_in[t->oid] = p.engine->current_sub();
            LOGOS_TRY_VOID(st.settle_views(Storage::ViewFill::fill));
            p.changes = int64_t(st.view_rows(t->oid));
            return {};
        }
    }

    std::vector<SqlType> types;
    for (const auto& c: t->cols) types.push_back(c.type);
    Rows rows(types);
    if (target && !ts.no_data()) {
        // H-R8: the target's plan run inside this statement, with its
        // arguments' values (EXECUTE's execute_prepared() ended the statement's own
        // transaction: a temporary table made after it was the session
        // store's uncommitted write, lost at the next failing statement).
        target->params.clear();
        target->param_pool.clear();
        for (const auto& a: exec_args) {
            LOGOS_TRY(Value v, eval(*a, RowRef{}, ctx));
            if (!v.null && has_bytes(v.type)) v.s = target->param_pool.keep(std::string(v.s));
            target->params.push_back(v);
        }
        if (target->version != st.version()) {
            LOGOS_TRY_VOID(rebind(*target));
        }
        LOGOS_TRY_VOID(settle_params(*target));
        LOGOS_TRY_VOID(check_perms(*p.engine, target->perms));
        Ctx tctx{&st, p.run_pool, target->params, {}, {}, {}};
        tctx.session = ctx.session;
        tctx.notices = ctx.notices;
        tctx.work_mem = ctx.work_mem;
        tctx.now = ctx.now;
        LOGOS_TRY_VOID(arm_interrupt(*p.engine, tctx));
        LOGOS_TRY(auto rows_scope, run_cte_stmts(*target, tctx));   // G6
        (void)rows_scope;
        LOGOS_TRY(bool done, run(*target->plan, tctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, rows.append(row));
            (void)n;
            return true;
        }));
        (void)done;
    }
    else if (!ts.no_data()) {
        LOGOS_TRY(bool done, run(*plan, ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, rows.append(row));
            (void)n;
            return true;
        }));
        (void)done;
    }
    number_columns(*t);
    LOGOS_TRY_VOID(st.create_table(t));
    keep_on_commit(st, s, *t);
    auto tab = st.catalog().table(rel_key(t->schema, t->name));
    // COPY FREEZE's rule: created here (Q-R30: CREATE TABLE AS's was not).
    p.engine->created_in[tab->oid] = p.engine->current_sub();
    if (rows.size() > 0) {
        LOGOS_TRY_VOID(st.append_rows(*tab, rows.size(), [&](size_t i, Row& r) { rows.decode(i, r); }));
    }
    p.changes = int64_t(rows.size());
    return {};
}

// LOCK TABLE (docs/msqld-concurrency-design.md, CC4): a no-op, the locks not
// built (one writer per branch); PostgreSQL's checks (LockTableCommand,
// RangeVarCallbackForLockTable, LockTableAclCheck): a transaction block (a
// read-only one's too), each relation a table or a view, the mode's privileges.
Expected<void> lock_table(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const UtilRef s(*p.stmt);   // B5a
    // A function's statement runs in its caller's transaction (RequireTransactionBlock's isTopLevel).
    if (e.fn_depth == 0 && !st.in_block()) return sql_error("25P01", "LOCK TABLE can only be used in transaction blocks");
    const std::string& mode = s.alter_op();
    // PostgreSQL 17's LockTableAclCheck: UPDATE, DELETE, TRUNCATE, MAINTAIN
    // any mode; SELECT ACCESS SHARE; INSERT up to ROW EXCLUSIVE.
    uint32_t privs = priv::update | priv::delete_ | priv::truncate | priv::maintain;
    if (mode == "access share") privs |= priv::select;
    if (mode == "access share" || mode == "row share" || mode == "row exclusive") privs |= priv::insert;
    for (size_t i = 0; i < s.names().size(); i++) {
        if (!s.schemas()[i].empty() && !st.catalog().schema_oid(s.schemas()[i])) {
            return sql_error("3F000", std::format("schema \"{}\" does not exist", s.schemas()[i]));
        }
        LOGOS_TRY_VOID(schema_usage(e, s.schemas()[i]));
        const auto key = st.catalog().resolve(s.schemas()[i], s.names()[i]);
        if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schemas()[i], s.names()[i])));
        uint64_t oid = 0;
        if (auto t = st.catalog().table(key); t && !t->matview()) oid = t->oid;
        else if (const View* v = st.catalog().view(key)) oid = v->oid;
        else {
            const char* what = t ? "materialized views" : st.catalog().sequence(key) ? "sequences" : "this relation kind";
            return sql_error_detail("42809", std::format("cannot lock relation \"{}\"", s.names()[i]),
                                    std::format("This operation is not supported for {}.", what));
        }
        LOGOS_TRY_VOID(check_any(e, oid, 'r', privs, st.catalog().view(key) ? "view" : "table", s.names()[i]));
    }
    return {};
}

Expected<void> refresh_matview(Prepared& p, Ctx& ctx)
{
    auto& st = storage_of(*ctx.st);
    const NamedRef s(*p.stmt);   // B5b
    LOGOS_TRY_VOID(schema_usage(*p.engine, s.schema()));   // H-R15: as VACUUM's, before the name
    const auto key = st.catalog().resolve(s.schema(), s.name());
    auto t = st.catalog().table(key);
    if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(s.schema(), s.name())));
    // H-R7: RefreshMatViewByOid's: a view or another relation is not one.
    if (!t || !t->matview()) return sql_error("42809", std::format("\"{}\" is not a {}materialized view", s.name(), t ? "" : "table or "));
    if (s.concurrently() && s.no_data()) {
        return sql_error("42601", "REFRESH options CONCURRENTLY and WITH NO DATA cannot be used together");
    }
    LOGOS_TRY_VOID(check_any(*p.engine, t->oid, 'r', priv::maintain, "materialized view", t->name));   // PostgreSQL 17's MAINTAIN
    if (s.concurrently()) {
        if (!t->populated) return sql_error("0A000", "CONCURRENTLY cannot be used when the materialized view is not populated");
        bool keyed = false;
        for (const Index* ix: st.catalog().contents().indexes) {
            if (ix->table == key && ix->unique && !ix->where && !ix->gin
                && std::ranges::none_of(ix->exprs, [](const auto& e) { return bool(e); })) keyed = true;
        }
        if (!keyed) {
            return sql_error_detail_hint("55000", std::format("cannot refresh materialized view \"{}.{}\" concurrently",
                                                              st.catalog().schema_name(t->schema), t->name),
                                         "", "Create a unique index with no WHERE clause on one or more columns of the materialized view.");
        }
    }
    LOGOS_TRY_VOID(not_in_use(p, *t, "REFRESH MATERIALIZED VIEW"));
    if (t->incremental() && !s.no_data()) {
        // V-b: the views and what they are computed from are read again, and the differences written.
        const auto fill = t->populated ? Storage::ViewFill::anew : Storage::ViewFill::fill;
        LOGOS_TRY_VOID(st.set_populated(key, true));
        return st.settle_views(fill);
    }
    std::vector<SqlType> types;
    for (const auto& c: t->cols) types.push_back(c.type);
    Rows rows(types);
    if (!s.no_data()) {
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        // H-R7: its query is its owner's (matview.c's SetUserIdAndSecContext):
        // a REFRESH by MAINTAIN read nothing its owner may not (was: unchecked).
        b.bind_as(st.catalog().owner_of(t->oid));
        LOGOS_TRY(auto plan, compile(b.bind_query(*t->mv_query)));
        LOGOS_TRY_VOID(check_perms(*p.engine, b.perms));
        if (plan->types.size() != t->cols.size()) {
            return sql_error("XX000", std::format("materialized view \"{}\": its query gives {} columns for {}", t->name,
                                                  plan->types.size(), t->cols.size()));
        }
        LOGOS_TRY(bool done, run(*plan, ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(uint32_t n, rows.append(row));
            (void)n;
            return true;
        }));
        (void)done;
    }
    LOGOS_TRY_VOID(st.truncate(*t));
    if (rows.size() > 0) {
        LOGOS_TRY_VOID(st.append_rows(*t, rows.size(), [&](size_t i, Row& r) { rows.decode(i, r); }));
        // Its unique indexes, that a writing statement would have looked at (a derived one does at each entry).
        for (const auto& u: t->uniques) {
            LOGOS_TRY_VOID(rows_unique(st, *t, key_col_names(*t, u), u.name));
        }
    }
    return st.set_populated(key, !s.no_data());
}

// Relations dropped (DROP TABLE | VIEW | INDEX, DROP SCHEMA): RESTRICT
// refuses while a view not dropped with them reads one (T7's reverse
// references); CASCADE drops those views and the views that read them first,
// the later made first, then the relations.
// A relation as PostgreSQL's notices name it: its kind, its name, qualified
// when the search path does not find it.
std::string described(Storage& st, const std::string& key)
{
    const auto* v = st.catalog().view(key);
    auto t = st.catalog().table(key);
    auto q = st.catalog().sequence(key);
    const std::string name = v ? v->name : t ? t->name : q ? q->name : key;
    const std::string shown = st.catalog().resolve("", name) == key ? sql_ident(name) : sql_ident(st.catalog().schema_name(key_schema(key))) + "." + sql_ident(name);
    return std::string(v ? "view " : q ? "sequence " : t && t->matview() ? "materialized view " : "table ") + shown;
}

// H-R11: a relation's name as getObjectDescription shows it: qualified when the
// search path does not find it.
std::string shown_rel(Storage& st, const std::string& key, const std::string& name)
{
    return st.catalog().resolve("", name) == key ? sql_ident(name) : sql_ident(st.catalog().schema_name(key_schema(key))) + "." + sql_ident(name);
}

std::optional<ViewShape> view_shape(Storage& st, const View& v)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;   // H-R11: a reader's shape is its query's, not its tables' policies'
    b.check_populated = false;
    auto p = compile(b.bind_query(*v.query));
    if (!p) return std::nullopt;
    ViewShape r{(*p)->names, {}};
    for (size_t i = 0; i < v.cols.size() && i < r.names.size(); i++) r.names[i] = v.cols[i];
    for (const auto& t: (*p)->types) r.types.emplace_back(t.id, t.elem);
    return r;
}

// G11: a materialized view's query's shape, its columns' names its own.
std::optional<ViewShape> view_shape(Storage& st, const Table& mv)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    b.rls_off = true;   // H-R11: a reader's shape is its query's, not its tables' policies'
    b.check_populated = false;
    auto p = compile(b.bind_query(*mv.mv_query));
    if (!p) return std::nullopt;
    ViewShape r;
    for (const auto& c: mv.cols) r.names.push_back(c.name);
    for (const auto& t: (*p)->types) r.types.emplace_back(t.id, t.elem);
    return r;
}

// A reader's (a view's, a materialized view's) shape now; none: gone or not binding.
std::optional<ViewShape> reader_shape(Storage& st, const std::string& key)
{
    if (const auto* v = st.catalog().view(key)) return view_shape(st, *v);
    if (auto t = st.catalog().table(key); t && t->matview()) return view_shape(st, *t);
    return std::nullopt;
}

// The readers (views, materialized views) under `firsts` (a reader, its OID,
// its line), depth first, the readers of one by their OIDs
// (findDependentObjects' order): each once, its line "<it> depends on <the
// one it reads>". `skip`: relations not followed (those dropped together).
Expected<std::vector<std::tuple<std::string, uint64_t, std::string>>>
readers_depth_first(Storage& st, std::vector<std::tuple<std::string, uint64_t, std::string>> firsts, const std::vector<std::string>& skip)
{
    std::vector<std::tuple<std::string, uint64_t, std::string>> out;
    std::set<uint64_t> seen;
    std::vector<std::tuple<std::string, uint64_t, std::string>> stack(firsts.rbegin(), firsts.rend());
    while (!stack.empty()) {
        auto [key, oid, line] = std::move(stack.back());
        stack.pop_back();
        if (!seen.insert(oid).second) continue;
        LOGOS_TRY(auto deps, st.dependents(key));
        std::ranges::sort(deps, std::greater<>{}, [](const auto& d) { return d.second; });
        const std::string self = described(st, key);
        for (auto& [dk, doid]: deps) {
            if (std::find(skip.begin(), skip.end(), dk) != skip.end() || seen.contains(doid)) continue;
            stack.emplace_back(dk, doid, described(st, dk) + " depends on " + self);
        }
        out.emplace_back(std::move(key), oid, std::move(line));
    }
    return out;
}
}   // namespace session_impl

}   // namespace memoria::sql

