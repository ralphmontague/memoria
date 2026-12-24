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

// M4 B6a (docs/sql-binder-writ-design.md): a parsed statement as its users name it, its
// kind and its handle, apart from the AST (ast::SK and ast::StmtP are these until B6e
// deletes ast.hpp).

// M4 B6e1 (docs/sql-binder-writ-design.md): what the readers' values are made of, apart
// from the AST: a place in a statement's text, a type's name as written, the kinds of an
// expression, a literal, a join, a set operation, a window frame and its bounds, a
// trigger's events, CREATE TABLE LIKE's options. `ast::` names them too until B6e4.

#pragma once

#include <cstdint>
#include <string>

namespace memoria::sql {

// A position in the statement's text: a byte offset.
using Pos = uint32_t;

// A type modifier not given (a scale may be negative: numeric(5, -2)).
inline constexpr int32_t NoMod = INT32_MIN;

struct TypeName {
    std::string name;   // lower case, words joined by one space ("double precision")
    int32_t m1{-1};       // -1: none
    int32_t m2{NoMod};
    Pos pos{};          // where it is written (0: unknown)
    // G15: a column's, a domain's COLLATE (its name as written; empty: none).
    std::string collation;
    Pos coll_pos{};
};

enum class EK: uint8_t {
    literal,      // lit, text
    column,       // qual (may be empty), name
    param,        // param ($1 or ?)
    unary,        // op ("-", "+", "not"), args[0]
    binary,       // op ("+", "||", "=", "and", ...), args[0..1]
    func,         // name, args, distinct, star (count(*))
    case_,        // args[0] the operand or null; whens: args[1..] pairs (when, then); else_
    cast,         // args[0], type
    is,           // args[0]; what: "null", "true", "false", "unknown", "distinct" (args[1]); negated
    between,      // args[0..2]; negated; symmetric
    in_list,      // args[0], args[1..]; negated
    in_query,     // args[0], query; negated; a quantified comparison: op (=, <, ...), text "any" or "all"
    like,         // args[0..1] (args[2] the escape); negated; op "like" or "ilike"
    exists,       // query
    subquery,     // query: a scalar subquery
    row,          // args: a row value, (a, b, ...) or ROW(...), compared or listed
    // docs/sql-pg-compat-design.md
    array,        // ARRAY[args...], or ARRAY(query)
    subscript,    // args[0][args[1]]; star: a slice args[0][args[1]:args[2]] (a bound null: open)
    any_array,    // args[0] op ANY | ALL (args[1], an array): op, text "any" or "all"
    field,        // args[0]'s field text: (expr).name (P2)
    collate,      // args[0] COLLATE text (a collation's name; its schema's dropped)
    default_,     // DEFAULT: an INSERT's VALUES item or an UPDATE's SET value, the column's default
    // SQL/JSON (J4.1): a constructor, json: its clauses, json->form (json, json_scalar,
    // json_serialize, json_object, json_array, json_objectagg, json_arrayagg; J4.2's
    // json_exists, json_value, json_query; format_json
    // the binder's own: args[0] as FORMAT JSON makes it); args its values (json_object's,
    // json_objectagg's keys and values alternating), query JSON_ARRAY(query)'s;
    // agg_order, filter, over the aggregates'
    json_ctor,
    // args[0] IS [NOT] JSON [json->form: value | scalar | array | object] [WITH UNIQUE KEYS]; negated
    is_json,
};

enum class Lit: uint8_t { null, integer, decimal, string, boolean, bitstr /* PB3: bit_in's input, b0101 or x1F */ };

enum class BoundKind: uint8_t { unbounded_preceding, preceding, current, following, unbounded_following };

enum class FrameMode: uint8_t { none, rows, range, groups };

enum class JoinKind: uint8_t { inner, cross, left, right, full };
// A FROM item's kind (B6e3b: ast::TableRef::K).
enum class RangeKind: uint8_t { table, subquery, join, function };

enum class SetOp: uint8_t { none, union_, intersect, except };

// F5: CREATE TRIGGER as written.
inline constexpr uint8_t TrigInsert = 1, TrigDelete = 2, TrigUpdate = 4, TrigTruncate = 8;

inline constexpr uint32_t LikeDefaults = 1, LikeConstraints = 2, LikeIndexes = 4, LikeIdentity = 8, LikeGenerated = 16;

}   // namespace memoria::sql
