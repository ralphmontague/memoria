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

// sql-core (docs/sql-l4-design.md, L4): L4, the logical algebra between the binder and the
// engines (lib/ir/l4.logos), its verifier and its printer. No engine's types: a document's
// environment (literals' values, tables, functions) is the engine's, and the printer names
// what it holds by the caller's functions.

#pragma once

#include "../types/sql_types.hpp"
#include "../ir/l4_ir.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace memoria::sql::l4 {

namespace ir = ::memoria::sql::ir::l4;

// A column's type in a document (`types`, a scalar's `ty`): id | elem << 8 | coll << 16 |
// mod << 32.
constexpr int64_t pack(SqlType t) noexcept
{
    return int64_t(uint64_t(uint8_t(t.id)) | uint64_t(uint8_t(t.elem)) << 8 | uint64_t(t.coll) << 16 | uint64_t(uint32_t(t.mod)) << 32);
}

constexpr SqlType unpack(int64_t v) noexcept
{
    const uint64_t u = uint64_t(v);
    SqlType t{TypeId(uint8_t(u)), int32_t(uint32_t(u >> 32)), TypeId(uint8_t(u >> 8))};
    t.coll = uint16_t(u >> 16);
    return t;
}

// The type without its collation (SqlType's `==`: a column's collation is not its type's
// identity).
constexpr int64_t identity(int64_t ty) noexcept { return int64_t(uint64_t(ty) & ~(uint64_t(0xffff) << 16)); }

// A relation's columns (its `types`' size).
size_t width(ir::Rel::Ref r) noexcept;
// A scalar's type.
int64_t type_of(ir::Scalar::Ref s) noexcept;

// The verifier (L2): a document's structure against L4's rules (the module's README is
// docs/sql-l4-design.md, L2):
//   - a relation's `names`, `origins`, `cexp` as many as its `types`;
//   - a column's type: a relation that keeps its input's columns has its input's types (a
//     collation aside), one that appends keeps them first, a `Map` has its scalars' types;
//   - a `Col(i)` within its row: its relation's input's (a join's: the inputs' side by side;
//     an access path's keys: no row, or the left row of a `bind` join);
//   - an `Outer(i)` within an `Apply`'s or a `Sub`'s correlation frame;
//   - a `Get(work)` of a binding in scope (a statement's snapshot, < 0, aside), as wide as it;
//   - a `LetRec` binding's merge `set` or `bag` (`lattice` refused: A8);
//   - a binding without a step read by the bindings after it and the body alone;
//   - no cycle (a document is a DAG; recursion is `LetRec`'s, by `work`).
// A violation is XX000 "L4: <what> (at <path>)", the path the fields from the root. Run
// between passes in builds with assertions and in the tests.
Expected<void> verify(ir::Rel::Ref r);
Expected<void> verify(ir::Result::Ref r);

// What the printer cannot know: the environment's objects' texts (none given: "v3", "t3",
// a built-in function's number).
struct Names {
    std::function<std::string(uint32_t)> value;      // a Lit's value, as SQL
    std::function<std::string(uint32_t)> func;       // a built-in function's (Call's `func`)
    std::function<std::string(uint32_t)> ufn;        // a user function's
    std::function<std::string(uint32_t)> table;      // a Get's table
    std::function<std::string(uint32_t)> ext;        // a Get's external relation
    std::function<std::string(uint32_t)> agg;        // an aggregate's function's number
    std::function<std::string(SqlType)> type;        // a type (none: type_name)
};

// The printer (L2): a stable text, a line a relation, its inputs indented under it, a
// subquery's relation after its user's line as `@k:`; a node two parents name printed once,
// `#k=`, then named `#k`.
std::string print(ir::Rel::Ref r, const Names& n = {});
std::string print(ir::Result::Ref r, const Names& n = {});
// A scalar on a line, its subqueries' relations under it.
std::string print(ir::Scalar::Ref s, const Names& n = {});

}   // namespace memoria::sql::l4
