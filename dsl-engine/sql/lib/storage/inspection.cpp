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

// The table model (docs/sql-architecture-design.md, M1): inspection (T-i).

#include "internal.hpp"

namespace memoria::sql {

// ---- inspection (T-i)

std::string Inspection::ctr_text(uint64_t n)
{
    return ctr_id(n).to_u8().to_std_string();
}

Expected<std::optional<Inspection>> Inspection::open(SnpSharedPtr<IMemorySnapshot<CoreApiProfile>> snp)
{
    std::shared_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Storage::Impl>(Storage::Shared::make()); s->impl_->self = &*s;
    auto& m = *s->impl_;
    // The catalog's handles are the writer's types; on a committed snapshot
    // they only read (a mutation is refused: the snapshot is not active).
    m.snp = memoria_dynamic_pointer_cast<IMemoryWritableSnapshot<CoreApiProfile>>(std::move(snp));
    if (!m.snp) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Inspection: not a memory store's snapshot");
    }
    LOGOS_TRY_VOID(catch_as_error([&]{ m.find_catalog(); }));
    if (!m.objects || !m.names || !m.depends) {
        return std::optional<Inspection>{};
    }
    LOGOS_TRY_VOID(m.load());

    Inspection in;
    in.st_ = s;
    auto schema_of = [&](uint64_t oid) { return s->catalog().schema_name(oid); };
    auto c = s->catalog().contents();
    for (const auto& t: c.tables) {
        Relation r{.oid = t->oid, .schema = schema_of(t->schema), .name = t->name, .kind = "table", .sql = t->sql};
        for (const auto& col: t->cols) r.cols.push_back(Column{col.name, type_name(col.type), col.not_null});
        LOGOS_TRY(auto o, m.object(t->oid));
        r.containers = o.containers;
        r.clustered = t->cluster >= 0;
        in.rels_.push_back(std::move(r));
    }
    for (const auto* v: c.views) {
        in.rels_.push_back(Relation{.oid = v->oid, .schema = schema_of(v->schema), .name = v->name, .kind = "view", .sql = v->sql});
    }
    for (const auto* ix: c.indexes) {
        Relation r{.oid = ix->oid, .schema = schema_of(ix->schema), .name = ix->name, .kind = "index", .sql = ix->sql};
        if (auto t = m.cat().tables.find(ix->table); t != m.cat().tables.end()) {
            r.table = schema_of(t->second->schema) + "." + t->second->name;
        }
        if (ix->ctr) r.containers = {ix->ctr};
        in.rels_.push_back(std::move(r));
    }
    std::ranges::sort(in.rels_, {}, &Relation::oid);
    return std::optional<Inspection>(std::move(in));
}
namespace storage_impl {

void json_string(std::string_view v, std::string& out)
{
    out += '"';
    for (char ch: v) {
        const auto c = uint8_t(ch);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += std::format("\\u{:04x}", c);
                else out += ch;
        }
    }
    out += '"';
}
}   // namespace storage_impl

Expected<void> Inspection::rows(uint64_t oid, const std::function<bool (int64_t rid, std::string_view json)>& fn,
                                uint64_t from) const
{
    const Table* t = nullptr;
    for (const auto& [k, tp]: st_->impl_->cat().tables) {
        if (tp->oid == oid) t = tp.get();
    }
    if (!t) {
        return make_error(ErrorCode::NOT_FOUND, "no table of OID {}", oid);
    }
    std::string json;
    return st_->stream(*t, [&](int64_t rid, RowRef row) -> Expected<bool> {
        json = "{";
        for (size_t i = 0; i < row.size(); i++) {
            if (i) json += ",";
            json_string(t->cols[i].name, json);
            json += ":";
            const Value& v = row[i];
            if (v.null) {
                json += "null";
                continue;
            }
            auto text = format(v);
            if (!text) {
                json += "null";
                continue;
            }
            const bool number = is_integer(v.type) || v.type == TypeId::numeric
                                || (is_float(v.type) && std::isfinite(v.f));
            if (number || v.type == TypeId::boolean) {
                json += v.type == TypeId::boolean ? (v.b ? "true" : "false") : *text;
            }
            else {
                json_string(*text, json);
            }
        }
        json += "}";
        return fn(rid, json);
    }, nullptr, from);
}

Expected<std::unique_ptr<SpillCtr>> Storage::create_spill()
{
    auto& m = *impl_;
    LOGOS_TRY(auto* s, m.results_store());
    const uint64_t n = s->next_ctr++;
    LOGOS_TRY(auto ctr, catch_as_error([&]{
        auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s->writer);
        return memoria::create(ws, SpillWords(), ctr_id(n));
    }));
    return std::unique_ptr<SpillCtr>(std::make_unique<SpillVector>(*s, n, std::move(ctr)));
}

uint64_t Storage::spills_alive() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->spills;
    for (const auto& [t, s]: impl_->retired) n += s->spills;
    return n;
}

Expected<std::unique_ptr<RowTable>> Storage::create_row_table()
{
    auto& m = *impl_;
    LOGOS_TRY(auto* sp, m.results_store());
    auto& s = *sp;
    const uint64_t n = s.next_ctr++;
    LOGOS_TRY(auto ctr, catch_as_error([&]{
        auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s.writer);
        return memoria::create(ws, Multimap<RowId, UTinyInt>(), ctr_id(n));
    }));
    return std::unique_ptr<RowTable>(std::make_unique<HeapTable>(s, n, std::move(ctr)));
}

void Storage::close_thread_results() noexcept
{
    auto& m = *impl_;
    m.prune_retired();
    auto it = m.results.find(std::this_thread::get_id());
    if (it == m.results.end() || it->second->alive || it->second->spills) return;
    m.results.erase(it);
}

uint64_t Storage::row_tables_alive() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->alive;
    for (const auto& [t, s]: impl_->retired) n += s->alive;
    return n;
}

void Storage::adopt_writers() noexcept
{
    auto& m = *impl_;
    // The branch's writer held by this session: its fiber now this one (a
    // session of the same fiber waiting for it is a deadlock, 40P01).
    if (m.holds_writer && m.sh->fiber_waits) {
        std::lock_guard lk(m.sh->fiber_mutex);
        if (auto it = m.sh->writers.find(m.the_branch); it != m.sh->writers.end() && it->second.owner == &m) {
            it->second.fiber = fibers::this_fiber::get_id();
        }
    }
    auto r = catch_as_error([&]{
        if (m.owriter && m.owriter->is_active()) store::internal::adopt(m.owriter);
        if (m.snp) store::internal::adopt(m.snp);
        if (auto* s = m.ts(); s && s->writer && s->writer->is_active()) store::internal::adopt(s->writer);
        if (auto it = m.results.find(std::this_thread::get_id()); it != m.results.end() && it->second->writer) {
            store::internal::adopt(it->second->writer);
        }
    });
    (void)r;
}

uint64_t Storage::spills_made() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->spills_made;
    for (const auto& [t, s]: impl_->retired) n += s->spills_made;
    return n;
}

const PredefinedRole* predefined_role(std::string_view name) noexcept
{
    if (!name.starts_with("pg_")) return nullptr;
    for (const auto& p: PredefinedRoles) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept
{
    for (const auto& p: PredefinedRoles) {
        if (p.oid == oid) return &p;
    }
    return nullptr;
}
}   // namespace memoria::sql

