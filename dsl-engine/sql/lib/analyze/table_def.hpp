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

// A table's and a type's definitions built from their DDL (lib/analyze/table_def.cpp),
// and the store's uses of them (lib/storage/definitions.cpp): the session's DDL and the
// store's catalog replay share them (docs/sql-catalog-split-design.md, 2.4).

#pragma once

#include "analyze.hpp"

#include <chrono>

namespace memoria::sql {

using ast::Stmt;
using ast::StmtP;
using ast::Draft;

namespace ddl_impl {

std::string object_name(std::string_view name1, std::string_view name2, std::string_view label);

// ChooseRelationName/ChooseConstraintName's: the label numbered (key1, key2,
// ...) until `taken` refuses no more.
template <typename Taken>
std::string choose_name(std::string_view name1, std::string_view name2, std::string_view label, Taken&& taken)
{
    std::string r = object_name(name1, name2, label);
    for (int n = 1; taken(r); n++) r = object_name(name1, name2, std::string(label) + std::to_string(n));
    return r;
}

}   // namespace ddl_impl
using namespace ddl_impl;

Expected<void> storable(const std::string& col, SqlType type);
Expected<bool> index_keys(StoreAccess& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool);
Expected<void> check_reloptions(std::vector<std::pair<std::string, std::string>>& opts, char kind, bool names_only = false);
Expected<void> keyable(const Table& t, const std::vector<int>& cols);
void unqualify_checks(Table& t);
constexpr size_t MaxIndexColumns = 32;
ExprH default_of(const ExprH& e);
std::string type_sql(const StoreAccess& st, SqlType t, uint64_t domain);
std::string part_spec_sql(const ast::PartSpecDef& spec);
Expected<StmtP> expand_like(StoreAccess& st, const Stmt& s);
namespace ddl_impl {

bool constraint_named(const Table& t, std::string_view n);
std::string check_name(const Table& t, std::string_view table, ExprRef e);
Expected<void> deterministic_key(std::string_view what, SqlType type);
Expected<void> pattern_opclass_ok(std::string_view opclass, SqlType type);
}   // namespace ddl_impl

// An index's or a key's columns' names in its name, joined by _
// (ChooseIndexColumnNames': a name met before gets a number, "a", "a1"; PB4).
struct ColNames {
    std::string text;
    std::vector<std::string> seen;

    void add(const std::string& c0)
    {
        std::string c = c0;
        for (int n = 1; std::ranges::find(seen, c) != seen.end(); n++) c = c0 + std::to_string(n);
        seen.push_back(c);
        text += (text.empty() ? "" : "_") + c;
    }
    bool empty() const { return text.empty(); }
    operator std::string_view() const { return text; }
};
std::string include_sql(const std::vector<std::string>& names);
std::string include_sql(const Table& t, const std::vector<int>& cols);
namespace ddl_impl {

const std::vector<std::string>* key_include(const Draft& s, size_t k);
const std::vector<std::string>* key_include(const std::vector<std::vector<std::string>>& includes, size_t k);   // B5g2
template <typename Taken>
Expected<UniqueKey> table_key(Table& t, std::string_view table, const std::vector<std::string>& cols, bool pk,
                                     std::string name, Taken&& taken, const std::vector<std::string>* include = nullptr)
{
    UniqueKey u;
    ColNames joined;   // the columns' names, joined by _ (PB4: the included ones' too, ChooseIndexColumnNames')
    for (const auto& c: cols) {
        const int i = t.find(c);
        if (i < 0) {
            return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
        }
        u.cols.push_back(i);
        joined.add(c);
    }
    if (include) {
        for (const auto& c: *include) {
            const int i = t.find(c);
            if (i < 0) return sql_error("42703", std::format("column \"{}\" named in key does not exist", c));
            u.include.push_back(i);
            joined.add(c);
        }
    }
    if (u.cols.size() + u.include.size() > MaxIndexColumns) {
        return sql_error("54011", std::format("cannot use more than {} columns in an index", MaxIndexColumns));
    }
    LOGOS_TRY_VOID(keyable(t, u.cols));
    for (int i: u.include) {
        if (t.cols[size_t(i)].gen_kind == 'v') {   // H-R4, PB4: DefineIndex's
            return sql_error("0A000", pk ? "primary keys on virtual generated columns are not supported"
                                         : "unique constraints on virtual generated columns are not supported");
        }
    }
    for (int i: u.cols) {
        if (t.cols[size_t(i)].gen_kind == 'v') {   // H-R4: DefineIndex's
            return sql_error("0A000", pk ? "primary keys on virtual generated columns are not supported"
                                         : "unique constraints on virtual generated columns are not supported");
        }
        LOGOS_TRY_VOID(deterministic_key(t.cols[size_t(i)].name, t.cols[size_t(i)].type));
    }
    if (pk) {
        for (int i: u.cols) t.cols[size_t(i)].not_null = true;
    }
    u.primary = pk;
    if (!name.empty()) {
        if (constraint_named(t, name)) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, table));
        }
        u.name = std::move(name);
    }
    else {
        u.name = choose_name(table, pk ? std::string_view{} : std::string_view(joined), pk ? "pkey" : "key",
                             [&](const std::string& n) { return constraint_named(t, n) || n == table || taken(n); });
    }
    return u;
}
}   // namespace ddl_impl

Expected<std::shared_ptr<Table>> table_of(const Stmt& s, const TypeScope* scope);
Expected<std::shared_ptr<Table>> partition_table_of(const Table& parent, const std::shared_ptr<const Stmt>& sp, const TypeScope*, const Table* old);
ColMap col_map(const PartTree& tree, uint64_t from, uint64_t to);
const Row& rel_row(const PartTree& tree, uint64_t from, uint64_t to, const Row& row, Row& scratch);

std::shared_ptr<const ast::PartSpecDef> renamed_part_spec(const ast::PartSpecDef& spec, std::string_view from, const std::string& to);
bool part_spec_reads(const ast::PartSpecDef& spec, std::string_view col);
Expected<std::string> partition_key_user(StoreAccess& st, const Table& t, std::string_view col);
ExprH domain_check_over(const ExprH& check, const std::string& col);
std::chrono::milliseconds timeout_of(std::string_view t);

Expected<void> apply_alter_body(Table& t, const Stmt& s, const TypeScope* scope);
Expected<void> apply_alter(Table& t, const Stmt& s, const TypeScope* scope);
Expected<void> apply_alter_body(Table& t, const Stmt& s, const TypeScope* scope);
Expected<std::shared_ptr<UserType>> user_type_of(const Stmt& s, const TypeScope* scope);
Expected<void> apply_alter_type(UserType& u, const Stmt& s, const TypeScope* scope, std::vector<std::string>* skipped);

// A column's type with its collation, as a definition's text has it.
std::string collate_sql(SqlType t);
// A CHECK's or a DEFAULT's expression as text (catalog_relations.cpp).
std::string expr_text(ExprRef e);
// A type's name with no position: its errors are placed by the statement.
ast::TypeName unplaced(ast::TypeName t);
// A partition's own SQL (its columns, checks and keys after its parent's) and its keys' (P1c1, P1c2b).

namespace ddl_impl {
Expected<void> legacy_keys_of(const Table& parent, Table& t);
std::string partition_own_sql(const std::vector<ast::ColumnDef>& cols, const std::vector<ast::CheckDef>& checks, const std::vector<PartKeySql>& keys);
Expected<std::string> partition_sql_own(const std::string& sql, const std::string& own);
std::vector<PartKeySql> partition_keys_sql(const Table& v);
std::string column_names(const Table& t, const std::vector<int>& cols);
const char* fk_action_text(char a);
}   // namespace ddl_impl

}   // namespace memoria::sql
