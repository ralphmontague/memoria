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
    return make_error(ErrorCode::CORRUPT_DATA, "{}: {}", Differs, what);
}

// What the object is a part of in the catalog: an index, a key, a trigger or a policy is in its table (or view), a
// sequence in the defaults of columns.
void part_of(const ObjDoc& o, std::set<uint64_t>& r)
{
    if (o.kind == "index" && !o.refs.empty()) r.insert(o.refs.back());
    if ((o.kind == "fkey" || o.kind == "trigger" || o.kind == "policy") && o.refs.size() > 1) r.insert(o.refs[1]);
    if (o.kind != "sequence") return;
    if (!o.owner.empty()) r.insert(o.owner[0]);
    for (size_t i = 0; i + 1 < o.defaults.size(); i += 2) r.insert(o.defaults[i]);
}

#ifndef NDEBUG
// A catalog as text: the two of a database that were read otherwise have the same.
std::string described(const Catalog& c)
{
    std::string r;
    const auto put = [&](const auto&... x) { ((r += std::format("{} ", x)), ...); };
    const auto name = [](std::string_view key) { return key; };
    const auto type = [&](const SqlType& t) { put(int(t.id), int(t.elem), t.coll, t.mod); };
    const auto expr = [&](const ExprH& e) {
        if (!e) return put("-");
        const auto t = l3::stored_text(*e);
        put(t ? *t : to_string(t.error()));
    };
    const auto numbers = [&](const auto& v) { for (const auto& x: v) put(int64_t(x)); put(";"); };
    const auto pairs = [&](const auto& v) { for (const auto& [a, b]: v) put(a, b); put(";"); };
    const auto triggers = [&](const std::vector<Trigger>& v) {
        for (const auto& t: v) {
            put("\n  trigger", t.name, t.oid, t.fn, int(t.builtin), t.timing, int(t.events), t.row, t.when, t.enabled, t.parent);
            numbers(t.update_cols);
            expr(t.when_expr);
            for (const auto& a: t.args) put(a);
        }
    };
    const auto table = [&](const Table& t) {
        put(t.name, t.schema, t.oid, t.ctr, t.large, t.cluster, t.natts, t.rls, t.rls_force, t.unlogged, t.populated, t.part_parent,
            bool(t.part_spec), bool(t.part_bound), bool(t.part_stmt), t.sql, t.mv_sql, t.mv_def_text);
        numbers(t.col_order);
        pairs(t.reloptions);
        for (const auto& x: t.cols) {
            put("\n  column", x.name, x.not_null, x.nn_name, x.nn_merged, x.own_nn, x.own_default, x.attnum, int(x.identity), x.domain,
                x.domain_default, x.domain_elem, int(x.gen_kind), x.gen_seq);
            type(x.type);
            expr(x.default_);
            expr(x.generated);
        }
        for (const auto& u: t.uniques) {
            put("\n  key", u.name, u.ctr, u.primary, u.index, u.parent, u.made_inh, u.invalid);
            numbers(u.cols);
            numbers(u.include);
        }
        for (const auto& k: t.checks) {
            put("\n  check", k.name, k.validated, k.local, k.inherited);
            expr(k.expr);
        }
        for (const auto& f: t.fkeys) {
            put("\n  fkey", f.name, f.oid, f.parent, f.match, f.on_delete, f.on_update, f.deferrable, f.deferred, f.validated, f.enforced, f.sql, f.parent_fk);
            numbers(f.cols);
            numbers(f.parent_cols);
            numbers(f.delete_set_cols);
            pairs(f.ref_parts);
        }
        triggers(t.triggers);
        for (const auto& p: t.policies) {
            put("\n  policy", p.name, p.oid, p.cmd, p.permissive, p.using_, p.check, p.def_text);
            numbers(p.roles);
            numbers(p.refs);
            expr(p.using_expr);
            expr(p.check_expr);
        }
    };
    for (const auto& [n, s]: c.schemas) put("\nschema", n, s);
    for (const auto& [k, t]: c.tables) {
        put("\ntable", name(k));
        table(*t);
    }
    for (const auto& [k, x]: c.indexes) {
        put("\nindex", name(k), x.name, x.schema, name(x.table), x.unique, x.sql, x.ctr, x.oid, x.gin, x.gist, x.opclass, x.nulls_not_distinct, x.parent, x.valid);
        numbers(x.cols);
        numbers(x.include);
        numbers(x.options);
        pairs(x.opclass_params);
        pairs(x.reloptions);
        for (const auto& o: x.opclasses) put(o);
        for (const auto& e: x.exprs) expr(e);
        expr(x.where);
    }
    for (const auto& [k, v]: c.views) {
        put("\nview", name(k), v.name, v.schema, v.sql, v.oid, v.def_text);
        for (const auto& x: v.cols) put(x);
        pairs(v.options);
        triggers(v.triggers);
    }
    for (const auto& [k, q]: c.sequences) {
        put("\nsequence", name(k), q->name, q->schema, q->oid, q->ctr, q->sql, q->owner, q->owner_col, q->identity);
        pairs(q->defaults);
    }
    for (const auto& [rid, f]: c.functions) {
        put("\nfunction", rid, f->name, f->schema, f->sql, f->body, f->def_text, f->ret_name, f->ret_rowtype, f->ret_domain);
        type(f->ret);
        for (const auto& a: f->args) {
            put("\n  argument", a.name, a.mode, a.type_name, a.def_sql, a.rowtype, a.domain);
            type(a.type);
            expr(a.def_expr);
        }
        for (const auto& [n, t]: f->cols) {
            put("\n  column", n);
            type(t);
        }
        numbers(f->refs);
    }
    for (const auto& [k, u]: c.types) put("\ntype", name(k), u->name, u->schema, u->oid, u->mod, u->shown, u->sql);
    for (const auto& [k, u]: c.collations) put("\ncollation", name(k), u->name, u->oid, u->sql);
    for (const auto& [rid, x]: std::map(c.owners.begin(), c.owners.end())) put("\nowner", rid, x);
    for (const auto& [rid, a]: std::map(c.acls.begin(), c.acls.end())) {
        put("\nacl", rid, bool(a->obj));
        const auto item = [&](const AclItem& i) { put(i.grantee, i.grantor, i.privs, i.grants); };
        if (a->obj) std::ranges::for_each(*a->obj, item);
        for (const auto& [n, items]: a->cols) {
            put("of", n);
            std::ranges::for_each(items, item);
        }
    }
    for (const auto& [rid, x]: std::map(c.comments.begin(), c.comments.end())) {
        put("\ncomments", rid);
        for (const auto& [k, t]: *x) put(int(k.first), k.second, t);
    }
    for (const auto& [rid, pg]: std::map(c.pg_of.begin(), c.pg_of.end())) put("\noid", rid, pg);
    for (const auto& [pg, rid]: std::map(c.rid_of.begin(), c.rid_of.end())) put("\nof oid", pg, rid);
    for (const auto& [k, pg]: c.key_oids) put("\nkey oid", std::get<0>(k), std::get<1>(k), std::get<2>(k), pg);
    for (const uint32_t pg: std::set(c.key_oid_set.begin(), c.key_oid_set.end())) put("\nkey's", pg);
    for (const auto& d: c.default_acls) put("\ndefault acl", d.role, d.schema, d.kind, d.pg_oid, d.items.size());
    for (const auto& [n, x]: c.roles) put("\nrole", n, x->oid);
    put("\n", c.written_next_pg, c.database_oid, c.superuser, c.ctype_utf8, c.ts_objects.size(), c.extensions.size(), c.servers.size(), c.user_mappings.size(), c.wrapper);
    return r;
}
#endif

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
    kept_.reset();
    mark_ = 0;
    to_check_ = false;
    stale_ = false;
    changed_.clear();
    beside_.clear();
    all_ = false;
    read_now_ = read_;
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
        if (kept_ || to_check_) return make_error(ErrorCode::CORRUPT_DATA, "a transaction of another server lacks some of its commands");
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
    read_ = read_now_;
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
        case Command::drop_rows: return drop_rows(in);
        case Command::change_rows: return change_rows(in);
        case Command::keep_rows: return keep_rows(in);
        case Command::rows_anew: return rows_anew(in);
        case Command::values: return values(in);
        case Command::check: {
            uint64_t mark = 0;
            const auto b = in.bytes(8);
            if (in.bad || !in.in.empty()) return damaged(c);
            for (size_t i = 0; i < 8; i++) mark |= uint64_t(b[i]) << 8 * i;
            if (mark != mark_) return differs("a row that the transaction changed or removed was another one here");
            to_check_ = false;
            return {};
        }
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
            if (rid == DatabaseOid && x.was && x.was->compared != x.is->compared) m_.compares = true;
            if (std::ranges::any_of(x.is->containers, temp_id)) return damaged(Command::objects);   // no store here has one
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
    for (const auto& x: changes) {
        changed_.insert(x.rid);
        if (x.was) part_of(*x.was, beside_);
        if (x.is) part_of(*x.is, beside_);
        // The types of functions' arguments, for one, are found by their names. An object that is new nobody has yet.
        static constexpr std::string_view known[] = {"database", "table", "index", "view", "sequence", "function", "trigger", "policy", "fkey"};
        static constexpr std::string_view made[] = {"schema", "type", "collation"};
        const auto& kind = x.is ? x.is->kind : x.was ? x.was->kind : std::string();
        if (!kind.empty() && !std::ranges::contains(known, kind) && (x.was || !std::ranges::contains(made, kind))) all_ = true;
    }
    stale_ = true;
    return {};
}

Expected<std::optional<std::map<uint64_t, ObjDoc>>> Follower::affected()
{
    std::map<uint64_t, ObjDoc> r;
    if (all_ || !read_now_) return std::nullopt;
    LOGOS_TRY(const uint64_t next, catch_as_error([&]{ return m_.objects->next_rid(); }));
    // More than some of them: all at once is less work.
    const size_t most = std::max<size_t>(64, m_.cat().pg_of.size() / 4);
    std::set<uint64_t> seen = changed_;
    seen.insert(beside_.begin(), beside_.end());
    std::vector<uint64_t> left(seen.begin(), seen.end());
    const auto add = [&](uint64_t rid) { if (seen.insert(rid).second) left.push_back(rid); };
    while (!left.empty()) {
        const uint64_t rid = left.back();
        left.pop_back();
        if (seen.size() > most) return std::nullopt;
        std::vector<uint8_t> doc;
        bool there = false;
        if (rid < next) {
            LOGOS_TRY(there, catch_as_error([&]{ return m_.objects->read(rid, [&](Span<const uint8_t> b) { doc.assign(b.begin(), b.end()); }); }));
        }
        if (rid == DatabaseOid) {   // everything is in it
            LOGOS_TRY(r[rid], Storage::Impl::decode(doc));
            continue;
        }
        const Value key = Value::of_int(TypeId::int8, int64_t(rid));
        LOGOS_TRY(const auto users, m_.ids(*m_.depends, std::span<const Value>(&key, 1)));
        for (const int64_t u: users) add(uint64_t(u));
        for (const auto& [k, q]: m_.cat().sequences) {   // a column's default nextval() has the sequence's name
            if (q->owner == rid || std::ranges::contains(q->defaults, rid, [](const auto& d) { return d.first; })) add(q->oid);
        }
        if (!there) {
            r[rid].kind.clear();
            continue;
        }
        LOGOS_TRY(auto o, Storage::Impl::decode(doc));
        std::set<uint64_t> of;
        part_of(o, of);
        for (const uint64_t x: of) add(x);
        r[rid] = std::move(o);
    }
    return r;
}

Expected<void> Follower::reload()
{
    last_ = nullptr;
    const auto without_gone = [&] {
        // An index that is about to be made again: its container is gone, its document comes
        // with the new one. Until then the table has rows but not this index.
        auto& c = m_.wcat();
        for (auto& [k, ix]: c.indexes) {
            if (gone_.contains(ix.ctr)) ix.ctr = 0;
        }
        for (auto& [k, t]: c.tables) {
            if (std::ranges::none_of(t->uniques, [&](const UniqueKey& u) { return gone_.contains(u.ctr); })) continue;
            for (auto& u: m_.wtable(k)->uniques) {
                if (gone_.contains(u.ctr)) u.ctr = 0;
            }
        }
    };
    LOGOS_TRY(auto some, affected());
    if (some) {
        m_.forget(*some);
        std::erase_if(*some, [](const auto& x) { return x.second.kind.empty(); });
        LOGOS_TRY_VOID(m_.load(&*some));
        without_gone();
#ifndef NDEBUG
        // RD-f: as when all of it is read.
        const auto is = std::exchange(m_.draft_, std::make_shared<Catalog>());
        LOGOS_TRY_VOID(m_.load());
        without_gone();
        const auto a = described(*is), b = described(m_.cat());
        if (a != b) {
            const auto [x, y] = std::ranges::mismatch(a, b);
            const auto at = size_t(x - a.begin()), from = at > 300 ? at - 300 : 0;
            // An error, not the end of the process: a damaged document may do it.
            return make_error(ErrorCode::CORRUPT_DATA, "the catalog read in part is another one:\n{}\n--- all of it:\n{}", a.substr(from, 600), b.substr(from, 600));
        }
        m_.draft_ = is;
#endif
    }
    else {
        m_.draft_ = std::make_shared<Catalog>();   // load() adds to what is there
        m_.catalog_touched = true;
        LOGOS_TRY_VOID(m_.load());
        without_gone();
        read_now_ = true;
    }
    changed_.clear();
    beside_.clear();
    all_ = false;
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
        found(m_.row_mark(*t, old, before));
    }
    else if (t->cluster < 0) {
        LOGOS_TRY_VOID(next_is(*t, rid));
    }
    LOGOS_TRY(const int64_t now, s_.put_row(*t, replaces ? std::optional(old) : std::nullopt, row, replaces ? &before : nullptr));
    if (now != rid) return differs(std::format("a row of table \"{}\" got the RID {}, not {}", t->name, now, rid));
    return {};
}

Expected<void> Follower::drop_rows(CommandReader& in)
{
    const uint64_t of = in.varint();
    if (in.bad || in.in.empty()) return damaged(Command::drop_rows);
    LOGOS_TRY(auto t, table(of));
    int64_t rid = 0;
    uint64_t n = 0;
    for (; !in.in.empty(); n++) {
        rid = int64_t(uint64_t(rid) + uint64_t(in.signed_()) + 1);
        if (in.bad) return damaged(Command::drop_rows);
        TextPool pool;
        LOGOS_TRY(const Row old, stored_row(*t, rid, pool));
        found(m_.row_mark(*t, rid, old));
        LOGOS_TRY_VOID(s_.remove(*t, rid, old));
    }
    trace_ += std::format(" {} of {}", n, of);
    return {};
}

Expected<void> Follower::change_rows(CommandReader& in)
{
    const uint64_t of = in.varint();
    const uint64_t k = in.varint();
    if (in.bad || k > in.in.size()) return damaged(Command::change_rows);
    LOGOS_TRY(auto t, table(of));
    std::vector<size_t> cols;
    std::vector<SqlType> types;
    for (uint64_t i = 0; i < k; i++) {
        const uint64_t c = in.varint();
        if (in.bad || c >= t->cols.size() || int64_t(c) == t->cluster || (i && c <= cols.back())) return damaged(Command::change_rows);
        cols.push_back(size_t(c));
        types.push_back(t->cols[size_t(c)].type);
    }
    if (in.in.empty()) return damaged(Command::change_rows);
    int64_t rid = 0;
    uint64_t n = 0;
    Row now, values(cols.size());
    for (; !in.in.empty(); n++) {
        rid = int64_t(uint64_t(rid) + uint64_t(in.signed_()) + 1);
        const auto bytes = in.bytes(in.varint());
        if (in.bad || bytes.empty() != cols.empty()) return damaged(Command::change_rows);
        if (!cols.empty()) { LOGOS_TRY_VOID(dense::decode(types, bytes, values)); }
        TextPool pool;
        LOGOS_TRY(const Row old, stored_row(*t, rid, pool));
        found(m_.row_mark(*t, rid, old));
        now = old;
        for (size_t i = 0; i < cols.size(); i++) now[cols[i]] = values[i];
        LOGOS_TRY_VOID(s_.put_row(*t, rid, now, &old));
    }
    trace_ += std::format(" {} of {}, columns", n, of);
    for (const size_t c: cols) trace_ += std::format(" {}", c + 1);
    return {};
}

Expected<void> Follower::keep_rows(CommandReader& in)
{
    const uint64_t of = in.varint();
    if (in.bad || !in.in.empty() || kept_) return damaged(Command::keep_rows);
    trace_ += std::format(" of {}", of);
    LOGOS_TRY(auto t, table(of));
    LOGOS_TRY(auto all, s_.read(*t));
    kept_.emplace();
    kept_->table = of;
    kept_->heap = t->cluster < 0;
    kept_->rows = std::move(all.first);
    kept_->rids = std::move(all.second);
    for (const auto& c: t->cols) kept_->types.push_back(c.type);
    return {};
}

Expected<void> Follower::rows_anew(CommandReader& in)
{
    const uint64_t of = in.varint();
    const uint64_t n = in.varint();
    const uint64_t cols = in.varint();
    if (in.bad || cols > in.in.size() || !kept_ || kept_->table != of || !kept_->from.empty() || !n) return damaged(Command::rows_anew);
    trace_ += std::format(" {} of {} from", n, of);
    auto& k = *kept_;
    LOGOS_TRY(auto t, table(of));
    if (k.rows.size() != n) return differs(std::format("table \"{}\" has {} rows, not {}", t->name, k.rows.size(), n));
    if (t->cols.size() != cols) return damaged(Command::rows_anew);
    bool whole = true;
    for (size_t c = 0; c < cols; c++) {
        const uint64_t from = in.varint();
        if (in.bad || from > k.types.size() || (from && !dense::same_form(k.types[size_t(from - 1)].id, t->cols[c].type.id))) {
            return damaged(Command::rows_anew);
        }
        k.from.push_back(int(from) - 1);
        whole &= from != 0;
        trace_ += std::format(" {}", from);
    }
    if (!in.in.empty()) return damaged(Command::rows_anew);
    k.marks.assign(cols, 0);
    return whole ? write_anew(size_t(n), {}) : Expected<void>{};
}

Expected<void> Follower::values(CommandReader& in)
{
    const uint64_t n = in.varint();
    if (in.bad || !kept_ || !n || n > kept_->rows.size() - kept_->at || kept_->from.empty()) return damaged(Command::values);
    trace_ += std::format(" {}", n);
    auto& k = *kept_;
    LOGOS_TRY(auto t, table(k.table));
    // Of each column its place among the values of its kind; the two kinds: one a row, one for all.
    struct Place {
        uint8_t alike;
        size_t at;
    };
    std::vector<Place> places(k.from.size());
    std::vector<SqlType> types[2];
    for (size_t c = 0; c < k.from.size(); c++) {
        if (k.from[c] >= 0) continue;
        const auto b = in.bytes(1);
        if (in.bad || b[0] > 1) return damaged(Command::values);
        places[c] = {b[0], types[b[0]].size()};
        types[b[0]].push_back(t->cols[c].type);
    }
    const auto read = [&](size_t which, Row& row) -> Expected<void> {
        row.resize(types[which].size());
        if (row.empty()) return {};
        const auto bytes = in.bytes(in.varint());
        if (in.bad) return damaged(Command::values);
        return dense::decode(types[which], bytes, row);
    };
    Row alike;
    LOGOS_TRY_VOID(read(1, alike));
    std::vector<Row> rows(types[0].empty() ? 0 : size_t(std::min<uint64_t>(n, in.in.size())));
    if (!types[0].empty() && rows.size() != n) return damaged(Command::values);
    for (auto& r: rows) { LOGOS_TRY_VOID(read(0, r)); }
    if (!in.in.empty()) return damaged(Command::values);
    return write_anew(size_t(n), [&](size_t i, size_t c) { return places[c].alike ? alike[places[c].at] : rows[i][places[c].at]; });
}

Expected<void> Follower::write_anew(size_t n, const std::function<Value (size_t i, size_t c)>& value_of)
{
    auto& k = *kept_;
    LOGOS_TRY(auto t, table(k.table));
    const size_t cols = k.from.size();
    Row was(k.types.size());
    const auto row_at = [&](size_t i, Row& row) {
        k.rows.decode(k.at + i, was);
        for (size_t c = 0; c < cols; c++) {
            if (k.from[c] < 0) row[c] = value_of(i, c);
            else {
                row[c] = was[size_t(k.from[c])];
                row[c].type = t->cols[c].type.id;
            }
        }
    };
    for (size_t i = 0; i < n; i++) {
        k.rows.decode(k.at + i, was);
        k.mark = mark_after(k.mark, uint64_t(k.rids[k.at + i]));
        for (size_t c = 0; c < cols; c++) {
            if (k.from[c] >= 0) k.marks[c] = dense::mark(k.marks[c], t->cols[c].type.id, was[size_t(k.from[c])]);
        }
    }
    // A heap's rows stay at their RIDs, as Storage::rebuild has them.
    if (k.heap && t->cluster < 0) {
        for (size_t i = 0, j; i < n; i = j) {
            const auto rid = [&](size_t x) { return k.rids[k.at + x]; };
            for (j = i + 1; j < n && rid(j) == rid(j - 1) + 1;) j++;
            LOGOS_TRY_VOID(next_is(*t, rid(i)));
            LOGOS_TRY_VOID(s_.append(*t, j - i, [&](size_t x, Row& row) { row_at(i + x, row); }));
        }
    }
    else { LOGOS_TRY_VOID(s_.append(*t, n, row_at)); }
    k.at += n;
    if (k.at < k.rows.size()) return {};
    for (size_t c = 0; c < cols; c++) {
        if (k.from[c] >= 0) k.mark = mark_after(k.mark, k.marks[c]);
    }
    found(k.mark);
    kept_.reset();
    return {};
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

// The same, without what is each server's own: the mark of two phases.
Expected<uint64_t> each_common_entry(Storage::Impl& m, uint64_t n, Kind kind, const std::function<bool (int64_t, std::string_view)>& fn)
{
    if (n != ObjectsCtr) return each_entry(m, n, kind, fn);
    return each_entry(m, n, kind, [&](int64_t k, std::string_view v) {
        if (k != int64_t(DatabaseOid)) return fn(k, v);
        auto o = Storage::Impl::decode({reinterpret_cast<const uint8_t*>(v.data()), v.size()});
        if (!o || o->twophase.empty()) return fn(k, v);
        o->twophase.clear();
        auto e = Storage::Impl::encode(*o);
        return e ? fn(k, {reinterpret_cast<const char*>(e->data()), e->size()}) : fn(k, v);
    });
}

void add_entry(uint64_t& sum, int64_t k, std::string_view v) noexcept { sum = mark_after(sum, std::hash<std::string_view>{}(v) ^ uint64_t(k) * 0x9E3779B97F4A7C15ull); }

}   // namespace

uint64_t Storage::Sums::total() const noexcept
{
    uint64_t h = all.size();
    for (const auto& [n, x]: all) h = mark_after(mark_after(mark_after(h, n), x.sum), x.entries);
    return h;
}

Expected<std::optional<Storage::Sums>> Storage::sums(const std::function<bool ()>& pause)
{
    auto& m = *impl_;
    auto& c = *m.copied();
    if (!c.compares) return std::nullopt;
    if (m.open()) return make_error(ErrorCode::INVALID_ARGUMENT, "the sums of a database are made by a session that has nothing open");
    Sums r;
    r.place = c.compares->place();
    LOGOS_TRY_VOID(m.take_kept_view(std::exchange(c.compares, nullptr)));
    struct Reading {
        Storage::Impl& m;
        ~Reading() { m.drop_branch(); }
    } reading{m};
    LOGOS_TRY(const auto of, containers_of(m));
    LOGOS_TRY(const auto d, m.object(DatabaseOid));
    r.at = d.compared;
    bool on = true;
    size_t since = 0;
    for (const auto& [n, kind]: of) {
        Sums::One& one = r.all[n];
        LOGOS_TRY(one.entries, each_common_entry(m, n, kind, [&](int64_t k, std::string_view v) {
            add_entry(one.sum, k, v);
            r.bytes += v.size();
            since += v.size() + 256;
            if (since >= 16384) {
                since = 0;
                on = pause();
            }
            return on;
        }));
        if (!on) return std::nullopt;
    }
    return r;
}

Expected<std::string> Storage::container_of(uint64_t container)
{
    auto& m = *impl_;
    if (container == ObjectsCtr || container == NamesCtr || container == DependsCtr) return "the catalog";
    Follower::Reading reading(m);
    LOGOS_TRY_VOID(reading.begins());
    std::string r;
    LOGOS_TRY_VOID(each_entry(m, ObjectsCtr, Kind::rows, [&](int64_t, std::string_view v) {
        const auto o = Impl::decode({reinterpret_cast<const uint8_t*>(v.data()), v.size()});
        if (!o || !std::ranges::contains(o->containers, container)) return true;
        r = std::format("the {} \"{}\"", o->kind, o->name);
        return false;
    }));
    return r.empty() ? std::format("container {}", container) : r;
}

Expected<std::string> Follower::difference(Storage& a, Storage& b, uint64_t* entries)
{
    // A session outside of a transaction reads the last commit.
    Reading ra(*a.impl_), rb(*b.impl_);
    for (auto* r: {&ra, &rb}) { LOGOS_TRY_VOID(r->begins()); }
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
        auto shown = [&](Storage& s, const std::function<bool (int64_t, std::string_view)>& fn) { return each_common_entry(*s.impl_, n, kind, fn); };
        uint64_t sums[2]{}, counts[2]{};
        for (int i = 0; i < 2; i++) {
            LOGOS_TRY(counts[i], shown(i ? b : a, [&](int64_t k, std::string_view v) {
                add_entry(sums[i], k, v);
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
