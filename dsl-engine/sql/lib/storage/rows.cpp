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

// The table model (docs/sql-architecture-design.md, M1): rows.

#include "internal.hpp"

namespace memoria::sql {

// ---- rows

Expected<void> Storage::stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                               const std::vector<uint8_t>* used, uint64_t from)
{
    return scan(t, nullptr, fn, used, from);
}

Expected<void> Storage::fetch(const Table& t, std::span<const int64_t> ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                              const std::vector<uint8_t>* used)
{
    return scan(t, &ids, fn, used);
}

// P1e: a partitioned table's rows are its leaves': read leaf by leaf, their
// RIDs tagged (part_rid).
Expected<void> Storage::scan_parted(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                                    const std::vector<uint8_t>* used, uint64_t from)
{
    if (from) return sql_error("XX000", "a partitioned table is not read from a row number");
    LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
    if (!tree) return {};
    auto sp = tree->spans.find(t.oid);
    if (sp == tree->spans.end()) return {};
    const auto [first, last] = sp->second;
    bool stopped = false;
    auto leaf_of = [&](uint32_t i) -> std::shared_ptr<Table> {
        auto r = tree->rels.find(tree->leaves[i]);
        return r == tree->rels.end() ? nullptr : catalog().table(r->second.key);
    };
    // E4: a leaf of another column order: its rows as `t`'s, the columns
    // read its own.
    Row conv;
    std::vector<uint8_t> leaf_used;
    auto read_leaf = [&](const Table& leaf, const std::span<const int64_t>* run, uint32_t tag) -> Expected<void> {
        const auto m = tree->orders.empty() ? ColMap{} : col_map(*tree, leaf.oid, t.oid);
        if (m.same()) [[likely]] {
            return scan(leaf, run, [&](int64_t id, RowRef r) -> Expected<bool> {
                LOGOS_TRY(bool more, fn(part_rid(tag, id), r));
                stopped = !more;
                return more;
            }, used);
        }
        if (used) leaf_used = m.used_from(*used, leaf.cols.size());
        return scan(leaf, run, [&](int64_t id, RowRef r) -> Expected<bool> {
            m.apply(r, conv);
            LOGOS_TRY(bool more, fn(part_rid(tag, id), conv));
            stopped = !more;
            return more;
        }, used ? &leaf_used : nullptr);
    };
    if (ids) {
        // A run of one leaf's RIDs by one read of the leaf (E2: one a row
        // cost a leaf's lookup and a read's setup each).
        const auto& all = *ids;
        std::vector<int64_t> locals;
        for (size_t i = 0; i < all.size() && !stopped;) {
            const uint32_t tag = part_tag(all[i]);
            size_t j = i;
            locals.clear();
            while (j < all.size() && part_tag(all[j]) == tag) locals.push_back(part_local(all[j++]));
            i = j;
            if (tag <= first || tag > last) continue;
            auto leaf = leaf_of(tag - 1);
            if (!leaf) continue;
            const std::span<const int64_t> run(locals);
            LOGOS_TRY_VOID(read_leaf(*leaf, &run, tag));
        }
        return {};
    }
    for (uint32_t i = first; i < last && !stopped; i++) {
        auto leaf = leaf_of(i);
        if (!leaf) continue;
        const uint32_t tag = i + 1;
        LOGOS_TRY_VOID(read_leaf(*leaf, nullptr, tag));
    }
    return {};
}

Expected<std::shared_ptr<Table>> Storage::part_leaf(const Table& t, int64_t rid)
{
    LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
    const uint32_t tag = part_tag(rid);
    if (!tree || !tag || tag > tree->leaves.size()) return sql_error("XX000", std::format("a row of \"{}\" in no partition", t.name));
    auto r = tree->rels.find(tree->leaves[tag - 1]);
    std::shared_ptr<Table> leaf = r == tree->rels.end() ? nullptr : catalog().table(r->second.key);
    if (!leaf) return sql_error("XX000", std::format("a row of \"{}\" in no partition", t.name));
    return leaf;
}

Expected<void> Storage::scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                             const std::vector<uint8_t>* used, uint64_t from)
{
    if (t.part_spec) [[unlikely]] return scan_parted(t, ids, fn, used, from);
    auto& m = *impl_;
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    Row row(t.cols.size());
    // The row's large values, read whole (T6); none without a large-value table.
    std::deque<std::string> pool;
    const auto get_large = m.get_large(t, pool);
    const dense::GetLarge* get = m.large_of(t) ? &get_large : nullptr;

    Expected<void> status{};
    // One row, read in place (or gathered when it spans leaves): decoded and
    // passed, its strings views into it; false to stop.
    auto one = [&](int64_t k, std::span<const uint8_t> bytes) -> bool {
        pool.clear();
        if (auto d = dense::decode(types, bytes, row, used, {}, get); !d) {
            status = Unexpected(std::move(d).error());
            return false;
        }
        auto more = fn(k, row);
        if (!more) {
            status = Unexpected(std::move(more).error());
            return false;
        }
        return *more;
    };
    if (t.cluster >= 0) {
        // By key: the key is the entry's, not in the row (T1).
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        const size_t kc = size_t(t.cluster);
        const TypeId kt = t.cols[kc].type.id;
        std::vector<uint8_t> buf;
        auto entry = [&](int64_t k, std::span<const uint8_t> bytes) -> bool {
            pool.clear();
            if (auto d = dense::decode(types, bytes, row, used, {}, get); !d) {
                status = Unexpected(std::move(d).error());
                return false;
            }
            row[kc] = Value::of_int(kt, k);
            auto more = fn(k, row);
            if (!more) {
                status = Unexpected(std::move(more).error());
                return false;
            }
            return *more;
        };
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (ids) {
                for (int64_t id: *ids) {
                    auto ii = c->find_key(id);
                    if (!ii->is_found(id)) continue;
                    if (!entry(id, Impl::entry_bytes(ii, buf))) return;
                }
                return;
            }
            // A leaf at a time: its frame's keys and rows in place.
            for (auto cur = ctr::cursor(*c, from); cur; cur.advance()) {
                if (!entry(int64_t(cur.key()), Impl::run_bytes(cur, buf))) return;
            }
        }));
        return status;
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (ids) {
            // By RID: a descent each.
            for (int64_t id: *ids) {
                bool go = true;
                h->read(uint64_t(id), [&](Span<const uint8_t> r) { go = one(id, {r.data(), r.size()}); });
                if (!go) return;
            }
            return;
        }
        h->scan_at(from, [&](uint64_t rid, Span<const uint8_t> r) { return one(int64_t(rid), {r.data(), r.size()}); });
    }));
    return status;
}

Expected<std::pair<Rows, std::vector<int64_t>>> Storage::read(const Table& t, std::span<const int64_t> ids)
{
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    std::pair<Rows, std::vector<int64_t>> r{Rows(types), {}};
    LOGOS_TRY_VOID(fetch(t, ids, [&](int64_t id, RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, r.first.append(row));
        (void)n;
        r.second.push_back(id);
        return true;
    }));
    return r;
}

Expected<std::pair<Rows, std::vector<int64_t>>> Storage::read(const Table& t)
{
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    std::pair<Rows, std::vector<int64_t>> r{Rows(types), {}};
    LOGOS_TRY_VOID(stream(t, [&](int64_t id, RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, r.first.append(row));
        (void)n;
        r.second.push_back(id);
        return true;
    }));
    return r;
}

bool Storage::moves(const Table& t, const Row& old, const Row& row) const
{
    if (t.cluster < 0) return false;   // (a partitioned table's: the engine's routing)
    const size_t k = size_t(t.cluster);
    return old[k].i != row[k].i;
}

Expected<int64_t> Storage::insert(Table& t, const Row& row)
{
    if (t.part_spec) [[unlikely]] return sql_error("XX000", std::format("a row of the partitioned table \"{}\" not routed to a partition", t.name));
    return put(t, std::nullopt, row, nullptr);
}

Expected<int64_t> Storage::update(Table& t, int64_t rid, const Row& row, const Row& old)
{
    if (t.part_spec) [[unlikely]] {
        // P1e: in its leaf (the engine moved a row that leaves it).
        LOGOS_TRY(auto leaf, part_leaf(t, rid));
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        Row s1, s2;   // E4: the rows as the leaf's
        LOGOS_TRY(int64_t r, put(*leaf, part_local(rid), rel_row(*tree, t.oid, leaf->oid, row, s1), &rel_row(*tree, t.oid, leaf->oid, old, s2)));
        return part_rid(part_tag(rid), r);
    }
    return put(t, rid, row, &old);
}

// A row written: a new one (no rid) or one replaced; the indexes follow. Its RID.
Expected<int64_t> Storage::put_row(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old)
{
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    // The row's RID after: a heap's next or the same; a clustered table's key.
    int64_t new_rid = 0;
    if (t.cluster >= 0) {
        new_rid = row[size_t(t.cluster)].i;
    }
    else if (rid) {
        new_rid = *rid;
    }
    else {
        LOGOS_TRY(new_rid, m.next_rid(t.ctr));
    }
    const bool moved = old && *rid != new_rid;
    // F4: the inverse, while a savepoint is open on OLTP; done once written.
    std::optional<size_t> logged;
    if (m.logging(t)) logged = old ? m.log('u', t, new_rid, *rid, old, &row) : m.log('i', t, new_rid, 0, nullptr, &row);
    auto done = [&] { if (logged) m.undo[*logged].done = true; };
    Row nvals, ovals;
    TextPool pool;   // a derived index's keys' strings (G10)
    for (const auto& e: m.index_cols(t)) {
        LOGOS_TRY(bool nin, m.key_vals(t, e, row, nvals, pool));
        bool oin = false;
        if (old) {
            LOGOS_TRY(oin, m.key_vals(t, e, *old, ovals, pool));
        }
        bool same_key = old != nullptr && !moved && nin == oin;
        for (size_t c = 0; same_key && nin && c < nvals.size(); c++) {
            same_key = ovals[c].null == nvals[c].null
                       && (nvals[c].null || (compare(ovals[c], nvals[c]) == 0 && ovals[c].s == nvals[c].s));
        }
        if (same_key) continue;
        if (oin) {
            LOGOS_TRY_VOID(m.index_remove(e, ovals, *rid));
        }
        if (nin) {
            LOGOS_TRY_VOID(m.unique_check(t, e, nvals, new_rid));
            LOGOS_TRY_VOID(m.index_add(e, nvals, new_rid));
        }
    }
    for (const auto& g: m.gin_cols(t)) {
        TextPool gp;   // an expression's values (FTS4)
        LOGOS_TRY(const Value nv, m.gin_value(t, g, row, gp));
        Value ov;
        if (old) {
            LOGOS_TRY(ov, m.gin_value(t, g, *old, gp));
        }
        if (old && !moved) {
            if (ov.null == nv.null && (nv.null || (compare(ov, nv) == 0 && ov.s == nv.s))) continue;
        }
        if (old) {
            LOGOS_TRY_VOID(m.gin_remove(g, ov, *rid));
        }
        LOGOS_TRY_VOID(m.gin_add(g, nv, new_rid));
    }
    // The old row's large values: deleted once the new row is written (T6).
    std::vector<uint64_t> old_moved;
    if (old) {
        LOGOS_TRY(old_moved, m.moved_of(t, *rid));
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.encode_clustered(t, row);
            const std::span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
            if (moved) (void)c->remove(*rid);
            Impl::clustered_put(*c, new_rid, bytes);
        }));
        LOGOS_TRY_VOID(m.drop_moved(t, old_moved));
        if (!old) t.size_hint++;
        done();
        if (m.telling(t)) [[unlikely]] { LOGOS_TRY_VOID(m.tell_row(t, rid, old, new_rid, row)); }
        return new_rid;
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    m.row_bytes.clear();
    m.row_moved = false;
    const auto put_large = m.put_large(t);
    LOGOS_TRY_VOID(catch_as_error([&]{ dense::encode(types, row, m.row_bytes, &put_large); }));
    const Span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
    if (old) {
        LOGOS_TRY(bool there, catch_as_error([&]{ return h->update(uint64_t(*rid), bytes); }));
        if (!there) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: no row {} to update", t.name, *rid);
        }
        LOGOS_TRY_VOID(m.drop_moved(t, old_moved));
        done();
        if (m.telling(t)) [[unlikely]] { LOGOS_TRY_VOID(m.tell_row(t, rid, old, new_rid, row)); }
        return *rid;
    }
    // A new row: the heap gives its RID, the one the indexes were given.
    LOGOS_TRY(uint64_t given, catch_as_error([&]{ return h->append(bytes); }));
    if (int64_t(given) != new_rid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: the row's RID is {}, not {}", t.name, given, new_rid);
    }
    m.rids_given(t.ctr, new_rid + 1);
    t.size_hint = new_rid + 1;
    done();
    if (m.telling(t)) [[unlikely]] { LOGOS_TRY_VOID(m.tell_row(t, std::nullopt, nullptr, new_rid, row)); }
    return new_rid;
}

// V-b: a write that the incremental views' keeper hears of (docs/sql-datalog-views-design.md, 12).
Expected<int64_t> Storage::put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old)
{
    ViewKeeper* const views = impl_->keeper_for(t, catalog_->version);
    if (!views) [[likely]] return put_row(t, rid, row, old);
    LOGOS_TRY_VOID(impl_->write_on(false));
    LOGOS_TRY_VOID(views->before(*this, t));
    const Row* is = &row;
    Row keyed;
    if (keys_given(t)) {
        LOGOS_TRY(const int64_t key, impl_->listener->key(*this, t, row, rid));
        keyed = row;
        keyed[size_t(t.cluster)].i = key;
        is = &keyed;
    }
    LOGOS_TRY(const int64_t now, put_row(t, rid, *is, old));
    LOGOS_TRY_VOID(views->changed(*this, t, old, rid.value_or(0), is, now));
    return now;
}

Expected<void> Storage::append_rows(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at)
{
    ViewKeeper* const views = impl_->keeper_for(t, catalog_->version);
    if (!views || n == 0 || !views->watches(*this, t)) [[likely]] return append(t, n, row_at);
    if (keys_given(t)) {
        Row r(t.cols.size());
        for (size_t i = 0; i < n; i++) {
            row_at(i, r);
            LOGOS_TRY_VOID(put(t, std::nullopt, r, nullptr));
        }
        return {};
    }
    LOGOS_TRY_VOID(impl_->write_on(false));
    LOGOS_TRY_VOID(views->before(*this, t));
    int64_t first = 0;
    if (t.cluster < 0) {
        LOGOS_TRY(first, impl_->next_rid(t.ctr));
    }
    {
        // append() may write a row at a time, by put().
        struct Quiet {
            bool& on;
            const bool was = std::exchange(on, true);
            ~Quiet() { on = was; }
        } quiet{impl_->rebuilding};
        LOGOS_TRY_VOID(append(t, n, row_at));
    }
    Row r(t.cols.size());
    for (size_t i = 0; i < n; i++) {
        row_at(i, r);
        // A clustered table's RIDs are its rows' keys.
        LOGOS_TRY_VOID(views->changed(*this, t, nullptr, 0, &r, t.cluster < 0 ? first + int64_t(i) : r[size_t(t.cluster)].i));
    }
    return {};
}

Expected<void> Storage::rows_go(const Table& t)
{
    ViewKeeper* const views = impl_->keeper_for(t, catalog_->version);
    if (!views || !views->watches(*this, t)) return {};
    LOGOS_TRY_VOID(impl_->write_on(false));
    LOGOS_TRY_VOID(views->before(*this, t));
    Row r;
    size_t n = 0;
    return stream(t, [&](int64_t rid, RowRef row) -> Expected<bool> {
        if (++n % 4096 == 0) { LOGOS_TRY_VOID(poll()); }
        r.assign(row.begin(), row.end());
        LOGOS_TRY_VOID(views->changed(*this, t, &r, rid, nullptr, 0));
        return true;
    });
}

Expected<int64_t> Storage::next_rid(const Table& t) { return impl_->next_rid(t.ctr); }

Expected<void> Storage::append(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at)
{
    if (t.part_spec) [[unlikely]] return sql_error("XX000", std::format("rows of the partitioned table \"{}\" not routed to a partition", t.name));
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    // Under an OLTP savepoint (F4): a row at a time, each logged; a derived
    // UNIQUE index's (G10) checked at each entry.
    const bool derived_unique = std::ranges::any_of(m.index_cols(t), [](const Impl::IxCols& e) { return e.ix && e.ix->unique; });
    if (m.logging(t) || derived_unique) {
        Row r(t.cols.size());
        for (size_t i = 0; i < n; i++) {
            row_at(i, r);
            LOGOS_TRY(const int64_t id, insert(t, r));
            (void)id;
        }
        return {};
    }
    // Rows with large values: a row at a time (their values go to another
    // container while the row's is written).
    {
        std::vector<SqlType> types;
        bool strings = false;
        for (const auto& c: t.cols) {
            types.push_back(c.type);
            strings |= !dense::in_slot(c.type.id);
        }
        if (strings) {
            Row r(t.cols.size());
            bool large = false;
            for (size_t i = 0; i < n && !large; i++) {
                row_at(i, r);
                large = dense::encoded_size(types, r) > dense::LargeRow;
            }
            if (large) {
                for (size_t i = 0; i < n; i++) {
                    row_at(i, r);
                    LOGOS_TRY(const int64_t id, insert(t, r));
                    (void)id;
                }
                return {};
            }
        }
    }
    const auto ixs = m.index_cols(t);
    const auto gins = m.gin_cols(t);
    std::vector<Impl::KeyRun> runs(ixs.size()), gin_runs(gins.size());
    Row row(t.cols.size()), vals;
    TextPool pool;   // a derived index's keys' strings (G10)
    int64_t first = 0;
    if (t.cluster < 0) {
        LOGOS_TRY(first, m.next_rid(t.ctr));
    }
    // A clustered table's RIDs are the rows' keys.
    std::vector<int64_t> keys;
    for (size_t i = 0; i < n; i++) {
        row_at(i, row);
        const int64_t rid = t.cluster >= 0 ? row[size_t(t.cluster)].i : first + int64_t(i);
        if (t.cluster >= 0) keys.push_back(rid);
        for (size_t x = 0; x < ixs.size(); x++) {
            LOGOS_TRY(bool in, m.key_vals(t, ixs[x], row, vals, pool));
            if (in) { LOGOS_TRY_VOID(m.key_run_add(runs[x], vals, rid)); }
        }
        for (size_t x = 0; x < gins.size(); x++) {
            LOGOS_TRY(auto v, m.gin_value(t, gins[x], row, pool));
            LOGOS_TRY_VOID(m.gin_run_add(gin_runs[x], gins[x], v, rid));
        }
    }
    for (size_t x = 0; x < ixs.size(); x++) {
        LOGOS_TRY_VOID(m.index_add_sorted(ixs[x].first, runs[x]));
        LOGOS_TRY_VOID(m.tell_run(ixs[x].ix, ixs[x].first, runs[x]));
    }
    for (size_t x = 0; x < gins.size(); x++) {
        LOGOS_TRY_VOID(m.index_add_sorted(gins[x].ctr, gin_runs[x]));
        LOGOS_TRY_VOID(m.tell_run(gins[x].ix, gins[x].ctr, gin_runs[x]));
    }

    Recorder* const rec = m.telling(t) && !m.rows_told ? m.rec.get() : nullptr;
    if (rec) [[unlikely]] {
        LOGOS_TRY_VOID(m.tell_needed());
        rec->rows(t.oid);
    }
    Expected<void> told{};
    const auto tell = [&](int64_t rid) { if (rec && told) [[unlikely]] told = rec->row(rid, m.row_bytes); };
    const auto tell_end = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(std::move(told));
        return rec ? rec->rows_end() : Expected<void>{};
    };

    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        // Keys increasing after the table's last: one append; else a row at a time.
        bool ordered = true;
        for (size_t i = 1; ordered && i < keys.size(); i++) ordered = keys[i - 1] < keys[i];
        LOGOS_TRY(bool after, catch_as_error([&]{
            const auto sz = c->size();
            return sz == 0 || keys.empty() || int64_t(c->seek_entry(sz - 1)->current_key()) < keys[0];
        }));
        if (ordered && after) {
            size_t i = 0;
            LOGOS_TRY_VOID(catch_as_error([&]{
                if (n == 0) return;
                c->append_entries([&](auto& buff) {
                    for (size_t k = 0; k < 256 && i < n; k++, i++) {
                        row_at(i, row);
                        m.encode_clustered(t, row);
                        tell(keys[i]);
                        buff.symbols().append_run(0, 1);
                        buff.keys().append(keys[i]);
                        buff.symbols().append_run(1, m.row_bytes.size());
                        buff.values().append(Span<const uint8_t>(m.row_bytes.data(), m.row_bytes.size()));
                    }
                    return i == n;
                });
            }));
        }
        else {
            for (size_t i = 0; i < n; i++) {
                row_at(i, row);
                m.encode_clustered(t, row);
                tell(keys[i]);
                const std::span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
                LOGOS_TRY_VOID(catch_as_error([&]{ Impl::clustered_put(*c, keys[i], bytes); }));
            }
        }
        t.size_hint += int64_t(n);
        return tell_end();
    }

    // The heap: one append of the rows, the RIDs from `first` on.
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    size_t i = 0;
    LOGOS_TRY(uint64_t rid, catch_as_error([&]{
        return h->append_rows([&](auto& buff) {
            // In parts: the producer is called again until it says it is done.
            for (size_t k = 0; k < 256 && i < n; k++, i++) {
                row_at(i, row);
                m.row_bytes.clear();
                dense::encode(types, row, m.row_bytes);
                tell(first + int64_t(i));
                buff.add_row(Span<const uint8_t>(m.row_bytes.data(), m.row_bytes.size()));
            }
            return i == n;
        });
    }));
    if (n > 0 && int64_t(rid) != first) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: the rows' first RID is {}, not {}", t.name, rid, first);
    }
    m.rids_given(t.ctr, first + int64_t(n));
    t.size_hint = first + int64_t(n);
    return tell_end();
}


// The RIDs of a GIN query's rows, ascending (G3): of all (any) of its entries, or of
// its tree's (J5.3).
Expected<std::vector<int64_t>> Storage::gin_lookup(uint64_t ctr, const GinQuery& q)
{
    auto& m = *impl_;
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    const bool any = q.mode == GinQuery::Mode::any;
    const bool graph = q.mode == GinQuery::Mode::graph && q.graph;
    const bool tree = q.mode == GinQuery::Mode::tree || graph;
    const bool at_least = q.mode == GinQuery::Mode::at_least;
    std::vector<std::pair<int64_t, uint32_t>> counted;   // at_least's: RID, its entries
    std::vector<std::vector<int64_t>> per_entry;
    std::vector<int64_t> r;
    for (size_t i = 0; i < q.entries.size(); i++) {
        const Value key = Value::of_text(TypeId::bytea, q.entries[i]);
        std::vector<int64_t> ids;
        if (i < q.prefix.size() && q.prefix[i]) {
            // FTS4: a prefix's entries, [p, p's successor): their rows, sorted, distinct.
            std::string next = q.entries[i];
            while (!next.empty() && uint8_t(next.back()) == 0xFF) next.pop_back();
            if (!next.empty()) next.back() = char(uint8_t(next.back()) + 1);
            const Value hi = Value::of_text(TypeId::bytea, next);
            LOGOS_TRY(ids, m.range_ids(*ix, {}, &key, false, next.empty() ? nullptr : &hi, true));
            std::ranges::sort(ids);
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        }
        else {
            LOGOS_TRY(ids, m.ids(*ix, std::span<const Value>(&key, 1)));
        }
        if (at_least) {
            // R2: the entries' sorted RIDs merged, each with its number of entries.
            std::vector<std::pair<int64_t, uint32_t>> merged;
            merged.reserve(counted.size() + ids.size());
            size_t a = 0, b = 0;
            while (a < counted.size() || b < ids.size()) {
                if (b == ids.size() || (a < counted.size() && counted[a].first < ids[b])) merged.push_back(counted[a++]);
                else if (a == counted.size() || ids[b] < counted[a].first) merged.emplace_back(ids[b++], 1u);
                else {
                    merged.emplace_back(ids[b++], counted[a++].second + 1);
                }
            }
            counted = std::move(merged);
            continue;
        }
        if (tree) {
            per_entry.push_back(std::move(ids));
            continue;
        }
        if (i == 0) {
            r = std::move(ids);
            continue;
        }
        std::vector<int64_t> x;
        if (any) std::ranges::set_union(r, ids, std::back_inserter(x));
        else std::ranges::set_intersection(r, ids, std::back_inserter(x));
        r = std::move(x);
        if (!any && r.empty()) break;
    }
    if (at_least) {
        // The rows of min_count entries or more.
        for (const auto& [id, n]: counted) {
            if (n >= q.min_count) r.push_back(id);
        }
        return r;
    }
    if (!tree) return r;
    if (graph) {
        // R2b: GIN's default search mode, trgm_gin.c's consistent: a row of an
        // entry at least, kept when the graph matches its entries. As GIN's
        // triConsistent: a color trigram every path needs (no match with its
        // entries absent, all others present) restricts the candidates to its
        // entries' rows; their intersection is the candidates then.
        const GinGraph& g = *q.graph;
        GinGraph::Scratch w;
        std::vector<uint8_t> has(per_entry.size());
        auto rows_of = [&](size_t from, size_t to) {   // entries [from, to): their rows' union
            std::vector<int64_t> u;
            for (size_t i = from; i < to && i < per_entry.size(); i++) {
                std::vector<int64_t> m2;
                m2.reserve(u.size() + per_entry[i].size());
                std::ranges::set_union(u, per_entry[i], std::back_inserter(m2));
                u = std::move(m2);
            }
            return u;
        };
        std::optional<std::vector<int64_t>> cands;
        size_t j = 0;
        for (size_t c = 0; c < g.groups.size(); j += size_t(g.groups[c]), c++) {
            const size_t end = std::min(j + size_t(g.groups[c]), has.size());
            std::fill(has.begin(), has.end(), uint8_t(1));
            std::fill(has.begin() + ptrdiff_t(std::min(j, has.size())), has.begin() + ptrdiff_t(end), uint8_t(0));
            if (g.matches(has, w)) continue;
            auto u = rows_of(j, end);
            if (cands) {
                std::vector<int64_t> x;
                std::ranges::set_intersection(*cands, u, std::back_inserter(x));
                cands = std::move(x);
            }
            else {
                cands = std::move(u);
            }
            if (cands->empty()) return r;
        }
        if (!cands) cands = rows_of(0, per_entry.size());
        std::vector<size_t> at(per_entry.size());
        for (int64_t rid: *cands) {
            for (size_t i = 0; i < per_entry.size(); i++) {
                const auto& e = per_entry[i];
                at[i] = size_t(std::lower_bound(e.begin() + ptrdiff_t(at[i]), e.end(), rid) - e.begin());
                has[i] = at[i] < e.size() && e[at[i]] == rid;
            }
            if (g.matches(has, w)) r.push_back(rid);
        }
        return r;
    }
    // The nodes' arguments come before them: one pass, the root last.
    std::vector<std::vector<int64_t>> rows(q.nodes.size());
    for (size_t n = 0; n < q.nodes.size(); n++) {
        const auto& node = q.nodes[n];
        if (node.kind == GinQuery::Node::Kind::entry) {
            rows[n] = per_entry[node.entry];
            continue;
        }
        const bool is_and = node.kind == GinQuery::Node::Kind::and_;
        rows[n] = rows[node.args[0]];
        for (size_t a = 1; a < node.args.size(); a++) {
            std::vector<int64_t> x;
            const auto& y = rows[node.args[a]];
            if (is_and) std::ranges::set_intersection(rows[n], y, std::back_inserter(x));
            else std::ranges::set_union(rows[n], y, std::back_inserter(x));
            rows[n] = std::move(x);
        }
    }
    return std::move(rows.back());
}


std::vector<const Index*> Storage::derived_unique_indexes(const Table& t)
{
    std::vector<const Index*> r;
    for (const auto& e: impl_->index_cols(t)) {
        if (e.ix && e.ix->unique) r.push_back(e.ix);
    }
    return r;
}

Expected<std::vector<int64_t>> Storage::lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                               const Value* hi, bool hi_strict)
{
    auto& m = *impl_;
    if (const Table* t = m.clustered_by(ctr)) {
        return m.clustered_range(*t, eq, lo, lo_strict, hi, hi_strict);
    }
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.range_ids(*ix, eq, lo, lo_strict, hi, hi_strict);
}

Expected<void> Storage::index_page(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict, const Value* hi, bool hi_strict,
                                   bool backward, size_t n, std::string& at, std::vector<int64_t>& ids)
{
    auto& m = *impl_;
    ids.clear();
    if (const Table* t = m.clustered_by(ctr)) {
        return m.clustered_page(*t, eq, lo, lo_strict, hi, hi_strict, backward, n, at, ids);
    }
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.index_page(*ix, eq, lo, lo_strict, hi, hi_strict, backward, n, at, ids);
}

Expected<std::vector<int64_t>> Storage::lookup(uint64_t ctr, std::span<const Value> key)
{
    auto& m = *impl_;
    if (const Table* t = m.clustered_by(ctr)) {
        if (key.size() != 1) return std::vector<int64_t>{};
        return m.clustered_range(*t, {}, &key[0], false, &key[0], false);
    }
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.ids(*ix, key);
}

Expected<std::vector<int64_t>> Storage::lookup_nulls_equal(uint64_t ctr, std::span<const Value> key)
{
    auto& m = *impl_;
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.ids(*ix, key, true);
}

Expected<void> Storage::remove(const Table& t, int64_t rowid, const Row& old)
{
    if (t.part_spec) [[unlikely]] {
        LOGOS_TRY(auto leaf, part_leaf(t, rowid));
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        Row scratch;   // E4: `old` as the leaf's
        return remove(*leaf, part_local(rowid), rel_row(*tree, t.oid, leaf->oid, old, scratch));
    }
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    ViewKeeper* const views = m.keeper_for(t, catalog_->version);
    if (views) [[unlikely]] { LOGOS_TRY_VOID(views->before(*this, t)); }
    std::optional<size_t> logged;
    if (m.logging(t)) logged = m.log('d', t, rowid, 0, &old, nullptr);
    auto done = [&]() -> Expected<void> {
        if (logged) m.undo[*logged].done = true;
        return views ? views->changed(*this, t, &old, rowid, nullptr, 0) : Expected<void>{};
    };
    Row vals;
    TextPool pool;
    for (const auto& e: m.index_cols(t)) {
        LOGOS_TRY(bool in, m.key_vals(t, e, old, vals, pool));
        if (in) { LOGOS_TRY_VOID(m.index_remove(e, vals, rowid)); }
    }
    for (const auto& g: m.gin_cols(t)) {
        LOGOS_TRY(auto v, m.gin_value(t, g, old, pool));
        LOGOS_TRY_VOID(m.gin_remove(g, v, rowid));
    }
    LOGOS_TRY(auto moved, m.moved_of(t, rowid));
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY(bool there, catch_as_error([&]{ return c->remove(rowid); }));
        if (there) t.size_hint--;
        if (there && m.telling(t)) [[unlikely]] { LOGOS_TRY_VOID(m.tell_gone(t, rowid, old)); }
        LOGOS_TRY_VOID(done());
        return m.drop_moved(t, moved);
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    LOGOS_TRY(const bool there, catch_as_error([&]{ return h->remove(uint64_t(rowid)); }));
    if (there && m.telling(t)) [[unlikely]] { LOGOS_TRY_VOID(m.tell_gone(t, rowid, old)); }
    LOGOS_TRY_VOID(done());
    return m.drop_moved(t, moved);
}

// ---- its transactions as commands (docs/replication-ddl-design.md, section 3)

Expected<void> Storage::Impl::tell_waiting()
{
    return rec->tell_waiting([&](uint64_t rid) -> Expected<std::vector<uint8_t>> {
        std::vector<uint8_t> r;
        LOGOS_TRY(const bool there, catch_as_error([&]{
            return objects->read(rid, [&](Span<const uint8_t> b) { r.assign(b.begin(), b.end()); });
        }));
        if (!there) return make_error(ErrorCode::CORRUPT_DATA, "no catalog object of RID {} to tell of", rid);
        if (rid != DatabaseOid) return r;
        LOGOS_TRY(auto o, decode(r));
        if (o.twophase.empty()) return r;
        o.twophase.clear();
        return encode(o);
    });
}

Expected<void> Storage::Impl::tell_gone(const Table& t, int64_t rid, const Row& was)
{
    LOGOS_TRY_VOID(tell_needed());
    rec->found(row_mark(t, rid, was));
    return rec->drop_row(t.oid, rid);
}

Expected<void> Storage::Impl::tell_row(const Table& t, std::optional<int64_t> old, const Row* was, int64_t rid, const Row& row)
{
    if (rows_told) return {};
    LOGOS_TRY_VOID(tell_needed());
    if (was) rec->found(row_mark(t, *old, *was));
    if (was && *old == rid) {
        auto& s = tell_scratch;
        s.changed.clear();
        for (size_t c = 0; c < t.cols.size(); c++) {
            if (!dense::same_cell(t.cols[c].type.id, (*was)[c], row[c])) s.changed.push_back(uint32_t(c));
        }
        s.types.clear();
        s.values.clear();
        for (const uint32_t c: rec->changes(t.oid, s.changed)) {
            s.types.push_back(t.cols[c].type);
            s.values.push_back(row[c]);
        }
        s.bytes.clear();
        if (!s.types.empty()) dense::encode(s.types, s.values, s.bytes);
        return rec->changed_row(rid, s.bytes);
    }
    if (row_moved) {
        std::vector<SqlType> types;
        for (const auto& c: t.cols) types.push_back(c.type);
        row_bytes.clear();
        dense::encode(types, row, row_bytes);
    }
    return rec->put_row(t.oid, old, rid, row_bytes);
}

Expected<void> Storage::Impl::tell_anew(const Table& old, const Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at,
                                        const std::function<void (size_t, Row&)>& was, std::span<const int64_t> rids)
{
    LOGOS_TRY_VOID(tell_needed());
    // A column whose values are all as they were comes from the old one, whatever the statement was.
    const size_t cols = t.cols.size();
    std::vector<int> from(cols, -1);
    for (size_t c = 0; c < cols; c++) {
        const int o = old.find(t.cols[c].name);
        if (o >= 0 && dense::same_form(old.cols[size_t(o)].type.id, t.cols[c].type.id)) from[c] = o;
    }
    Row before(old.cols.size()), row(cols);
    std::vector<uint64_t> marks(cols, 0);
    uint64_t mark = 0;
    for (size_t i = 0; i < n; i++) {
        if (i % 4096 == 4095) { LOGOS_TRY_VOID(self->poll()); }
        was(i, before);
        row_at(i, row);
        mark = mark_after(mark, uint64_t(rids[i]));
        for (size_t c = 0; c < cols; c++) {
            if (from[c] < 0) continue;
            const TypeId type = t.cols[c].type.id;
            if (dense::same_cell(type, before[size_t(from[c])], row[c])) marks[c] = dense::mark(marks[c], type, row[c]);
            else from[c] = -1;
        }
    }
    std::vector<size_t> given;
    for (size_t c = 0; c < cols; c++) {
        if (from[c] < 0) given.push_back(c);
        else mark = mark_after(mark, marks[c]);
    }
    rec->found(mark);
    LOGOS_TRY_VOID(rec->rows_anew(t.oid, n, from));
    if (given.empty()) return {};

    constexpr size_t Most = 1024;
    std::vector<Row> rows;
    std::vector<uint8_t> body, one;
    std::vector<SqlType> types;
    Row values;
    for (size_t i = 0; i < n; i += rows.size()) {
        LOGOS_TRY_VOID(self->poll());
        rows.clear();
        for (size_t size = 0; i + rows.size() < n && rows.size() < Most && size < Recorder::RowsBytes; ) {
            row_at(i + rows.size(), row);
            values.clear();
            for (const size_t c: given) values.push_back(row[c]);
            size += 8 + 8 * given.size();
            for (const auto& v: values) size += v.null ? 0 : v.s.size();
            rows.push_back(values);
        }
        std::vector<uint8_t> alike(given.size(), 1);
        for (size_t g = 0; g < given.size(); g++) {
            for (size_t k = 1; alike[g] && k < rows.size(); k++) alike[g] = dense::same_cell(t.cols[given[g]].type.id, rows[0][g], rows[k][g]);
        }
        body.clear();
        put_varint(body, rows.size());
        put_bytes(body, alike);
        const auto put = [&](const Row& r, uint8_t which) {
            types.clear();
            values.clear();
            for (size_t g = 0; g < given.size(); g++) {
                if (alike[g] != which) continue;
                types.push_back(t.cols[given[g]].type);
                values.push_back(r[g]);
            }
            if (types.empty()) return;
            one.clear();
            dense::encode(types, values, one);
            put_varint(body, one.size());
            put_bytes(body, one);
        };
        put(rows[0], 1);
        for (const auto& r: rows) put(r, 0);
        LOGOS_TRY_VOID(rec->values(body));
    }
    return {};
}

Expected<void> Storage::Impl::tell_end()
{
    if (!rec || rec->ended()) return {};
    LOGOS_TRY_VOID(tell_waiting());
    return rec->end();
}

std::vector<GinIndex> Storage::gin_indexes_of(const Table& t)
{
    return impl_->gin_cols(t);
}

}   // namespace memoria::sql

