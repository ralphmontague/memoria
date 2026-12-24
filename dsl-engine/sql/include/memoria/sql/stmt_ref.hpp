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
inline constexpr uint64_t Utility = 0x300000000005Cull;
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

}   // namespace memoria::sql
