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

// Applying another server's transactions (docs/replication-ddl-design.md, section 4).

#include "follower.hpp"

namespace memoria::sql {

namespace {

Unexpected damaged(Command c)
{
    return make_error(ErrorCode::CORRUPT_DATA, "a damaged command of another server: {}", command_name(c));
}

Unexpected differs(std::string what)
{
    return make_error(ErrorCode::CORRUPT_DATA, "the database differs from the one it follows: {}", what);
}

}   // namespace

Follower::Follower(Storage& s): s_(s), m_(*s.impl_)
{
    m_.applying = true;
    m_.sh->keeper.reset();      // the circuit of the incremental views would not be told of what comes: their rows come too
}

Expected<void> Follower::begin()
{
    if (active_) return {};
    if (broken_) return make_error(ErrorCode::INVALID_ARGUMENT, "a transaction could not be applied here before: this copy is to be made anew");
    // What the one before it left, committed or dropped.
    in_.clear();
    gone_.clear();
    last_ = nullptr;
    stale_ = false;
    trace_.clear();
    // No statement is bound here: the catalog may be another one than this session has, changed while the server led.
    LOGOS_TRY_VOID(m_.acquire_writer());
    auto newer = s_.refresh();
    if (!newer) {
        m_.release_writer();
        return std::unexpected(std::move(newer.error()));
    }
    LOGOS_TRY_VOID(m_.writer(&s_.catalog_->version));
    active_ = true;
    return {};
}

Expected<void> Follower::piece(std::span<const uint8_t> bytes, bool last)
{
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(begin());
        s_.adopt_writers();   // each piece may come on another fiber
        in_.insert(in_.end(), bytes.begin(), bytes.end());
        CommandReader in{in_};
        while (!in.in.empty()) {
            CommandReader c = in;
            const uint64_t size = c.varint();
            // A length whose end is not here yet, or a body.
            if (c.bad && in.in.size() < 10) break;
            if (c.bad || size == 0) return make_error(ErrorCode::CORRUPT_DATA, "a damaged command of another server: its size");
            if (size > c.in.size()) break;
            CommandReader body{c.bytes(size)};
            in = c;
            const auto what = Command(body.bytes(1)[0]);
            LOGOS_TRY_VOID(apply(what, body));
        }
        in_.erase(in_.begin(), in_.end() - ptrdiff_t(in.in.size()));
        if (!last) return {};
        if (!in_.empty()) return make_error(ErrorCode::CORRUPT_DATA, "a transaction of another server ends within a command");
        return stale_ ? reload() : Expected<void>{};
    }();
    if (!r) {
        drop();
        broken_ = true;
    }
    return r;
}

Expected<void> Follower::commit(SWMRPlace place)
{
    if (!active_) return {};
    m_.applied_place = place;
    active_ = false;
    s_.adopt_writers();
    auto r = s_.end_statement(true, true);
    broken_ = broken_ || !r;
#ifndef NDEBUG
    if (m_.sh->keeper) terminate("a follower computed incremental views");
#endif
    return r;
}

void Follower::drop() noexcept
{
    if (!active_) return;
    active_ = false;
    s_.adopt_writers();
    auto r = s_.end_statement(false, true);
    broken_ = broken_ || !r;
}

Expected<void> Follower::apply(Command c, CommandReader in)
{
    trace_ += std::format("{}{}", trace_.empty() ? "" : "; ", command_name(c));
    switch (c) {
        case Command::objects: return objects(in);
        case Command::make_container: {
            const uint64_t n = in.varint();
            const auto kind = ContainerKind(in.bytes(1).empty() ? 0 : in.in.data()[-1]);
            if (in.bad || !in.in.empty() || temp_id(n)) return damaged(c);
            trace_ += std::format(" {}", n);
            switch (kind) {
                case ContainerKind::heap: return m_.make_ctr<Heap>(n);
                case ContainerKind::clustered: return m_.make_ctr<Clustered>(n);
                case ContainerKind::index: return m_.make_ctr<IndexCtr>(n);
            }
            return damaged(c);
        }
        case Command::drop_container: {
            const uint64_t n = in.varint();
            if (in.bad || !in.in.empty() || temp_id(n) || n < FirstCtr) return damaged(c);
            trace_ += std::format(" {}", n);
            m_.heaps.erase(n);
            m_.clustereds.erase(n);
            m_.index_ctrs.erase(n);
            gone_.insert(n);
            return m_.drop_ctr(n);
        }
        case Command::put_row: return put_row(in);
        case Command::drop_row: return drop_row(in);
        case Command::append_rows: return append_rows(in);
        case Command::empty_table: {
            const uint64_t rid = in.varint();
            if (in.bad || !in.in.empty()) return damaged(c);
            trace_ += std::format(" of {}", rid);
            LOGOS_TRY(auto t, table(rid));
            return s_.truncate(*t);
        }
        case Command::fill_index: return fill_index(in);
        case Command::skip_rids: {
            const uint64_t n = in.varint();
            const int64_t next = in.signed_();
            if (in.bad || !in.in.empty() || next < 1) return damaged(c);
            trace_ += std::format(" of {} to {}", n, next);
            LOGOS_TRY(auto* h, m_.heap(n));
            return catch_as_error([&]{ h->advance_next_rid(uint64_t(next)); });
        }
        case Command::set_sequence: return set_sequence(in);
        case Command::put_value: {
            const uint64_t n = in.varint();
            if (in.bad) return damaged(c);
            trace_ += std::format(" {}", n);
            return s_.put_outbox(n, in.in);
        }
        case Command::drop_values: {
            const uint64_t to = in.varint();
            if (in.bad || !in.in.empty()) return damaged(c);
            trace_ += std::format(" to {}", to);
            return s_.forget_outbox(to);
        }
        case Command::index_keys: return index_keys(in);
    }
    return damaged(c);
}

// Objects come in the order of their RIDs, so a new one's is past all that are there. The
// RIDs of objects made and dropped again are skipped, as on the server that made them.
Expected<void> Follower::objects(CommandReader& in)
{
    struct Change {
        uint64_t rid;
        std::optional<ObjDoc> was, is;
    };
    std::vector<Change> changes;
    const uint64_t n = in.varint();
    auto& o = *m_.objects;
    LOGOS_TRY(uint64_t next, catch_as_error([&]{ return o.next_rid(); }));
    uint64_t before = 0;
    for (uint64_t i = 0; i < n; i++) {
        const uint64_t rid = in.varint();
        const uint64_t size = in.varint();
        const auto doc = in.bytes(size ? size - 1 : 0);
        if (in.bad || rid <= before || temp_id(rid)) return damaged(Command::objects);
        before = rid;
        trace_ += std::format(" {}{}", size ? "+" : "-", rid);
        Change x{rid, std::nullopt, std::nullopt};
        if (rid < next) {
            LOGOS_TRY(x.was, m_.object(rid));
        }
        if (size) {
            LOGOS_TRY(x.is, Storage::Impl::decode(doc));
        }
        const Span<const uint8_t> bytes(doc.data(), doc.size());
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (rid < next) {
                if (size) (void)o.update(rid, bytes);
                else (void)o.remove(rid);
                return;
            }
            o.advance_next_rid(size ? rid : rid + 1);
            if (size) (void)o.append(bytes);
        }));
        next = std::max(next, rid + 1);
        changes.push_back(std::move(x));
    }
    if (!in.in.empty()) return damaged(Command::objects);
    auto at = [](const std::optional<ObjDoc>& d) { return d ? &*d : nullptr; };
    for (const auto& x: changes) { LOGOS_TRY_VOID(m_.drop_name(x.rid, at(x.was), at(x.is))); }
    for (const auto& x: changes) { LOGOS_TRY_VOID(m_.put_name_and_refs(x.rid, at(x.was), at(x.is))); }
    stale_ = true;
    return {};
}

Expected<void> Follower::reload()
{
    last_ = nullptr;
    m_.draft_ = std::make_shared<Catalog>();   // load() adds to what is there
    m_.catalog_touched = true;
    LOGOS_TRY_VOID(m_.load());
    // An index that is about to be made again: its container is gone, its document comes
    // with the new one. Until then the table has rows but not this index.
    auto& c = m_.wcat();
    for (auto& [k, ix]: c.indexes) {
        if (gone_.contains(ix.ctr)) ix.ctr = 0;
    }
    for (auto& [k, t]: c.tables) {
        for (auto& u: t->uniques) {
            if (gone_.contains(u.ctr)) u.ctr = 0;
        }
    }
    s_.catalog_->version++;
    stale_ = false;
    return {};
}

Expected<std::shared_ptr<Table>> Follower::table(uint64_t rid)
{
    if (stale_) { LOGOS_TRY_VOID(reload()); }
    if (last_ && last_->oid == rid) return last_;
    for (const auto& [k, t]: m_.cat().tables) {
        if (t->oid == rid) return last_ = t;
    }
    return differs(std::format("it has no table of RID {}", rid));
}

Expected<void> Follower::decode_row(const Table& t, std::span<const uint8_t> bytes, int64_t rid, Row& row) const
{
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    row.resize(t.cols.size());
    LOGOS_TRY_VOID(dense::decode(types, bytes, row));
    if (t.cluster >= 0) row[size_t(t.cluster)] = Value::of_int(t.cols[size_t(t.cluster)].type.id, rid);
    return {};
}

Expected<Row> Follower::stored_row(const Table& t, int64_t rid, TextPool& pool)
{
    Row r;
    bool there = false;
    LOGOS_TRY_VOID(s_.fetch(t, std::span(&rid, 1), [&](int64_t, RowRef row) -> Expected<bool> {
        there = true;
        for (const auto& v: row) r.push_back(own(v, pool));
        return true;
    }));
    if (!there) return differs(std::format("table \"{}\" has no row {}", t.name, rid));
    return r;
}

Expected<void> Follower::next_is(const Table& t, int64_t rid)
{
    LOGOS_TRY(const int64_t next, m_.next_rid(t.ctr));
    if (rid == next) return {};
    if (rid < next) return differs(std::format("the next row of table \"{}\" is {}, not {}", t.name, next, rid));
    LOGOS_TRY(auto* h, m_.heap(t.ctr));
    LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(rid)); }));
    m_.rids_given(t.ctr, rid);
    return {};
}

Expected<void> Follower::put_row(CommandReader& in)
{
    const uint64_t of = in.varint();
    const bool replaces = in.varint() == 1;
    const int64_t old = replaces ? in.signed_() : 0;
    const int64_t rid = in.signed_();
    if (in.bad) return damaged(Command::put_row);
    trace_ += std::format(" {} of {}", rid, of);
    LOGOS_TRY(auto t, table(of));
    Row row;
    LOGOS_TRY_VOID(decode_row(*t, in.in, rid, row));
    TextPool pool;
    Row before;
    if (replaces) {
        LOGOS_TRY(before, stored_row(*t, old, pool));
    }
    else if (t->cluster < 0) {
        LOGOS_TRY_VOID(next_is(*t, rid));
    }
    LOGOS_TRY(const int64_t now, s_.put_row(*t, replaces ? std::optional(old) : std::nullopt, row, replaces ? &before : nullptr));
    if (now != rid) return differs(std::format("a row of table \"{}\" got the RID {}, not {}", t->name, now, rid));
    return {};
}

Expected<void> Follower::drop_row(CommandReader& in)
{
    const uint64_t of = in.varint();
    const int64_t rid = in.signed_();
    if (in.bad || !in.in.empty()) return damaged(Command::drop_row);
    trace_ += std::format(" {} of {}", rid, of);
    LOGOS_TRY(auto t, table(of));
    TextPool pool;
    LOGOS_TRY(const Row old, stored_row(*t, rid, pool));
    return s_.remove(*t, rid, old);
}

Expected<void> Follower::append_rows(CommandReader& in)
{
    const uint64_t of = in.varint();
    const uint64_t n = in.varint();
    if (in.bad || n > in.in.size()) return damaged(Command::append_rows);
    trace_ += std::format(" {} of {}", n, of);
    LOGOS_TRY(auto t, table(of));
    std::vector<std::pair<int64_t, std::span<const uint8_t>>> rows;
    rows.reserve(size_t(n));
    int64_t prev = 0;
    Row row;
    for (uint64_t i = 0; i < n; i++) {
        const int64_t step = in.signed_();
        prev = int64_t(uint64_t(prev) + uint64_t(step) + 1);
        const auto bytes = in.bytes(in.varint());
        if (in.bad) return damaged(Command::append_rows);
        if (t->cluster < 0 && i && step) return damaged(Command::append_rows);
        LOGOS_TRY_VOID(decode_row(*t, bytes, prev, row));   // the calls below can't fail then
        rows.emplace_back(prev, bytes);
    }
    if (!in.in.empty()) return damaged(Command::append_rows);
    if (rows.empty()) return {};
    if (t->cluster < 0) { LOGOS_TRY_VOID(next_is(*t, rows[0].first)); }
    return s_.append(*t, rows.size(), [&](size_t i, Row& r) { (void)decode_row(*t, rows[i].second, rows[i].first, r); });
}

Expected<void> Follower::fill_index(CommandReader& in)
{
    const uint64_t of = in.varint();
    const uint64_t n = in.varint();
    if (in.bad || !in.in.empty() || !n) return damaged(Command::fill_index);
    trace_ += std::format(" {} of {}", n, of);
    LOGOS_TRY(auto t, table(of));
    Index key;
    const Index* ix = nullptr;
    for (const auto& [k, x]: m_.cat().indexes) {
        if (x.ctr == n) ix = &x;
    }
    if (!ix) {
        // A key of the table, whose document is the table's.
        const auto u = std::ranges::find(t->uniques, n, &UniqueKey::ctr);
        if (u == t->uniques.end()) return differs(std::format("table \"{}\" has no index in the container {}", t->name, n));
        key.cols = u->cols;
        key.unique = true;
        key.ctr = n;
        ix = &key;
    }
    if (ix->derived()) return damaged(Command::fill_index);
    LOGOS_TRY(const auto rows, s_.read(*t));
    return m_.index_fill(*ix, *t, rows);
}

Expected<void> Follower::index_keys(CommandReader& in)
{
    const uint64_t n = in.varint();
    trace_ += std::format(" of {}", n);
    if (in.bad || in.in.empty() || temp_id(n)) return damaged(Command::index_keys);
    LOGOS_TRY(auto* ix, m_.index_ctr(n));
    while (!in.in.empty()) {
        const uint64_t size = in.varint();
        const auto b = in.bytes(size >> 1);
        if (in.bad || b.empty()) return damaged(Command::index_keys);
        const U8StringView key(reinterpret_cast<const char*>(b.data()), b.size());
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (size & 1) ix->upsert(key);
            else ix->remove(key);
        }));
    }
    return {};
}

Expected<void> Follower::set_sequence(CommandReader& in)
{
    const uint64_t n = in.varint();
    const int64_t last = in.signed_();
    const uint64_t called = in.varint();
    if (in.bad || !in.in.empty() || called > 1) return damaged(Command::set_sequence);
    trace_ += std::format(" {} to {}", n, last);
    LOGOS_TRY(auto* h, m_.heap(n));
    const auto row = Storage::Impl::seq_row(last, called == 1);
    const Span<const uint8_t> bytes(row.data(), row.size());
    return catch_as_error([&]{
        if (!h->update(Storage::Impl::SeqRid, bytes)) (void)h->append(bytes);
    });
}

// ---- RD1

namespace {

enum class Kind { rows, entries, keys };
using HeapApi = ICtrApi<Heap, P>;
using KeysApi = ICtrApi<IndexCtr, P>;

// Every entry of a container, in order: its key and its bytes.
Expected<uint64_t> each_entry(Storage::Impl& m, uint64_t n, Kind kind, const std::function<bool (int64_t, std::string_view)>& fn)
{
    uint64_t count = 0;
    auto text = [](std::span<const uint8_t> b) { return std::string_view(reinterpret_cast<const char*>(b.data()), b.size()); };
    if (n == NamesCtr) {
        LOGOS_TRY_VOID(catch_as_error([&]{
            std::string both;
            m.names->for_each([&](const auto& k, const auto& v) {
                both.assign(text(k.bytes()));
                both += '\0';
                both += text(v.bytes());
                count++;
                (void)fn(0, both);
            });
        }));
        return count;
    }
    if (kind == Kind::rows) {
        LOGOS_TRY(auto* h, n == ObjectsCtr ? Expected<HeapApi*>(m.objects.get()) : m.heap(n));
        LOGOS_TRY_VOID(catch_as_error([&]{
            h->scan(1, [&](uint64_t rid, Span<const uint8_t> b) {
                count++;
                return fn(int64_t(rid), text({b.data(), b.size()}));
            });
            (void)fn(int64_t(h->next_rid()), "the next RID");
        }));
        return count;
    }
    if (kind == Kind::keys) {
        LOGOS_TRY(auto* c, n == DependsCtr ? Expected<KeysApi*>(m.depends.get()) : m.index_ctr(n));
        LOGOS_TRY_VOID(catch_as_error([&]{
            for (auto cur = ctr::cursor(*c, 0); cur; cur.advance()) {
                count++;
                const auto k = cur.key();
                if (!fn(0, std::string_view(k.data(), k.size()))) return;
            }
        }));
        return count;
    }
    LOGOS_TRY(auto* c, m.clustered(n));
    std::vector<uint8_t> buf;
    LOGOS_TRY_VOID(catch_as_error([&]{
        for (auto cur = ctr::cursor(*c, 0); cur; cur.advance()) {
            count++;
            if (!fn(int64_t(cur.key()), text(Storage::Impl::run_bytes(cur, buf)))) return;
        }
    }));
    return count;
}

// The database's containers and what each is, but the views' circuit's.
Expected<std::map<uint64_t, Kind>> containers_of(Storage::Impl& m)
{
    std::map<uint64_t, Kind> r;
    LOGOS_TRY_VOID(catch_as_error([&]{
        auto snp = m.reader();
        const auto heap = snp->ctr_type_name_for(ctr_id(ObjectsCtr));
        const auto keys = snp->ctr_type_name_for(ctr_id(DependsCtr));
        for (const auto& id: snp->container_names()) {
            uint64_t n = id.atom(0);
            if (ctr_id(n) != id || n == ViewStateCtr) continue;
            const auto type = snp->ctr_type_name_for(id);
            r[n] = type == heap ? Kind::rows : type == keys ? Kind::keys : Kind::entries;
        }
    }));
    return r;
}

}   // namespace

Expected<std::string> Follower::difference(Storage& a, Storage& b, uint64_t* entries)
{
    // A session outside of a transaction reads the last commit.
    struct Reading {
        Storage::Impl& m;
        const bool opened;
        ~Reading() { if (opened) m.drop_branch(); }
    } ra{*a.impl_, !a.impl_->open()}, rb{*b.impl_, !b.impl_->open()};
    for (const auto* r: {&ra, &rb}) {
        if (r->opened) { LOGOS_TRY_VOID(r->m.open_view()); }
    }
    LOGOS_TRY(const auto ca, containers_of(*a.impl_));
    LOGOS_TRY(const auto cb, containers_of(*b.impl_));
    if (ca != cb) {
        std::string s = "containers";
        for (const auto* c: {&ca, &cb}) {
            s += c == &ca ? ": only the first has" : "; only the second has";
            for (const auto& [n, kind]: *c) {
                const auto& other = c == &ca ? cb : ca;
                if (const auto it = other.find(n); it == other.end() || it->second != kind) s += std::format(" {}", n);
            }
        }
        return s;
    }
    uint64_t total = 0;
    for (const auto& [n, kind]: ca) {
        // The first pass compares what the entries add up to, the second finds the one.
        Expected<void> bad{};
        const bool docs = n == ObjectsCtr;
        auto shown = [&](Storage& s, const std::function<bool (int64_t, std::string_view)>& fn) {
            return each_entry(*s.impl_, n, kind, [&](int64_t k, std::string_view v) {
                if (!docs || k != int64_t(DatabaseOid)) return fn(k, v);
                // The mark of two phases is each server's own.
                auto o = Storage::Impl::decode({reinterpret_cast<const uint8_t*>(v.data()), v.size()});
                if (!o || o->twophase.empty()) return fn(k, v);
                o->twophase.clear();
                auto e = Storage::Impl::encode(*o);
                return e ? fn(k, {reinterpret_cast<const char*>(e->data()), e->size()}) : fn(k, v);
            });
        };
        uint64_t sums[2]{}, counts[2]{};
        for (int i = 0; i < 2; i++) {
            LOGOS_TRY(counts[i], shown(i ? b : a, [&](int64_t k, std::string_view v) {
                sums[i] = sums[i] * 0x9E3779B97F4A7C15ull + (std::hash<std::string_view>{}(v) ^ uint64_t(k)) + 1;
                return true;
            }));
        }
        total += counts[0];
        if (sums[0] == sums[1] && counts[0] == counts[1]) continue;
        std::vector<std::pair<int64_t, std::string>> all;
        LOGOS_TRY_VOID(shown(a, [&](int64_t k, std::string_view v) { all.emplace_back(k, v); return true; }));
        size_t i = 0;
        std::string s;
        auto hex = [](std::string_view v) {
            std::string r;
            for (unsigned char ch: v.substr(0, 600)) r += ch >= 0x20 && ch < 0x7F ? std::string(1, char(ch)) : std::format("\\{:02x}", ch);
            return r;
        };
        LOGOS_TRY_VOID(shown(b, [&](int64_t k, std::string_view v) {
            if (!s.empty()) return false;
            if (i < all.size() && all[i].first == k && all[i].second == v) return i++, true;
            s = i < all.size() ? std::format("entry {}: {} \"{}\", and {} \"{}\"", i, all[i].first, hex(all[i].second), k, hex(v))
                               : std::format("entry {}: only the second has {} \"{}\"", i, k, hex(v));
            return false;
        }));
        if (s.empty()) s = std::format("entry {}: only the first has {} \"{}\"", i, all[i].first, hex(all[i].second));
        return std::format("container {}, {} and {} entries, {}", n, counts[0], counts[1], s);
    }
    if (entries) *entries = total;
    return std::string();
}

}   // namespace memoria::sql
