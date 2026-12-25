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

// // Partitions (docs/sql-fts-extensions-design.md, P1b): a row's partition (PostgreSQL's
// get_partition_for_tuple) and the leaves a read takes, run by the engine (sql-exec).

#include "compile.hpp"
#include <memoria/sql/dense_key.hpp>

namespace memoria::sql {

namespace {


// PostgreSQL's partition hashing (partbounds.c, hashfn.h).
constexpr uint64_t HashPartitionSeed = 0x7A5B22367996DCFDull;

uint64_t hash_combine64(uint64_t a, uint64_t b) noexcept
{
    a ^= b + 0x49a0f4dd15e5a8e3ull + (a << 54) + (a >> 7);
    return a;
}

uint64_t hash_int8(int64_t v, uint64_t seed) noexcept
{
    // hashint8extended: the halves folded, the sign's way.
    uint32_t lo = uint32_t(v);
    const uint32_t hi = uint32_t(uint64_t(v) >> 32);
    lo ^= v >= 0 ? hi : ~hi;
    return pg_hash_uint32_extended(lo, seed);
}

uint64_t hash_float8(double d, uint64_t seed) noexcept
{
    // hashfloat8extended: 0 and -0 the seed, every NaN one.
    if (d == 0.0) return seed;
    if (std::isnan(d)) d = std::numeric_limits<double>::quiet_NaN();
    char b[sizeof(double)];
    std::memcpy(b, &d, sizeof d);
    return pg_hash_any_extended(std::string_view(b, sizeof b), seed);
}

// A key value's extended hash by its type's hash operator class.
Expected<uint64_t> key_hash(const Value& v, uint64_t seed)
{
    switch (v.type) {
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::date:
            return pg_hash_uint32_extended(uint32_t(int32_t(v.i)), seed);
        case TypeId::oid:
            return pg_hash_uint32_extended(uint32_t(v.i), seed);
        case TypeId::boolean:
            return pg_hash_uint32_extended(uint32_t(int32_t(v.b ? 1 : 0)), seed);
        case TypeId::int8:
        case TypeId::timestamp:
        case TypeId::timestamptz:
        case TypeId::time:
            return hash_int8(v.i, seed);
        case TypeId::float4:
        case TypeId::float8:
            return hash_float8(v.f, seed);
        case TypeId::text:
        case TypeId::varchar:
        case TypeId::name:
        case TypeId::bytea:
        case TypeId::uuid:
            return pg_hash_any_extended(v.s, seed);
        case TypeId::bpchar: {
            std::string_view s = v.s;   // bcTruelen: without its trailing spaces
            while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
            return pg_hash_any_extended(s, seed);
        }
        default:
            return sql_error("0A000", std::format("hash partitioning of type {} is not supported", type_name(SqlType{v.type})));
    }
}

// The sign of (bound - key) over the key's columns (partition_rbound_datum_cmp).
int range_cmp(const std::vector<PartDatum>& bound, std::span<const Value> keys) noexcept
{
    for (size_t i = 0; i < bound.size() && i < keys.size(); i++) {
        if (bound[i].kind == 'n') return -1;
        if (bound[i].kind == 'x') return 1;
        const int c = compare(bound[i].value, keys[i]);
        if (c) return c < 0 ? -1 : 1;
    }
    return 0;
}

}   // namespace 

Expected<int> partition_child(const PartNode& n, std::span<const Value> keys)
{
    switch (n.strategy) {
        case 'l': {
            if (keys[0].null) return n.list_null >= 0 ? n.list_null : n.def;
            if (n.int_list) {
                auto it = n.list_ints.find(keys[0].i);
                return it != n.list_ints.end() ? int(it->second) : n.def;
            }
            std::string b;
            dense::key_append(keys[0], b);
            if (auto it = n.list.find(b); it != n.list.end()) return int(it->second);
            return n.def;
        }
        case 'r': {
            // A NULL in a range key: the DEFAULT's (PostgreSQL's).
            for (const auto& k: keys) {
                if (k.null) return n.def;
            }
            // The last child whose lower bound is at or below the key.
            size_t lo = 0, hi = n.ranges.size();
            while (lo < hi) {
                const size_t mid = (lo + hi) / 2;
                if (range_cmp(n.children[n.ranges[mid]].lower, keys) <= 0) lo = mid + 1;
                else hi = mid;
            }
            if (lo > 0) {
                const auto& ch = n.children[n.ranges[lo - 1]];
                if (range_cmp(ch.upper, keys) > 0) return int(n.ranges[lo - 1]);
            }
            return n.def;
        }
        default: {
            if (n.hash.empty()) return -1;
            LOGOS_TRY(const uint64_t h, partition_row_hash(keys));
            return n.hash[size_t(h % uint64_t(n.hash.size()))];
        }
    }
}

Expected<uint64_t> partition_row_hash(std::span<const Value> keys)
{
    uint64_t h = 0;
    for (const auto& k: keys) {
        if (k.null) continue;
        LOGOS_TRY(auto kh, key_hash(k, HashPartitionSeed));
        h = hash_combine64(h, kh);
    }
    return h;
}

namespace {

// S6b2: a partition key's error placed in its source (by sql-analyze), off the route's path.
Error key_failed(Error err, const PartTree* tree, const PartNode& n, size_t k, const Row& row, Ctx& ctx)
{
    if (!tree) return err;
    return partition_key_error(std::move(err), *tree, n, k, row, ctx);
}

// S6b2: the route's error: the key expression that fails found by routing the row again
// (its error is the route's), placed in its source.
[[gnu::noinline, gnu::cold]] Error route_failed(Error err, const PartTree& tree, const Row& row, Ctx& ctx)
{
    const PartNode* n = tree.root.get();
    std::vector<Value> keys;
    for (int depth = 0; n && depth < 1000; depth++) {
        keys.clear();
        for (size_t k = 0; k < n->keys.size(); k++) {
            const auto& key = n->keys[k];
            if (key.col >= 0) {
                keys.push_back(row[size_t(key.col)]);
                continue;
            }
            auto v = eval(*key.bound, row, ctx);
            if (!v) return key_failed(std::move(err), &tree, *n, k, row, ctx);
            keys.push_back(*v);
        }
        auto i = partition_child(*n, keys);
        if (!i || *i < 0) return err;
        const auto& ch = n->children[size_t(*i)];
        if (!ch.sub) return err;
        n = ch.sub.get();
    }
    return err;
}

}   // namespace

Expected<void> partition_keys(const PartNode& n, const Row& row, Ctx& ctx, std::vector<Value>& keys)
{
    keys.clear();
    for (const auto& k: n.keys) {
        if (k.col >= 0) keys.push_back(row[size_t(k.col)]);
        else {
            LOGOS_TRY(auto v, eval(*k.bound, row, ctx));
            keys.push_back(v);
        }
    }
    return {};
}

namespace {

[[gnu::always_inline]] inline Expected<uint64_t> route(const PartTree& tree, const Row& row, Ctx& ctx, const PartNode** failed)
{
    const PartNode* n = tree.root.get();
    // A level's keys on the stack (a vector a row cost an allocation: 10 % of
    // an INSERT's routing).
    Value kv[8];
    std::vector<Value> more;
    for (int depth = 0; n && depth < 1000; depth++) {
        const size_t nk = n->keys.size();
        Value* keys = kv;
        if (nk > std::size(kv)) {
            more.resize(nk);
            keys = more.data();
        }
        for (size_t k = 0; k < nk; k++) {
            const auto& key = n->keys[k];
            if (key.col >= 0) keys[k] = row[size_t(key.col)];
            else {
                LOGOS_TRY(keys[k], eval(*key.bound, row, ctx));
            }
        }
        LOGOS_TRY(const int i, partition_child(*n, std::span<const Value>(keys, nk)));
        if (i < 0) {
            if (failed) *failed = n;
            return uint64_t(0);
        }
        const auto& ch = n->children[size_t(i)];
        if (!ch.sub) return ch.oid;
        n = ch.sub.get();
    }
    if (failed) *failed = n;
    return uint64_t(0);
}

}   // namespace

Expected<uint64_t> partition_route(const PartTree& tree, const Row& row, Ctx& ctx, const PartNode** failed)
{
    auto r = route(tree, row, ctx, failed);
    if (!r) [[unlikely]] return Unexpected(route_failed(std::move(r.error()), tree, row, ctx));
    return r;
}

Expected<bool> partition_row_in(const PartTree& tree, const Row& row, Ctx& ctx, uint64_t oid)
{
    const PartNode* failed = nullptr;
    LOGOS_TRY(uint64_t leaf, partition_route(tree, row, ctx, &failed));
    for (uint64_t o = leaf ? leaf : failed ? failed->oid : 0; o;) {
        if (o == oid) return true;
        auto it = tree.parent.find(o);
        o = it == tree.parent.end() ? 0 : it->second.first->oid;
    }
    return false;
}

namespace {


bool int_type(TypeId t) noexcept { return t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8; }

// Whether a key of the type is ordered as its bounds' compare() orders it, so
// `<` ... bounds prune a RANGE's or a LIST's children.
bool ordered_key(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2: case TypeId::int4: case TypeId::int8: case TypeId::date: case TypeId::time:
        case TypeId::timestamp: case TypeId::timestamptz: case TypeId::oid: case TypeId::float4:
        case TypeId::float8: case TypeId::numeric: case TypeId::boolean: case TypeId::text:
        case TypeId::varchar: case TypeId::name: case TypeId::bpchar:
            return true;
        default:
            return false;
    }
}

// A conjunct's value at a key's type: 'k' kept, 'n' no row holds (NULL, an
// integer beyond the type: for an equality), 'i' not comparable (ignored),
// 'l' below the type's least, 'g' above its greatest (an integer's).
char key_value(Value& v, TypeId key)
{
    if (v.null) return 'n';
    if (v.type == key) return 'k';
    if (!int_type(v.type) || !int_type(key)) return 'i';
    const int64_t lo = key == TypeId::int2 ? INT16_MIN : key == TypeId::int4 ? INT32_MIN : INT64_MIN;
    const int64_t hi = key == TypeId::int2 ? INT16_MAX : key == TypeId::int4 ? INT32_MAX : INT64_MAX;
    if (v.i < lo) return 'l';
    if (v.i > hi) return 'g';
    v.type = key;
    return 'k';
}

// A key column's conjuncts evaluated.
struct ColState {
    bool none{};                      // no row holds them
    bool has_vals{};
    std::vector<Value> vals;          // the values its equalities and IN lists allow
    std::optional<Value> lo, hi;
    bool lo_strict{}, hi_strict{};
    bool bounded() const noexcept { return has_vals || lo || hi; }
};

struct Pruner {
    const PartRead& r;
    std::unordered_map<uint32_t, ColState> cols;
    std::vector<uint8_t> marks;       // by leaf (r.leaves' index)
    bool nothing{};

    const ColState* state(int col) const
    {
        if (col < 0) return nullptr;
        auto it = cols.find(uint32_t(col));
        return it == cols.end() ? nullptr : &it->second;
    }

    Expected<void> eval_states(RowRef outer, Ctx& ctx)
    {
        // Each key column's type: the tree's keys' (a column of the root).
        auto key_type = [&](uint32_t col) -> std::optional<TypeId> {
            if (col < r.leaves.front().table->cols.size()) return r.leaves.front().table->cols[col].type.id;
            return std::nullopt;
        };
        auto intersect = [](ColState& s, std::vector<Value> vs) {
            if (!s.has_vals) {
                s.has_vals = true;
                s.vals = std::move(vs);
                return;
            }
            std::erase_if(s.vals, [&](const Value& a) { return std::ranges::none_of(vs, [&](const Value& b) { return compare(a, b) == 0; }); });
        };
        for (const auto& [col, e]: r.eqs) {
            auto kt = key_type(col);
            if (!kt) continue;
            LOGOS_TRY(Value v, eval(*e, outer, ctx));
            auto& s = cols[col];
            const char k = key_value(v, *kt);
            if (k == 'i') continue;
            if (k != 'k') {
                s.none = true;
                continue;
            }
            intersect(s, {v});
        }
        for (const auto& b: r.ranges) {
            auto kt = key_type(b.col);
            if (!kt) continue;
            auto& s = cols[b.col];
            if (!b.items.empty()) {
                std::vector<Value> vs;
                bool ignored = false;
                for (const auto& it: b.items) {
                    LOGOS_TRY(Value v, eval(*it, outer, ctx));
                    const char k = key_value(v, *kt);
                    if (k == 'i') ignored = true;
                    if (k == 'k') vs.push_back(std::move(v));
                }
                if (!ignored) intersect(s, std::move(vs));
                continue;
            }
            if (!ordered_key(*kt)) continue;
            LOGOS_TRY(Value v, eval(*b.val, outer, ctx));
            const char k = key_value(v, *kt);
            const bool lower = b.op == Fn::gt || b.op == Fn::ge;
            const bool strict = b.op == Fn::gt || b.op == Fn::lt;
            if (k == 'i') continue;
            if (k == 'n' || (lower && k == 'g') || (!lower && k == 'l')) {
                s.none = true;   // NULL, or beyond every value of the key's type
                continue;
            }
            if (k != 'k') continue;   // below the least (above the greatest): every value
            if (lower) {
                const int c = s.lo ? compare(v, *s.lo) : 1;
                if (c > 0 || (c == 0 && strict)) {
                    s.lo = std::move(v);
                    s.lo_strict = strict;
                }
            }
            else {
                const int c = s.hi ? compare(v, *s.hi) : -1;
                if (c < 0 || (c == 0 && strict)) {
                    s.hi = std::move(v);
                    s.hi_strict = strict;
                }
            }
        }
        for (auto& [col, s]: cols) {
            if (s.has_vals) {
                std::erase_if(s.vals, [&](const Value& v) { return !in_bounds(s, v); });
                if (s.vals.empty()) s.none = true;
            }
            else if (s.lo && s.hi) {
                const int c = compare(*s.lo, *s.hi);
                if (c > 0 || (c == 0 && (s.lo_strict || s.hi_strict))) s.none = true;
            }
            nothing = nothing || s.none;
        }
        return {};
    }

    static bool in_bounds(const ColState& s, const Value& v)
    {
        if (s.lo) {
            const int c = compare(v, *s.lo);
            if (c < 0 || (c == 0 && s.lo_strict)) return false;
        }
        if (s.hi) {
            const int c = compare(v, *s.hi);
            if (c > 0 || (c == 0 && s.hi_strict)) return false;
        }
        return true;
    }

    // The children whose keys' combination of values each is (every key
    // column's values known, at most 64 combinations); false: not so.
    Expected<bool> by_values(const PartNode& n, std::vector<uint8_t>& take)
    {
        size_t combos = 1;
        std::vector<const ColState*> ss;
        for (const auto& k: n.keys) {
            const ColState* s = state(k.col);
            if (!s || !s->has_vals) return false;
            combos *= s->vals.size();
            if (combos > 64) return false;
            ss.push_back(s);
        }
        std::vector<Value> keys(ss.size());
        std::vector<size_t> at(ss.size(), 0);
        for (size_t c = 0; c < combos; c++) {
            for (size_t i = 0; i < ss.size(); i++) keys[i] = ss[i]->vals[at[i]];
            auto ch = partition_child(n, keys);
            if (!ch) return false;   // a type hashing does not take: not pruned
            if (*ch >= 0) take[size_t(*ch)] = 1;
            for (size_t i = ss.size(); i-- > 0;) {
                if (++at[i] < ss[i]->vals.size()) break;
                at[i] = 0;
            }
        }
        return true;
    }

    // A RANGE child's first column's range [lower, upper] meets the bounds.
    static bool range_meets(const PartNode& n, const PartChild& ch, const ColState& s)
    {
        std::optional<Value> lo = s.lo, hi = s.hi;
        bool lo_strict = s.lo_strict, hi_strict = s.hi_strict;
        if (s.has_vals) {
            // The values' least and greatest.
            lo = hi = s.vals.front();
            lo_strict = hi_strict = false;
            for (const auto& v: s.vals) {
                if (compare(v, *lo) < 0) lo = v;
                if (compare(v, *hi) > 0) hi = v;
            }
        }
        const PartDatum& l = ch.lower[0];
        const PartDatum& u = ch.upper[0];
        if (hi) {
            if (l.kind == 'x') return false;
            if (l.kind == 'v') {
                const int c = compare(l.value, *hi);
                if (c > 0 || (c == 0 && hi_strict)) return false;
            }
        }
        if (lo && u.kind == 'v') {
            // Of one column the upper bound is not in it; of more, its rows may
            // have the first column at it.
            const bool open = n.keys.size() == 1;
            const int c = compare(u.value, *lo);
            if (c < 0 || (c == 0 && (open || lo_strict))) return false;
        }
        if (lo && u.kind == 'n') return false;
        return true;
    }

    Expected<void> admit(const PartNode& n)
    {
        std::vector<uint8_t> take(n.children.size(), 0);
        bool all = true;
        const bool expr_key = std::ranges::any_of(n.keys, [](const PartKey& k) { return k.col < 0; });
        if (!expr_key) {
            LOGOS_TRY(bool exact, by_values(n, take));
            if (exact) all = false;
            else if (n.strategy == 'l' || n.strategy == 'r') {
                const ColState* s = state(n.keys[0].col);
                if (s && s->bounded() && ordered_key(n.keys[0].type.id)) {
                    all = false;
                    for (size_t i = 0; i < n.children.size(); i++) {
                        const auto& ch = n.children[i];
                        if (ch.kind == 'd') take[i] = 1;
                        else if (ch.kind == 'r') take[i] = range_meets(n, ch, *s);
                        else if (ch.kind == 'l') {
                            for (const auto& d: ch.values) {
                                if (d.null) continue;
                                if (s->has_vals ? std::ranges::any_of(s->vals, [&](const Value& v) { return compare(v, d.value) == 0; })
                                                : in_bounds(*s, d.value)) {
                                    take[i] = 1;
                                    break;
                                }
                            }
                        }
                        else take[i] = 1;
                    }
                }
            }
        }
        for (size_t i = 0; i < n.children.size(); i++) {
            if (!all && !take[i]) continue;
            const auto& ch = n.children[i];
            if (ch.sub) {
                LOGOS_TRY_VOID(admit(*ch.sub));
                continue;
            }
            auto t = r.tree->tags.find(ch.oid);
            if (t == r.tree->tags.end()) continue;
            const uint32_t at = t->second - 1 - r.first;
            if (at < marks.size()) marks[at] = 1;
        }
        return {};
    }
};

}   // namespace 

Expected<void> part_read_leaves(const PartRead& r, RowRef outer, Ctx& ctx, std::vector<uint32_t>& out)
{
    out.clear();
    if (!ctx.part_pruning) {
        bool on = true;
        if (ctx.session) {
            if (auto v = ctx.session->show("enable_partition_pruning")) on = *v != "off";
        }
        ctx.part_pruning = on;
    }
    if (!*ctx.part_pruning || (r.eqs.empty() && r.ranges.empty())) {
        for (uint32_t i = 0; i < r.leaves.size(); i++) out.push_back(i);
        return {};
    }
    Pruner p{r, {}, std::vector<uint8_t>(r.leaves.size(), 0), false};
    LOGOS_TRY_VOID(p.eval_states(outer, ctx));
    if (p.nothing) return {};
    LOGOS_TRY_VOID(p.admit(*r.node));
    for (uint32_t i = 0; i < r.leaves.size(); i++) {
        if (p.marks[i]) out.push_back(i);
    }
    return {};
}

Expected<std::vector<std::vector<Value>>> partition_srf_rows(int which, uint32_t rel, Ctx& ctx)
{
    StoreAccess& st = *ctx.st;
    std::vector<std::vector<Value>> rows;
    auto rid = st.catalog().rid_of_pg_oid(rel);
    if (!rid) return rows;
    LOGOS_TRY(auto tree, partition_tree(st, *rid));
    if (!tree) return rows;
    auto oid_of = [&](uint64_t r) {
        auto v = reg_in(Value::of_int(TypeId::oid, int64_t(st.catalog().pg_oid(r))), TypeId::regclass, ctx);   // an OID's: no error
        return v ? *v : Value::null_of(TypeId::regclass);
    };
    auto parent_of = [&](uint64_t r) -> uint64_t {
        auto it = tree->parent.find(r);
        return it == tree->parent.end() ? 0 : it->second.first->oid;
    };
    if (which == 0) {   // pg_partition_ancestors
        for (uint64_t r = *rid; r; r = parent_of(r)) rows.push_back({oid_of(r)});
        return rows;
    }
    // pg_partition_tree: find_all_inheritors' order (by level, children by OID).
    std::vector<uint64_t> order{*rid};
    for (size_t i = 0; i < order.size(); i++) {
        auto nit = tree->nodes.find(order[i]);
        if (nit == tree->nodes.end()) continue;
        std::vector<uint64_t> kids;
        for (const auto& c: nit->second->children) kids.push_back(c.oid);
        std::ranges::sort(kids, {}, [&](uint64_t k) { return st.catalog().pg_oid(k); });
        order.insert(order.end(), kids.begin(), kids.end());
    }
    for (uint64_t r: order) {
        const uint64_t par = parent_of(r);
        int level = 0;
        if (r != *rid) {
            for (uint64_t a = par; a; a = parent_of(a)) {
                level++;
                if (a == *rid) break;
            }
        }
        rows.push_back({oid_of(r), par ? oid_of(par) : Value::null_of(TypeId::regclass),
                        Value::of_bool(!tree->nodes.contains(r)), Value::of_int(TypeId::int4, level)});
    }
    return rows;
}

}   // namespace memoria::sql
