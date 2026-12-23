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

// A table's model (docs/sql-catalog-split-design.md, 2.1): its columns and keys, a relation's key, a table built from its DDL and changed by ALTER.

#include "catalog.hpp"

#include <charconv>
#include <format>

namespace memoria::sql {

int Table::find(std::string_view col) const noexcept
{
    for (size_t i = 0; i < cols.size(); i++) {
        if (cols[i].name == col) {
            return int(i);
        }
    }
    return -1;
}

std::string rel_key(uint64_t schema, std::string_view name)
{
    // "schema/name", not std::format's (about 600 instructions a call; a prepare makes a
    // dozen of them, the catalog's lookups).
    char buf[20];
    const auto end = std::to_chars(buf, buf + sizeof buf, schema).ptr;
    std::string r;
    r.reserve(size_t(end - buf) + 1 + name.size());
    r.append(buf, end).append(1, '/').append(name);
    return r;
}

uint64_t key_schema(std::string_view key) noexcept
{
    uint64_t r = 0;
    for (char c: key) {
        if (c < '0' || c > '9') break;
        r = r * 10 + uint64_t(c - '0');
    }
    return r;
}

ColMap col_map(const PartTree& tree, uint64_t from, uint64_t to)
{
    if (from == to) return {};
    auto f = tree.orders.find(from);
    auto g = tree.orders.find(to);
    if (f == tree.orders.end() && g == tree.orders.end()) return {};
    const size_t n = tree.root_cols;
    std::vector<int> root_at(n, -1);   // a root column's position in `from`
    for (size_t i = 0; i < n; i++) {
        if (f == tree.orders.end()) root_at[i] = int(i);
    }
    if (f != tree.orders.end()) {
        for (size_t i = 0; i < f->second.size(); i++) {
            if (f->second[i] >= 0 && size_t(f->second[i]) < n) root_at[size_t(f->second[i])] = int(i);
        }
    }
    ColMap m;
    const size_t k = g == tree.orders.end() ? n : g->second.size();
    m.at.resize(k);
    bool same = k == (f == tree.orders.end() ? n : f->second.size());
    for (size_t i = 0; i < k; i++) {
        const int r = g == tree.orders.end() ? int(i) : g->second[i];
        m.at[i] = r >= 0 && size_t(r) < n ? root_at[size_t(r)] : -1;
        same &= m.at[i] == int(i);
    }
    if (same) m.at.clear();
    return m;
}

const Row& rel_row(const PartTree& tree, uint64_t from, uint64_t to, const Row& row, Row& scratch)
{
    if (tree.orders.empty() || from == to) [[likely]] return row;
    // From or to the root: its map (no map made).
    const uint64_t root = tree.root->oid;
    if (from == root || to == root) {
        const auto& maps = from == root ? tree.orders : tree.inverse;
        auto it = maps.find(from == root ? to : from);
        if (it == maps.end()) return row;
        const auto& at = it->second;
        scratch.resize(at.size());
        for (size_t i = 0; i < at.size(); i++) scratch[i] = at[i] >= 0 ? row[size_t(at[i])] : Value{};
        return scratch;
    }
    const auto m = col_map(tree, from, to);
    if (m.same()) return row;
    m.apply(row, scratch);
    return scratch;
}

std::string Index::gin_key_suffix() const
{
    if (!gin) return {};
    const bool is_default = opclass.empty() || opclass == "jsonb_ops" || opclass == "array_ops" || opclass == "tsvector_ops"
                            || opclass == "tsquery_ops";
    if (is_default && opclass_params.empty()) return {};
    std::string r = " " + (opclass.empty() ? std::string("tsvector_ops") : opclass);
    if (!opclass_params.empty()) {
        r += " (";
        for (size_t i = 0; i < opclass_params.size(); i++) {
            r += std::format("{}{}='{}'", i ? ", " : "", opclass_params[i].first, opclass_params[i].second);
        }
        r += ")";
    }
    return r;
}

// G16: a policy's SQL: its CREATE POLICY with its options written (its roles are its
// document's, by RID).
std::string policy_sql(const Policy& pol)
{
    std::string r = std::format("CREATE POLICY {} ON t AS {} FOR {}", sql_ident(pol.name), pol.permissive ? "PERMISSIVE" : "RESTRICTIVE",
                                pol.cmd == 'r' ? "SELECT" : pol.cmd == 'a' ? "INSERT" : pol.cmd == 'w' ? "UPDATE" : pol.cmd == 'd' ? "DELETE" : "ALL");
    if (!pol.using_.empty()) r += " USING (" + pol.using_ + ")";
    if (!pol.check.empty()) r += " WITH CHECK (" + pol.check + ")";
    return r;
}

}   // namespace memoria::sql
