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

namespace memoria::sql {

namespace l2 {
namespace code {
inline constexpr uint64_t Utility = 0x300000000005Cull, Named = 0x300000000005Dull, Grant = 0x3000000000060ull;
}
}   // namespace l2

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
// query and PREPARE's statement are the Stmt's (`query`, `inner`) until B6.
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

// M4 B5b: a statement on objects by name (lib/ir/l3.logos's Named): CREATE / DROP SCHEMA,
// sequences, databases, DROP TABLE / VIEW / INDEX, RENAME, ALTER ... OWNER, REFRESH,
// collations, extensions, text search, ALTER VIEW's options. Its accessors are the
// ast::Stmt fields they replace; a list of small structs (options) is read as their values.
// CREATE SCHEMA's elements and ALTER DATABASE's SET stay the Stmt's (`more`, `inner`).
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
        const auto a = l2::seq(m_, 26);
        std::vector<ast::SeqOpt> r(size_t(a.size()));
        for (size_t i = 0; i < r.size(); i++) {
            const l2::Map o = l2::at(a, i);
            auto& x = r[i];
            x.name = std::string(l2::str(o, 1));
            x.no = l2::has(o, 2);
            x.has_value = l2::has(o, 3);
            x.value = std::string(l2::str(o, 3));
            if (l2::has(o, 4)) x.type = l2::type_value(l2::child(o, 4));
            x.names = NameRefs(l2::seq(o, 5)).strings();
            x.pos = l2::num<uint32_t>(o, 40, 0);
        }
        return r;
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
// A function's signature as written (lib/ir/l3.logos's FnSig): DROP FUNCTION's, GRANT's,
// COMMENT's; an argument's DEFAULT an expression of the item's document.
inline ast::FnRef fn_ref_value(Map f)
{
    ast::FnRef r;
    r.schema = std::string(str(f, 1));
    r.name = std::string(str(f, 2));
    r.has_args = has(f, 3);
    const auto as = seq(f, 4);
    r.args.resize(size_t(as.size()));
    for (size_t i = 0; i < r.args.size(); i++) {
        const Map a = at(as, i);
        auto& x = r.args[i];
        x.mode = char(num<uint8_t>(a, 1, uint8_t('i')));
        x.mode_given = has(a, 2);
        x.name = std::string(str(a, 3));
        if (has(a, 4)) x.type = type_value(child(a, 4));
        x.type_schema = std::string(str(a, 5));
        x.def = held(a, 6);
        x.def_text = std::string(str(a, 7));
        x.type_pos = num<uint32_t>(a, 8, 0);
        x.pos = num<uint32_t>(a, 40, 0);
    }
    r.pos = num<uint32_t>(f, 40, 0);
    return r;
}
inline std::vector<ast::FnRef> fn_refs_value(logos::writ::ArrayRef fs)
{
    std::vector<ast::FnRef> r;
    r.reserve(size_t(fs.size()));
    for (size_t i = 0; i < size_t(fs.size()); i++) r.push_back(fn_ref_value(at(fs, i)));
    return r;
}
}   // namespace l2

// M4 B5c: roles and grants (lib/ir/l3.logos's Grant): CREATE / ALTER / DROP ROLE, GRANT and
// REVOKE of roles and privileges, ALTER DEFAULT PRIVILEGES (its GRANT the Stmt's `inner`),
// REASSIGN / DROP OWNED; ALTER ROLE ... SET's SET the `inner` too. The accessors are the
// ast::Stmt fields they replace; lists of small structs come by value: keep them in a local.
class GrantRef {
public:
    GrantRef(const ast::Stmt& s) noexcept: m_(s.item.m) {}   // implicit: a statement's reading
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
    std::vector<ast::FnRef> fn_refs() const { assert(m_.schema_type_code() == l2::code::Grant && "a GrantRef reads a Grant item"); return l2::fn_refs_value(l2::seq(m_, 14)); }

private:
    l2::Map m_;
};

}   // namespace memoria::sql
