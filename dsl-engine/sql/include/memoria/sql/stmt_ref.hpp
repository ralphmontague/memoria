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

// The readings of the statements that are neither queries nor DML (M4 B5,
// docs/sql-binder-writ-design.md): a statement's L2 item (Stmt::item), read by its
// family's reference. Included at ast.hpp's end, after dml_ref.hpp.

#pragma once

#include <memoria/sql/dml_ref.hpp>

#include <charconv>

namespace memoria::sql {

namespace l2 {
namespace code {
inline constexpr uint64_t Utility = 0x300000000005Cull, Named = 0x300000000005Dull, Grant = 0x3000000000060ull,
                          TypeDef = 0x3000000000067ull, Attached = 0x3000000000068ull, Routine = 0x300000000006Cull,
                          IndexStmt = 0x300000000006Full, ViewStmt = 0x3000000000071ull, TableStmt = 0x3000000000079ull,
                          AlterStmt = 0x300000000007Aull, SelectStmt = 0x300000000007Bull;
}
}   // namespace l2

// M4 B6c: a statement's query, its item's: a SELECT's (SelectStmt), EXPLAIN's and DECLARE's
// (Utility), a view's (ViewStmt), CREATE TABLE ... AS's and a materialized view's
// (TableStmt); none for another (an INSERT's source is DmlRef::query()). Read by the item's
// kind, not the statement's: a cursor's query statement (execute.cpp) is a SELECT with its
// DECLARE's item. A handle by value: its ast() made at each call, keep it in a local.
inline QueryH statement_query(const ast::Stmt& s) noexcept
{
    if (!s.item) return {};
    const l2::Map m = s.item.m;
    uint8_t k = 0;
    switch (m.schema_type_code()) {
        case l2::code::SelectStmt: k = 1; break;
        case l2::code::Utility: k = 26; break;
        case l2::code::ViewStmt: k = 11; break;
        case l2::code::TableStmt: k = 29; break;
        default: return {};
    }
    if (!l2::has(m, k)) return {};
    return QueryH::l2(s.item.doc, QueryRef::of_l2(l2::child(m, k)));
}

// M4 B5a: the kinds of statement a Utility item holds.
constexpr bool is_utility(ast::SK k) noexcept
{
    using enum ast::SK;
    switch (k) {
        case begin: case commit: case rollback: case savepoint: case rollback_to: case release: case checkpoint:
        case maintenance: case close_cursor: case listen: case unlisten: case notify: case set: case show:
        case deallocate: case prepare: case execute: case set_constraints: case set_transaction:
        case declare_cursor: case fetch: case discard: case call: case explain: case truncate: case lock_table:
            return true;
        default: return false;
    }
}

// A list of TypeRef items, read as the type names they are (PREPARE's parameters').
class TypeRefs {
public:
    TypeRefs() = default;
    explicit TypeRefs(logos::writ::ArrayRef a) noexcept: a_(a) {}
    size_t size() const noexcept { return size_t(a_.size()); }
    bool empty() const noexcept { return size() == 0; }
    ast::TypeName operator[](size_t i) const { return l2::type_value(l2::at(a_, i)); }
    std::vector<ast::TypeName> values() const
    {
        std::vector<ast::TypeName> r;
        r.reserve(size());
        for (size_t i = 0; i < size(); i++) r.push_back((*this)[i]);
        return r;
    }

private:
    logos::writ::ArrayRef a_{};
};

// M4 B5a: a session's small statement (lib/ir/l3.logos's Utility): transaction control,
// savepoints, SET / RESET / SHOW, SET TRANSACTION, SET CONSTRAINTS, DISCARD, CHECKPOINT,
// LISTEN / UNLISTEN / NOTIFY, DECLARE / FETCH / MOVE / CLOSE, PREPARE / EXECUTE /
// DEALLOCATE, EXPLAIN, CALL, TRUNCATE, LOCK, ANALYZE / VACUUM / REINDEX. Its accessors are
// the ast::Stmt fields they replace (SK's comments say what each is for a kind); its
// query and PREPARE's statement are the item's (statement_query, B6c; inner_of, B6d).
class UtilRef {
public:
    UtilRef(const ast::Stmt& s) noexcept: m_(s.item.m) {}   // implicit: a statement's reading
    void operator&() const = delete("a UtilRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    NameRefs names() const noexcept { return NameRefs(l2::seq(m_, 2)); }
    NameRefs schemas() const noexcept { return NameRefs(l2::seq(m_, 3)); }
    NameRefs values() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    TextRef object_kind() const noexcept { return l2::str(m_, 5); }
    TextRef target() const noexcept { return l2::str(m_, 6); }
    TextRef alter_op() const noexcept { return l2::str(m_, 7); }
    bool local() const noexcept { return l2::has(m_, 8); }
    bool or_replace() const noexcept { return l2::has(m_, 9); }
    bool concurrently() const noexcept { return l2::has(m_, 10); }
    bool cascade() const noexcept { return l2::has(m_, 11); }
    bool restart_identity() const noexcept { return l2::has(m_, 12); }
    // TRUNCATE's names' ONLY, parallel to names() (0 past its end).
    Positions only_names() const noexcept { return Positions(l2::seq(m_, 13)); }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 14, 0); }
    TypeRefs types() const noexcept { return TypeRefs(l2::seq(m_, 15)); }
    Exprs args() const noexcept { return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 16)); }
    ExprH call() const noexcept { return l2::held(m_, 17); }
    TextRef exec_name() const noexcept { return l2::str(m_, 18); }
    ast::CursorDef cursor() const noexcept
    {
        return ast::CursorDef{l2::has(m_, 19), l2::has(m_, 20), int8_t(l2::num<int32_t>(m_, 21, 0))};
    }
    ast::FetchDef fetch() const
    {
        ast::FetchDef r;
        if (l2::has(m_, 22)) r.dir = std::string(l2::str(m_, 22));
        r.count = l2::num<int64_t>(m_, 23, 1);
        r.all = l2::has(m_, 24);
        r.move = l2::has(m_, 25);
        return r;
    }

private:
    l2::Map m_;
};

// M4 B5b: the kinds of statement a Named item holds.
constexpr bool is_named(ast::SK k) noexcept
{
    using enum ast::SK;
    switch (k) {
        case create_schema: case drop_schema: case create_sequence: case alter_sequence: case drop_sequence:
        case create_database: case drop_database: case alter_database: case drop_table: case drop_view: case drop_index:
        case rename: case alter_owner: case refresh_matview: case collation: case extension: case text_search:
        case alter_view_opts:
            return true;
        default: return false;
    }
}

namespace l2 {
// A sequence's options as written (lib/ir/l3.logos's SeqOption): a sequence's, an identity's.
inline std::vector<ast::SeqOpt> seq_opts_value(logos::writ::ArrayRef a)
{
    std::vector<ast::SeqOpt> r(size_t(a.size()));
    for (size_t i = 0; i < r.size(); i++) {
        const Map o = at(a, i);
        auto& x = r[i];
        x.name = std::string(str(o, 1));
        x.no = has(o, 2);
        x.has_value = has(o, 3);
        x.value = std::string(str(o, 3));
        if (has(o, 4)) x.type = type_value(child(o, 4));
        x.names = NameRefs(seq(o, 5)).strings();
        x.pos = num<uint32_t>(o, 40, 0);
    }
    return r;
}
}   // namespace l2

// M4 B5b: a statement on objects by name (lib/ir/l3.logos's Named): CREATE / DROP SCHEMA,
// sequences, databases, DROP TABLE / VIEW / INDEX, RENAME, ALTER ... OWNER, REFRESH,
// collations, extensions, text search, ALTER VIEW's options. Its accessors are the
// ast::Stmt fields they replace; a list of small structs (options) is read as their values.
// CREATE SCHEMA's elements and ALTER DATABASE's SET are the item's statements (B6d).
class NamedRef {
public:
    NamedRef(const ast::Stmt& s) noexcept: m_(s.item.m) {}   // implicit: a statement's reading
    void operator&() const = delete("a NamedRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    NameRefs names() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    NameRefs schemas() const noexcept { return NameRefs(l2::seq(m_, 5)); }
    bool if_exists() const noexcept { return l2::has(m_, 6); }
    bool if_not_exists() const noexcept { return l2::has(m_, 7); }
    bool cascade() const noexcept { return l2::has(m_, 8); }
    bool concurrently() const noexcept { return l2::has(m_, 9); }
    bool matview() const noexcept { return l2::has(m_, 10); }
    TextRef object_kind() const noexcept { return l2::str(m_, 11); }
    TextRef target() const noexcept { return l2::str(m_, 12); }
    TextRef alter_op() const noexcept { return l2::str(m_, 13); }
    NameRefs values() const noexcept { return NameRefs(l2::seq(m_, 14)); }
    TextRef table_schema() const noexcept { return l2::str(m_, 15); }
    TextRef table() const noexcept { return l2::str(m_, 16); }
    NameRefs cols() const noexcept { return NameRefs(l2::seq(m_, 17)); }
    std::vector<std::pair<std::string, std::string>> reloptions() const
    {
        assert(m_.schema_type_code() == l2::code::Named && "a NamedRef reads a Named item");
        const auto a = l2::seq(m_, 18);
        std::vector<std::pair<std::string, std::string>> r;
        r.reserve(size_t(a.size()));
        for (size_t i = 0; i < size_t(a.size()); i++) {
            const l2::Map p = l2::at(a, i);
            r.emplace_back(std::string(l2::str(p, 1)), std::string(l2::str(p, 2)));
        }
        return r;
    }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 19, 0); }
    std::vector<ast::Pos> option_pos() const
    {
        assert(m_.schema_type_code() == l2::code::Named && "a NamedRef reads a Named item");
        const Positions ps(l2::seq(m_, 20));
        std::vector<ast::Pos> r(ps.size());
        for (size_t i = 0; i < r.size(); i++) r[i] = ps[i];
        return r;
    }
    std::vector<char> option_kinds() const
    {
        assert(m_.schema_type_code() == l2::code::Named && "a NamedRef reads a Named item");
        const Positions ps(l2::seq(m_, 21));
        std::vector<char> r(ps.size());
        for (size_t i = 0; i < r.size(); i++) r[i] = char(ps[i]);
        return r;
    }
    bool temp() const noexcept { return l2::has(m_, 22); }
    bool no_data() const noexcept { return l2::has(m_, 23); }
    TextRef part_child_schema() const noexcept { return l2::str(m_, 24); }
    TextRef part_child() const noexcept { return l2::str(m_, 25); }
    std::vector<ast::SeqOpt> seq() const
    {
        assert(m_.schema_type_code() == l2::code::Named && "a NamedRef reads a Named item");
        return l2::seq_opts_value(l2::seq(m_, 26));
    }
    std::vector<ast::DbOpt> db_opts() const
    {
        assert(m_.schema_type_code() == l2::code::Named && "a NamedRef reads a Named item");
        const auto a = l2::seq(m_, 27);
        std::vector<ast::DbOpt> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) {
            const l2::Map o = l2::at(a, i);
            r[i] = ast::DbOpt{std::string(l2::str(o, 1)), std::string(l2::str(o, 2)), char(l2::num<uint8_t>(o, 3, 0)),
                              l2::num<uint32_t>(o, 40, 0)};
        }
        return r;
    }

private:
    l2::Map m_;
};

// M4 B5c: the kinds of statement a Grant item holds.
constexpr bool is_grant(ast::SK k) noexcept
{
    using enum ast::SK;
    switch (k) {
        case create_role: case alter_role: case drop_role: case grant_role: case revoke_role: case reassign_owned:
        case drop_owned: case grant_priv: case revoke_priv: case alter_default_privs:
            return true;
        default: return false;
    }
}

namespace l2 {
// A function's arguments as written (FnArg's): a signature's, a definition's.
inline std::vector<ast::FnArgDef> fn_args_value(logos::writ::ArrayRef as, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::FnArgDef> r(size_t(as.size()));
    for (size_t i = 0; i < r.size(); i++) {
        const Map a = at(as, i);
        auto& x = r[i];
        x.mode = char(num<uint8_t>(a, 1, uint8_t('i')));
        x.mode_given = has(a, 2);
        x.name = std::string(str(a, 3));
        if (has(a, 4)) x.type = type_value(child(a, 4));
        x.type_schema = std::string(str(a, 5));
        x.def = ExprH::l2(doc, held(a, 6).ref());
        x.def_text = std::string(str(a, 7));
        x.type_pos = num<uint32_t>(a, 8, 0);
        x.pos = num<uint32_t>(a, 40, 0);
    }
    return r;
}
// A function's signature as written (lib/ir/l3.logos's FnSig): DROP FUNCTION's, GRANT's,
// COMMENT's; an argument's DEFAULT an expression of the item's document.
// `doc` the item's document, which an argument's DEFAULT then keeps.
inline ast::FnRef fn_ref_value(Map f, const std::shared_ptr<const void>& doc)
{
    ast::FnRef r;
    r.schema = std::string(str(f, 1));
    r.name = std::string(str(f, 2));
    r.has_args = has(f, 3);
    r.args = fn_args_value(seq(f, 4), doc);
    r.pos = num<uint32_t>(f, 40, 0);
    return r;
}
inline std::vector<ast::FnRef> fn_refs_value(logos::writ::ArrayRef fs, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::FnRef> r;
    r.reserve(size_t(fs.size()));
    for (size_t i = 0; i < size_t(fs.size()); i++) r.push_back(fn_ref_value(at(fs, i), doc));
    return r;
}
}   // namespace l2

// M4 B5c: roles and grants (lib/ir/l3.logos's Grant): CREATE / ALTER / DROP ROLE, GRANT and
// REVOKE of roles and privileges, ALTER DEFAULT PRIVILEGES (its GRANT the item's, inner_of),
// REASSIGN / DROP OWNED; ALTER ROLE ... SET's SET the `inner` too. The accessors are the
// ast::Stmt fields they replace; lists of small structs come by value: keep them in a local.
class GrantRef {
public:
    GrantRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("a GrantRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 2, 0); }
    NameRefs names() const noexcept { return NameRefs(l2::seq(m_, 3)); }
    NameRefs schemas() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    NameRefs values() const noexcept { return NameRefs(l2::seq(m_, 5)); }
    TextRef target() const noexcept { return l2::str(m_, 6); }
    TextRef alter_op() const noexcept { return l2::str(m_, 7); }
    bool cascade() const noexcept { return l2::has(m_, 8); }
    TextRef object_kind() const noexcept { return l2::str(m_, 9); }
    bool if_exists() const noexcept { return l2::has(m_, 10); }
    bool grant_option() const noexcept { return l2::has(m_, 11); }
    std::vector<ast::RoleOpt> role_opts() const
    {
        assert(m_.schema_type_code() == l2::code::Grant && "a GrantRef reads a Grant item");
        const auto a = l2::seq(m_, 12);
        std::vector<ast::RoleOpt> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) {
            const l2::Map o = l2::at(a, i);
            r[i] = ast::RoleOpt{std::string(l2::str(o, 1)), std::string(l2::str(o, 2)), l2::has(o, 3),
                                NameRefs(l2::seq(o, 4)).strings(), l2::num<uint32_t>(o, 40, 0)};
        }
        return r;
    }
    std::vector<ast::PrivSpec> privs() const
    {
        assert(m_.schema_type_code() == l2::code::Grant && "a GrantRef reads a Grant item");
        const auto a = l2::seq(m_, 13);
        std::vector<ast::PrivSpec> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) {
            const l2::Map o = l2::at(a, i);
            r[i] = ast::PrivSpec{std::string(l2::str(o, 1)), NameRefs(l2::seq(o, 2)).strings(), l2::num<uint32_t>(o, 40, 0)};
        }
        return r;
    }
    std::vector<ast::FnRef> fn_refs() const { assert(m_.schema_type_code() == l2::code::Grant && "a GrantRef reads a Grant item"); return l2::fn_refs_value(l2::seq(m_, 14), *doc_); }

private:
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};

// M4 B5d: the kinds of statement a TypeDef item holds.
constexpr bool is_type_def(ast::SK k) noexcept
{
    return k == ast::SK::create_type || k == ast::SK::alter_type || k == ast::SK::drop_type;
}

namespace l2 {
// A column's definition as written (ColumnSpec): a composite type's attribute, a domain's
// base (its type and constraints), B5g's table column; its expressions the document's.
// `doc` the item's document, which the expressions then keep (a type, a table keeps them
// past the statement).
inline ast::ColumnDef column_value(Map c, const std::shared_ptr<const void>& doc)
{
    ast::ColumnDef r;
    r.name = std::string(str(c, 1));
    if (has(c, 2)) r.type = type_value(child(c, 2));
    r.options_only = has(c, 3);
    r.not_null = has(c, 4);
    r.nn_name = std::string(str(c, 5));
    r.primary = has(c, 6);
    r.unique = has(c, 7);
    r.default_ = ExprH::l2(doc, held(c, 8).ref());
    r.identity = char(num<uint8_t>(c, 9, 0));
    r.identity_opts = seq_opts_value(seq(c, 10));
    r.generated = ExprH::l2(doc, held(c, 11).ref());
    r.gen_kind = char(num<uint8_t>(c, 12, 0));
    return r;
}
inline std::vector<ast::ColumnDef> columns_value(logos::writ::ArrayRef a, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::ColumnDef> r;
    r.reserve(size_t(a.size()));
    for (size_t i = 0; i < size_t(a.size()); i++) r.push_back(column_value(at(a, i), doc));
    return r;
}
inline std::vector<ast::CheckDef> checks_value(logos::writ::ArrayRef a, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::CheckDef> r(size_t(a.size()));
    for (size_t i = 0; i < r.size(); i++) {
        const Map c = at(a, i);
        r[i] = ast::CheckDef{std::string(str(c, 1)), ExprH::l2(doc, held(c, 2).ref()), has(c, 3)};
    }
    return r;
}
}   // namespace l2

// M4 B5d: types and domains (lib/ir/l3.logos's TypeDef): CREATE / ALTER / DROP TYPE and
// DOMAIN. The accessors are the ast::Stmt fields they replace; lists of small structs come
// by value: keep them in a local.
class TypeDefRef {
public:
    TypeDefRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("a TypeDefRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    TextRef object_kind() const noexcept { return l2::str(m_, 4); }
    NameRefs values() const noexcept { return NameRefs(l2::seq(m_, 5)); }
    std::vector<ast::ColumnDef> columns() const
    {
        assert(m_.schema_type_code() == l2::code::TypeDef && "a TypeDefRef reads a TypeDef item");
        return l2::columns_value(l2::seq(m_, 6), *doc_);
    }
    std::vector<ast::CheckDef> checks() const
    {
        assert(m_.schema_type_code() == l2::code::TypeDef && "a TypeDefRef reads a TypeDef item");
        return l2::checks_value(l2::seq(m_, 7), *doc_);
    }
    ast::Pos type_pos() const noexcept { return l2::num<uint32_t>(m_, 8, 0); }
    TextRef alter_op() const noexcept { return l2::str(m_, 9); }
    bool cascade() const noexcept { return l2::has(m_, 10); }
    bool if_exists() const noexcept { return l2::has(m_, 11); }
    bool if_not_exists() const noexcept { return l2::has(m_, 12); }
    bool not_valid() const noexcept { return l2::has(m_, 13); }
    TextRef target() const noexcept { return l2::str(m_, 14); }
    TextRef column() const noexcept { return l2::str(m_, 15); }
    NameRefs names() const noexcept { return NameRefs(l2::seq(m_, 16)); }
    NameRefs schemas() const noexcept { return NameRefs(l2::seq(m_, 17)); }
    bool concurrently() const noexcept { return l2::has(m_, 18); }

private:
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};

// M4 B5e1: the kinds of statement an Attached item holds.
constexpr bool is_attached(ast::SK k) noexcept
{
    using enum ast::SK;
    return k == create_trigger || k == drop_trigger || k == alter_trigger || k == policy || k == comment_on;
}

// M4 B5e1: triggers, policies, COMMENT ON (lib/ir/l3.logos's Attached). The accessors are
// the ast::Stmt fields they replace; a trigger's and a policy's definitions come by value
// (their expressions keep the item's document): keep them in a local.
class AttachedRef {
public:
    AttachedRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("an AttachedRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    bool or_replace() const noexcept { return l2::has(m_, 4); }
    bool cascade() const noexcept { return l2::has(m_, 5); }
    TextRef column() const noexcept { return l2::str(m_, 6); }
    bool if_exists() const noexcept { return l2::has(m_, 7); }
    TextRef target() const noexcept { return l2::str(m_, 8); }
    TextRef alter_op() const noexcept { return l2::str(m_, 9); }
    TextRef object_kind() const noexcept { return l2::str(m_, 10); }
    NameRefs names() const noexcept { return NameRefs(l2::seq(m_, 11)); }
    TextRef table() const noexcept { return l2::str(m_, 12); }
    TextRef table_schema() const noexcept { return l2::str(m_, 13); }
    NameRefs values() const noexcept { return NameRefs(l2::seq(m_, 14)); }
    std::vector<ast::FnRef> fn_refs() const
    {
        assert(m_.schema_type_code() == l2::code::Attached && "an AttachedRef reads an Attached item");
        return l2::fn_refs_value(l2::seq(m_, 15), *doc_);
    }
    bool has_trig() const noexcept { return l2::has(m_, 16); }
    ast::TriggerDef trig() const
    {
        assert(m_.schema_type_code() == l2::code::Attached && "an AttachedRef reads an Attached item");
        const l2::Map t = l2::child(m_, 16);
        ast::TriggerDef r;
        r.name = std::string(l2::str(t, 1));
        r.timing = char(l2::num<uint8_t>(t, 2, uint8_t('b')));
        r.events = l2::num<uint8_t>(t, 3, 0);
        r.update_cols = NameRefs(l2::seq(t, 4)).strings();
        r.row = l2::has(t, 5);
        r.when = ExprH::l2(*doc_, l2::held(t, 6).ref());
        r.when_text = std::string(l2::str(t, 7));
        r.fn_schema = std::string(l2::str(t, 8));
        r.fn_name = std::string(l2::str(t, 9));
        r.args = NameRefs(l2::seq(t, 10)).strings();
        r.constraint = l2::has(t, 11);
        r.referencing = l2::has(t, 12);
        const auto rs = l2::seq(t, 13);
        for (size_t i = 0; i < size_t(rs.size()); i++) {
            const l2::Map x = l2::at(rs, i);
            r.refs.push_back(ast::TriggerDef::Ref{l2::has(x, 1), l2::has(x, 2), std::string(l2::str(x, 3))});
        }
        r.from = l2::has(t, 14);
        r.attrs = l2::has(t, 15);
        r.when_pos = l2::num<uint32_t>(t, 16, 0);
        r.referencing_pos = l2::num<uint32_t>(t, 17, 0);
        r.pos = l2::num<uint32_t>(t, 40, 0);
        return r;
    }
    bool has_policy() const noexcept { return l2::has(m_, 17); }
    ast::PolicyDef policy() const
    {
        assert(m_.schema_type_code() == l2::code::Attached && "an AttachedRef reads an Attached item");
        const l2::Map t = l2::child(m_, 17);
        ast::PolicyDef r;
        r.name = std::string(l2::str(t, 1));
        if (l2::has(t, 2)) r.permissive = l2::num<uint8_t>(t, 2, 0) != 0;
        r.cmd = char(l2::num<uint8_t>(t, 3, uint8_t('*')));
        if (l2::has(t, 5)) r.roles = NameRefs(l2::seq(t, 4)).strings();
        r.using_ = ExprH::l2(*doc_, l2::held(t, 6).ref());
        r.check = ExprH::l2(*doc_, l2::held(t, 7).ref());
        r.using_text = std::string(l2::str(t, 8));
        r.check_text = std::string(l2::str(t, 9));
        r.using_pos = l2::num<uint32_t>(t, 10, 0);
        r.check_pos = l2::num<uint32_t>(t, 11, 0);
        r.as_pos = l2::num<uint32_t>(t, 12, 0);
        r.as_word = std::string(l2::str(t, 13));
        return r;
    }

private:
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};

// M4 B5e2: the kinds of statement a Routine item holds.
constexpr bool is_routine(ast::SK k) noexcept
{
    using enum ast::SK;
    return k == create_function || k == alter_function || k == drop_function || k == do_block;
}

// M4 B5e2: functions and procedures (lib/ir/l3.logos's Routine): CREATE / ALTER / DROP
// FUNCTION, PROCEDURE, ROUTINE; DO. The accessors are the ast::Stmt fields they replace;
// `fn()` the definition (CREATE's, ALTER's options, DO's) by value, its expressions keeping
// the item's document and its BEGIN ATOMIC statements the item's (B6d): keep it in a local.
class RoutineRef {
public:
    RoutineRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc), s_(&s) {}   // implicit: a statement's reading
    void operator&() const = delete("a RoutineRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    bool or_replace() const noexcept { return l2::has(m_, 4); }
    std::vector<ast::FnRef> fn_refs() const
    {
        assert(m_.schema_type_code() == l2::code::Routine && "a RoutineRef reads a Routine item");
        return l2::fn_refs_value(l2::seq(m_, 5), *doc_);
    }
    TextRef object_kind() const noexcept { return l2::str(m_, 6); }
    TextRef alter_op() const noexcept { return l2::str(m_, 7); }
    TextRef target() const noexcept { return l2::str(m_, 8); }
    bool if_exists() const noexcept { return l2::has(m_, 9); }
    bool cascade() const noexcept { return l2::has(m_, 10); }
    bool has_fn() const noexcept { return l2::has(m_, 11); }
    // The definition's kind ('f', 'p'), its procedure-ness the command tag's.
    char fn_kind() const noexcept { return has_fn() ? char(l2::num<uint8_t>(l2::child(m_, 11), 1, uint8_t('f'))) : 'f'; }
    ast::FnDef fn() const
    {
        assert(m_.schema_type_code() == l2::code::Routine && "a RoutineRef reads a Routine item");
        const l2::Map f = l2::child(m_, 11);
        ast::FnDef r;
        if (!has_fn()) return r;
        auto opt_bool = [&](uint8_t k) { return l2::has(f, k) ? std::optional<bool>(l2::num<uint8_t>(f, k, 0) != 0) : std::nullopt; };
        auto opt_num = [&](uint8_t k) -> std::optional<double> {
            if (!l2::has(f, k)) return std::nullopt;
            const std::string_view t = l2::str(f, k);
            double v = 0;
            std::from_chars(t.data(), t.data() + t.size(), v);
            return v;
        };
        r.kind = char(l2::num<uint8_t>(f, 1, uint8_t('f')));
        r.args = l2::fn_args_value(l2::seq(f, 2), *doc_);
        r.has_returns = l2::has(f, 3);
        r.setof = l2::has(f, 4);
        r.returns_table = l2::has(f, 5);
        if (l2::has(f, 6)) r.ret = l2::type_value(l2::child(f, 6));
        r.ret_schema = std::string(l2::str(f, 7));
        r.table = l2::fn_args_value(l2::seq(f, 8), *doc_);
        r.language = std::string(l2::str(f, 9));
        r.as = NameRefs(l2::seq(f, 10)).strings();
        r.body_pos = l2::num<uint32_t>(f, 11, 0);
        r.return_expr = ExprH::l2(*doc_, l2::held(f, 12).ref());
        r.return_text = std::string(l2::str(f, 13));
        r.atomic = statements_of(*s_);
        r.has_atomic = l2::has(f, 14);
        r.volatility = char(l2::num<uint8_t>(f, 15, 0));
        r.strict = opt_bool(16);
        r.definer = opt_bool(17);
        r.leakproof = opt_bool(18);
        r.parallel = std::string(l2::str(f, 19));
        r.cost = opt_num(20);
        r.rows = opt_num(21);
        const auto ss = l2::seq(f, 22);
        for (size_t i = 0; i < size_t(ss.size()); i++) {
            const l2::Map x = l2::at(ss, i);
            r.set.emplace_back(std::string(l2::str(x, 1)), l2::has(x, 2) ? std::optional<std::string>(l2::str(x, 2)) : std::nullopt);
        }
        r.window = l2::has(f, 23);
        r.support = std::string(l2::str(f, 24));
        r.atomic_text = std::string(l2::str(f, 25));
        r.return_pos = l2::num<uint32_t>(f, 26, 0);
        r.atomic_pos = l2::num<uint32_t>(f, 27, 0);
        const NameRefs on(l2::seq(f, 28));
        const Positions op(l2::seq(f, 29));
        for (size_t i = 0; i < on.size(); i++) r.opt_pos.emplace(std::string(on[i]), ast::Pos(op[i]));
        r.ret_pos = l2::num<uint32_t>(f, 30, 0);
        r.redundant = l2::has(f, 31);
        r.redundant_pos = l2::num<uint32_t>(f, 32, 0);
        r.pos = l2::num<uint32_t>(f, 40, 0);
        return r;
    }

private:
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
    const ast::Stmt* s_;
};

namespace l2 {
// A list of (name, value) as written (Param's): reloptions, an operator class's parameters.
inline std::vector<std::pair<std::string, std::string>> params_value(logos::writ::ArrayRef a)
{
    std::vector<std::pair<std::string, std::string>> r;
    r.reserve(size_t(a.size()));
    for (size_t i = 0; i < size_t(a.size()); i++) {
        const Map p = at(a, i);
        r.emplace_back(std::string(str(p, 1)), std::string(str(p, 2)));
    }
    return r;
}
template <typename T>
std::vector<T> nums_value(logos::writ::ArrayRef a)
{
    const Positions ps(a);
    std::vector<T> r(ps.size());
    for (size_t i = 0; i < r.size(); i++) r[i] = T(ps[i]);
    return r;
}
}   // namespace l2

// M4 B5f: CREATE INDEX (lib/ir/l3.logos's IndexStmt). The accessors are the ast::Stmt
// fields they replace; lists come by value (expressions keeping the item's document):
// keep them in a local.
class IndexRef {
public:
    IndexRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("an IndexRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef table_schema() const noexcept { return l2::str(m_, 2); }
    TextRef table() const noexcept { return l2::str(m_, 3); }
    NameRefs cols() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    NameRefs opclasses() const noexcept { return NameRefs(l2::seq(m_, 5)); }
    std::vector<std::vector<std::pair<std::string, std::string>>> opclass_params() const
    {
        mine();
        const auto a = l2::seq(m_, 6);
        std::vector<std::vector<std::pair<std::string, std::string>>> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) r[i] = l2::params_value(l2::seq(l2::at(a, i), 1));
        return r;
    }
    // A key's expression, or none (the key the column of `cols`), by key.
    std::vector<ExprH> index_exprs() const
    {
        mine();
        std::vector<ExprH> r(l2::num<uint32_t>(m_, 24, 0));
        const auto es = l2::seq(m_, 7);
        const Positions at(l2::seq(m_, 8));
        for (size_t i = 0; i < at.size() && i < size_t(es.size()); i++) {
            r.at(size_t(at[i])) = ExprH::l2(*doc_, ExprRef::of_l2(l2::at(es, i)));
        }
        return r;
    }
    std::vector<int16_t> index_options() const { mine(); return l2::nums_value<int16_t>(l2::seq(m_, 9)); }
    std::vector<ast::Pos> index_pos() const { mine(); return l2::nums_value<ast::Pos>(l2::seq(m_, 10)); }
    std::vector<uint8_t> index_order_written() const { mine(); return l2::nums_value<uint8_t>(l2::seq(m_, 11)); }
    std::vector<std::string> index_include() const { return NameRefs(l2::seq(m_, 12)).strings(); }
    std::vector<ast::Pos> index_include_pos() const { mine(); return l2::nums_value<ast::Pos>(l2::seq(m_, 13)); }
    std::vector<uint8_t> index_include_bad() const { mine(); return l2::nums_value<uint8_t>(l2::seq(m_, 14)); }
    bool nulls_not_distinct() const noexcept { return l2::has(m_, 15); }
    TextRef object_kind() const noexcept { return l2::str(m_, 16); }
    bool only() const noexcept { return l2::has(m_, 17); }
    bool unique() const noexcept { return l2::has(m_, 18); }
    ExprH where() const { return ExprH::l2(*doc_, l2::held(m_, 19).ref()); }
    bool concurrently() const noexcept { return l2::has(m_, 20); }
    bool if_not_exists() const noexcept { return l2::has(m_, 21); }
    std::vector<std::pair<std::string, std::string>> reloptions() const { mine(); return l2::params_value(l2::seq(m_, 22)); }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 23, 0); }

private:
    void mine() const noexcept { assert(m_.schema_type_code() == l2::code::IndexStmt && "an IndexRef reads an IndexStmt item"); }
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};

// M4 B5g1: CREATE VIEW (lib/ir/l3.logos's ViewStmt); its query the item's (statement_query).
class ViewRef {
public:
    ViewRef(const ast::Stmt& s) noexcept: m_(s.item.m) {}   // implicit: a statement's reading
    void operator&() const = delete("a ViewRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    bool or_replace() const noexcept { return l2::has(m_, 4); }
    bool temp() const noexcept { return l2::has(m_, 5); }
    std::vector<std::string> cols() const { return NameRefs(l2::seq(m_, 6)).strings(); }
    std::vector<std::pair<std::string, std::string>> reloptions() const
    {
        assert(m_.schema_type_code() == l2::code::ViewStmt && "a ViewRef reads a ViewStmt item");
        return l2::params_value(l2::seq(m_, 7));
    }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 8, 0); }
    // The query's offsets in the statement's text (H-R5, P1a).
    uint32_t query_at() const noexcept { return l2::num<uint32_t>(m_, 9, 0); }
    uint32_t query_end() const noexcept { return l2::num<uint32_t>(m_, 10, 0); }

private:
    l2::Map m_;
};

namespace l2 {
// M4 B5g2: a table's parts as written (KeySpec, LikeSpec, FkSpec, PartBySpec, BoundSpec),
// which CREATE TABLE and ALTER TABLE share; their expressions keep `doc`.
inline std::vector<ExprH> exprs_value(logos::writ::ArrayRef a, const std::shared_ptr<const void>& doc)
{
    std::vector<ExprH> r(size_t(a.size()));
    for (size_t i = 0; i < r.size(); i++) r[i] = ExprH::l2(doc, ExprRef::of_l2(at(a, i)));
    return r;
}
inline ast::TableLike like_value(Map l)
{
    ast::TableLike r;
    r.schema = std::string(str(l, 1));
    r.name = std::string(str(l, 2));
    r.at = num<uint32_t>(l, 3, 0);
    r.including = num<uint32_t>(l, 4, 0);
    r.bad_option = std::string(str(l, 5));
    r.bad_pos = num<uint32_t>(l, 6, 0);
    r.pos = num<uint32_t>(l, 40, 0);
    return r;
}
inline ast::FkDef fk_value(Map f)
{
    ast::FkDef r;
    r.name = std::string(str(f, 1));
    r.cols = NameRefs(seq(f, 2)).strings();
    r.schema = std::string(str(f, 3));
    r.table = std::string(str(f, 4));
    r.parent_cols = NameRefs(seq(f, 5)).strings();
    r.match = char(num<uint8_t>(f, 6, 's'));
    r.on_delete = char(num<uint8_t>(f, 7, 'a'));
    r.on_update = char(num<uint8_t>(f, 8, 'a'));
    r.delete_set_cols = NameRefs(seq(f, 9)).strings();
    r.update_set_cols = has(f, 10);
    r.deferrable = has(f, 11);
    r.deferred = has(f, 12);
    r.not_deferrable = has(f, 13);
    r.not_valid = has(f, 14);
    r.not_enforced = has(f, 15);
    r.alter_deferrability = has(f, 16);
    r.alter_enforceability = has(f, 17);
    r.pos = num<uint32_t>(f, 40, 0);
    return r;
}
inline std::vector<ast::FkDef> fks_value(logos::writ::ArrayRef a)
{
    std::vector<ast::FkDef> r;
    r.reserve(size_t(a.size()));
    for (size_t i = 0; i < size_t(a.size()); i++) r.push_back(fk_value(at(a, i)));
    return r;
}
inline std::shared_ptr<ast::PartSpecDef> part_spec_value(Map p, const std::shared_ptr<const void>& doc)
{
    auto r = std::make_shared<ast::PartSpecDef>();
    r->strategy = std::string(str(p, 1));
    r->pos = num<uint32_t>(p, 40, 0);
    const auto ks = seq(p, 2);
    for (size_t i = 0; i < size_t(ks.size()); i++) {
        const Map k = at(ks, i);
        ast::PartKeyDef d;
        d.col = std::string(str(k, 1));
        d.expr = ExprH::l2(doc, held(k, 2).ref());
        d.collation = std::string(str(k, 3));
        d.opclass = std::string(str(k, 4));
        d.pos = num<uint32_t>(k, 40, 0);
        r->keys.push_back(std::move(d));
    }
    return r;
}
inline std::shared_ptr<ast::PartBoundDef> part_bound_value(Map b, const std::shared_ptr<const void>& doc)
{
    auto r = std::make_shared<ast::PartBoundDef>();
    r->kind = char(num<uint8_t>(b, 1, 0));
    r->pos = num<uint32_t>(b, 40, 0);
    r->values = exprs_value(seq(b, 2), doc);
    r->lower = exprs_value(seq(b, 3), doc);
    r->upper = exprs_value(seq(b, 4), doc);
    const auto hs = seq(b, 5);
    for (size_t i = 0; i < size_t(hs.size()); i++) {
        const Map h = at(hs, i);
        r->hash.emplace_back(std::string(str(h, 1)), std::make_pair(num<int64_t>(h, 2, 0), ast::Pos(num<uint32_t>(h, 3, 0))));
        r->hash_text.emplace_back(str(h, 4));
    }
    return r;
}
}   // namespace l2

namespace l2 {
// B5g2, B5g3: a list of KeySpecs' columns (k 2) or INCLUDEs (k 3), their names.
inline std::vector<std::vector<std::string>> key_lists_value(logos::writ::ArrayRef a, uint8_t k)
{
    std::vector<std::vector<std::string>> r(size_t(a.size()));
    for (size_t i = 0; i < r.size(); i++) r[i] = NameRefs(seq(at(a, i), k)).strings();
    return r;
}
inline std::vector<std::string> key_names_value(logos::writ::ArrayRef a)
{
    std::vector<std::string> r;
    for (size_t i = 0; i < size_t(a.size()); i++) r.emplace_back(str(at(a, i), 1));
    return r;
}
}   // namespace l2

// M4 B5g2: CREATE TABLE, its AS, PARTITION OF and MATERIALIZED VIEW forms (lib/ir/l3.logos's
// TableStmt); its query the item's (statement_query). The accessors are the ast::Stmt fields they
// replace; lists come by value (expressions keeping the item's document): keep them in a
// local.
class CreateTableRef {
public:
    CreateTableRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("a CreateTableRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    ast::Pos name_pos() const noexcept { return l2::num<uint32_t>(m_, 3, 0); }
    bool if_not_exists() const noexcept { return l2::has(m_, 4); }
    bool temp() const noexcept { return l2::has(m_, 5); }
    bool unlogged() const noexcept { return l2::has(m_, 6); }
    char on_commit() const noexcept { return char(l2::num<uint8_t>(m_, 7, 0)); }
    std::vector<std::pair<std::string, std::string>> reloptions() const { mine(); return l2::params_value(l2::seq(m_, 8)); }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 9, 0); }
    std::vector<std::string> names() const { return NameRefs(l2::seq(m_, 10)).strings(); }
    TextRef exec_name() const noexcept { return l2::str(m_, 11); }
    std::vector<ExprH> args() const { mine(); return l2::exprs_value(l2::seq(m_, 12), *doc_); }
    bool no_data() const noexcept { return l2::has(m_, 13); }
    bool matview() const noexcept { return l2::has(m_, 14); }
    std::shared_ptr<ast::PartSpecDef> part_spec() const
    {
        return l2::has(m_, 15) ? l2::part_spec_value(l2::child(m_, 15), *doc_) : nullptr;
    }
    bool has_part_bound() const noexcept { return l2::has(m_, 19); }   // PARTITION OF
    TextRef part_parent_schema() const noexcept { return l2::str(m_, 16); }
    TextRef part_parent() const noexcept { return l2::str(m_, 17); }
    ast::Pos part_parent_pos() const noexcept { return l2::num<uint32_t>(m_, 18, 0); }
    std::shared_ptr<ast::PartBoundDef> part_bound() const
    {
        return l2::has(m_, 19) ? l2::part_bound_value(l2::child(m_, 19), *doc_) : nullptr;
    }
    std::vector<ast::ColumnDef> columns() const { mine(); return l2::columns_value(l2::seq(m_, 20), *doc_); }
    std::vector<ast::TableLike> likes() const
    {
        mine();
        const auto a = l2::seq(m_, 21);
        std::vector<ast::TableLike> r;
        for (size_t i = 0; i < size_t(a.size()); i++) r.push_back(l2::like_value(l2::at(a, i)));
        return r;
    }
    // The unique keys (the primary key first when has_pk), their names (empty: the
    // default) and INCLUDE columns (empty: none), parallel.
    std::vector<std::vector<std::string>> unique_keys() const { return key_part(22, 2); }
    std::vector<std::string> key_names() const
    {
        mine();
        const auto a = l2::seq(m_, 22);
        std::vector<std::string> r;
        for (size_t i = 0; i < size_t(a.size()); i++) r.emplace_back(l2::str(l2::at(a, i), 1));
        return r;
    }
    std::vector<std::vector<std::string>> key_includes() const { return key_part(22, 3); }
    std::vector<std::pair<std::string, std::vector<std::string>>> dup_keys() const
    {
        mine();
        const auto a = l2::seq(m_, 23);
        std::vector<std::pair<std::string, std::vector<std::string>>> r;
        for (size_t i = 0; i < size_t(a.size()); i++) {
            r.emplace_back(std::string(l2::str(l2::at(a, i), 1)), NameRefs(l2::seq(l2::at(a, i), 2)).strings());
        }
        return r;
    }
    std::vector<std::vector<std::string>> dup_key_includes() const { return key_part(23, 3); }
    std::vector<ast::FkDef> fkeys() const { mine(); return l2::fks_value(l2::seq(m_, 24)); }
    std::vector<ast::CheckDef> checks() const { mine(); return l2::checks_value(l2::seq(m_, 25), *doc_); }
    bool has_pk() const noexcept { return l2::has(m_, 26); }
    bool multiple_pk() const noexcept { return l2::has(m_, 27); }
    ast::Pos multiple_pk_pos() const noexcept { return l2::num<uint32_t>(m_, 28, 0); }

private:
    void mine() const noexcept { assert(m_.schema_type_code() == l2::code::TableStmt && "a CreateTableRef reads a TableStmt item"); }
    std::vector<std::vector<std::string>> key_part(uint8_t list, uint8_t k) const
    {
        mine();
        const auto a = l2::seq(m_, list);
        std::vector<std::vector<std::string>> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) r[i] = NameRefs(l2::seq(l2::at(a, i), k)).strings();
        return r;
    }
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};

// M4 B5g3: an ALTER TABLE's action (lib/ir/l3.logos's AlterStmt); several actions an ALTER
// TABLE each, the first's statements (statements_of, B6d) the rest. The accessors are the
// ast::Stmt fields they replace; lists come by value (expressions keeping the item's
// document): keep them in a local.
class AlterRef {
public:
    AlterRef(const ast::Stmt& s) noexcept: m_(s.item.m), doc_(&s.item.doc) {}   // implicit: a statement's reading
    void operator&() const = delete("an AlterRef is read, not kept");

    TextRef name() const noexcept { return l2::str(m_, 1); }
    TextRef schema() const noexcept { return l2::str(m_, 2); }
    bool if_exists() const noexcept { return l2::has(m_, 3); }
    bool only() const noexcept { return l2::has(m_, 4); }
    bool matview() const noexcept { return l2::has(m_, 5); }
    TextRef alter_op() const noexcept { return l2::str(m_, 6); }
    TextRef alter_text() const noexcept { return l2::str(m_, 7); }
    TextRef part_child_schema() const noexcept { return l2::str(m_, 8); }
    TextRef part_child() const noexcept { return l2::str(m_, 9); }
    std::shared_ptr<ast::PartBoundDef> part_bound() const
    {
        return l2::has(m_, 10) ? l2::part_bound_value(l2::child(m_, 10), *doc_) : nullptr;
    }
    TextRef part_detach() const noexcept { return l2::str(m_, 11); }
    bool column_if() const noexcept { return l2::has(m_, 12); }
    std::vector<ast::ColumnDef> columns() const { mine(); return l2::columns_value(l2::seq(m_, 13), *doc_); }
    std::vector<std::vector<std::string>> unique_keys() const { mine(); return l2::key_lists_value(l2::seq(m_, 14), 2); }
    std::vector<std::string> key_names() const { mine(); return l2::key_names_value(l2::seq(m_, 14)); }
    std::vector<std::vector<std::string>> key_includes() const { mine(); return l2::key_lists_value(l2::seq(m_, 14), 3); }
    std::vector<ast::CheckDef> checks() const { mine(); return l2::checks_value(l2::seq(m_, 15), *doc_); }
    bool has_pk() const noexcept { return l2::has(m_, 16); }
    std::vector<ast::FkDef> fkeys() const { mine(); return l2::fks_value(l2::seq(m_, 17)); }
    TextRef constraint_text() const noexcept { return l2::str(m_, 18); }
    bool not_valid() const noexcept { return l2::has(m_, 19); }
    TextRef column() const noexcept { return l2::str(m_, 20); }
    bool cascade() const noexcept { return l2::has(m_, 21); }
    TextRef target() const noexcept { return l2::str(m_, 22); }
    std::vector<std::pair<std::string, std::string>> reloptions() const { mine(); return l2::params_value(l2::seq(m_, 23)); }
    ast::Pos reloptions_pos() const noexcept { return l2::num<uint32_t>(m_, 24, 0); }
    ast::Pos column_pos() const noexcept { return l2::num<uint32_t>(m_, 25, 0); }
    ast::Pos type_pos() const noexcept { return l2::num<uint32_t>(m_, 26, 0); }
    ExprH using_expr() const { return ExprH::l2(*doc_, l2::held(m_, 27).ref()); }
    ExprH default_() const { return ExprH::l2(*doc_, l2::held(m_, 28).ref()); }
    char identity() const noexcept { return char(l2::num<uint8_t>(m_, 29, 0)); }
    std::vector<ast::SeqOpt> seq() const { mine(); return l2::seq_opts_value(l2::seq(m_, 30)); }

private:
    void mine() const noexcept { assert(m_.schema_type_code() == l2::code::AlterStmt && "an AlterRef reads an AlterStmt item"); }
    l2::Map m_;
    const std::shared_ptr<const void>* doc_;   // the statement's item's: its expressions keep it
};


// B5g3: an ALTER TABLE action with its fields read from its item, the item dropped: for the
// code that changes an action (a constraint's name chosen); L2Writer's seal_alter writes
// it again. Its expressions keep the item's document.
inline ast::Draft alter_unsealed(const ast::Stmt& s)
{
    const AlterRef a(s);
    ast::Draft r;
    static_cast<ast::Stmt&>(r) = s;
    r.item = {};
    r.name = a.name();
    r.schema = a.schema();
    r.if_exists = a.if_exists();
    r.only = a.only();
    r.matview = a.matview();
    r.alter_op = a.alter_op();
    r.alter_text = a.alter_text();
    r.part_child_schema = a.part_child_schema();
    r.part_child = a.part_child();
    r.part_bound = a.part_bound();
    r.part_detach = a.part_detach();
    r.column_if = a.column_if();
    r.columns = a.columns();
    r.unique_keys = a.unique_keys();
    r.key_names = a.key_names();
    r.key_includes = a.key_includes();
    r.checks = a.checks();
    r.has_pk = a.has_pk();
    r.fkeys = a.fkeys();
    r.constraint_text = a.constraint_text();
    r.not_valid = a.not_valid();
    r.column = a.column();
    r.cascade = a.cascade();
    r.target = a.target();
    r.reloptions = a.reloptions();
    r.reloptions_pos = a.reloptions_pos();
    r.column_pos = a.column_pos();
    r.type_pos = a.type_pos();
    r.using_expr = a.using_expr();
    r.default_ = a.default_();
    r.identity = a.identity();
    r.seq = a.seq();
    return r;
}

}   // namespace memoria::sql
