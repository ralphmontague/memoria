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

// The table model (docs/sql-architecture-design.md, M1): rows' documents, keys, the catalog's records.

#include "internal.hpp"

namespace memoria::sql {

namespace storage_impl {

CtrID ctr_id(uint64_t n)
{
    UID256 id(n, 0x5157, 0x5157, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string fkparts_text(const ForeignKey& fk)
{
    std::string r;
    for (const auto& [rid, n]: fk.ref_parts) r += std::format("{}\x1f{}\x1e", rid, n);
    return r;
}

void apply_fkparts(ForeignKey& fk, std::string_view s)
{
    fk.ref_parts.clear();
    while (!s.empty()) {
        const size_t e = s.find('\x1e');
        const std::string_view item = s.substr(0, e);
        const size_t u = item.find('\x1f');
        if (u != std::string_view::npos) {
            uint64_t rid = 0;
            std::from_chars(item.data(), item.data() + u, rid);
            fk.ref_parts.emplace_back(rid, std::string(item.substr(u + 1)));
        }
        if (e == std::string_view::npos) break;
        s.remove_prefix(e + 1);
    }
}

ObjectComments comments_of_text(std::string_view s)
{
    ObjectComments r;
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (a != 1 || b == std::string_view::npos) continue;
        r[{rec[0], std::string(rec.substr(a + 1, b - a - 1))}] = std::string(rec.substr(b + 1));
    }
    return r;
}

// P1c2b: a table's keys' links as its catalog object keeps them (ObjDoc::keytree).
std::string keytree_text(const Table& t)
{
    std::string r;
    for (const auto& u: t.uniques) {
        if (u.index || (u.parent.empty() && !u.made_inh && !u.invalid)) continue;
        r += std::format("{}\x1f{}\x1f{}\x1e", u.name, u.parent, (u.made_inh ? 1 : 0) | (u.invalid ? 2 : 0));
    }
    for (const auto& c: t.cols) {
        if (c.nn_merged && c.not_null) r += std::format("{}\x1f\x1f4\x1e", c.nn_name);
    }
    return r;
}

void apply_keytree(Table& t, std::string_view s)
{
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (b == std::string_view::npos) continue;
        const std::string_view name = rec.substr(0, a);
        const int flags = b + 1 < rec.size() ? rec[b + 1] - '0' : 0;
        if (flags & 4) {   // a merged NOT NULL
            for (auto& c: t.cols) {
                if (c.not_null && c.nn_name == name) c.nn_merged = true;
            }
            continue;
        }
        for (auto& u: t.uniques) {
            if (u.index || u.name != name) continue;
            u.parent = std::string(rec.substr(a + 1, b - a - 1));
            u.made_inh = flags & 1;
            u.invalid = flags & 2;
        }
    }
}

// P1c2b: a table made again from its SQL keeps its keys' links (by name):
// those a caller set on `nt` stay.
void keep_keytree(Table& nt, const Table& old)
{
    if (nt.partition()) {
        for (auto& c: nt.cols) {
            if (c.nn_merged || !c.not_null) continue;
            const int o = old.find(c.name);
            if (o >= 0 && old.cols[size_t(o)].nn_merged && old.cols[size_t(o)].nn_name == c.nn_name) c.nn_merged = true;
        }
    }
    for (auto& u: nt.uniques) {
        if (u.index || !u.parent.empty() || u.made_inh || u.invalid) continue;
        for (const auto& x: old.uniques) {
            if (x.index || x.name != u.name) continue;
            if (nt.partition()) u.parent = x.parent;   // (DETACH: none)
            u.made_inh = x.made_inh;
            if (nt.part_spec) u.invalid = x.invalid;
        }
    }
}

std::string text_of_comments(const ObjectComments& c)
{
    std::string r;
    for (const auto& [k, v]: c) r += std::format("{}\x1f{}\x1f{}\x1e", k.first, k.second, v);
    return r;
}

// The system objects' OIDs: PostgreSQL's (its postgres database, pg_default,
// pg_catalog, public, information_schema).
uint32_t system_pg_oid(uint64_t rid)
{
    switch (rid) {
        case 1: return 5;
        case 2: return 1663;
        case 3: return 11;
        case 4: return 2200;
        case 5: return 13354;
        default: return 0;
    }
}

std::string name_key(uint64_t schema, char cls, std::string_view name) {
    return std::format("{}/{}/{}", schema, cls, name);
}
}   // namespace storage_impl

bool indexable(const Table& t, const std::vector<int>& cols)
{
    (void)t;
    return !cols.empty();
}
namespace storage_impl {

// The column a table is clustered by (T1, T-f): its primary key's when that
// is one column of an integer type; else -1 (a heap table). Keys of other
// types and of several columns keep a heap and an index: their RIDs would
// not be integers.
int cluster_column(const Table& t)
{
    // P1e: a partition's RIDs are tagged by its leaf (part_rid): never a key's.
    if (t.part_spec || t.partition()) return -1;
    if (t.uniques.empty() || !t.uniques[0].primary || t.uniques[0].cols.size() != 1) return -1;
    const int c = t.uniques[0].cols[0];
    return is_integer(t.cols[size_t(c)].type.id) ? c : -1;
}
}   // namespace storage_impl

namespace storage_impl {

// A role this transaction read, dropped on the cluster's head by another
// session's committed DROP ROLE (CL3's check and its writes).
Unexpected role_dropped(uint64_t rid)
{
    return sql_error_detail("40001", "could not serialize access due to concurrent update",
                            std::format("A role this transaction refers to (RID {}) was dropped by another session.", rid));
}

}   // namespace storage_impl

// The part of a storage its sessions share (P1 step 2c,
// docs/msqld-parallelism-design.md): the store and its file, the committed
// catalog, the relations attached, the numbers given across sessions. A
// session (Impl) has its transaction's snapshot, its working catalog, its
// search path, temporary schema and savepoints.
// A version of the catalog (docs/msqld-parallelism-design.md, P2): what a
// statement binds against. Published, it is not changed (its tables' row
// estimates aside: Table::size_hint).
// CL7: the predefined roles as a catalog has them before its own (pg_monitor
// a member of pg_read_all_settings, pg_read_all_stats, pg_stat_scan_tables;
// pg_auth_members' OIDs PostgreSQL's).
const std::map<std::string, RoleP, std::less<>>& predefined_roles_map()
{
    static const auto m = [] {
        std::map<std::string, RoleP, std::less<>> r;
        for (const auto& p: PredefinedRoles) {
            auto x = std::make_shared<Role>();
            x->name = p.name;
            x->oid = predef_rid(p.oid);
            const uint32_t member_oid = p.oid == 3374 ? 6311 : p.oid == 3375 ? 6312 : p.oid == 3377 ? 6313 : 0;
            if (member_oid) x->members.push_back(Role::Member{.member = PgMonitor, .grantor = 0, .pg_oid = member_oid});
            r.emplace(std::string(p.name), RoleP(std::move(x)));
        }
        return r;
    }();
    return m;
}

std::string_view ts_kind_name(char kind)
{
    switch (kind) {
        case 'p': return "tsparser";
        case 't': return "tstemplate";
        case 'd': return "tsdict";
        default: return "tsconfig";
    }
}

char ts_kind_of(std::string_view name)
{
    if (name == "tsparser") return 'p';
    if (name == "tstemplate") return 't';
    if (name == "tsdict") return 'd';
    if (name == "tsconfig") return 'c';
    return 0;
}
}   // namespace memoria::sql

