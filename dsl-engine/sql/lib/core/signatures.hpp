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

// The built-in functions' signatures (docs/sql-l4-design.md, S4c): what the binder knows of a
// call the row engine evaluates: its arguments' and its result's types, a set's columns.

#pragma once

#include "vocab.hpp"

#include <memoria/sql/record.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

// PostgreSQL's implicit casts (pg_cast's castcontext 'i'), and the binary coercions among the
// string types; whether the type is its category's preferred one.
bool implicit_cast(SqlType from, SqlType to) noexcept;
bool preferred_type(TypeId t) noexcept;

// The columns of aclexplode(aclitem[]) (CL7) and pg_options_to_table(text[]) (PB5).
std::vector<RecordField> aclexplode_columns();
std::vector<RecordField> options_table_columns();

// A function that a step of an actor may not call: it gives another value when the step is made again, or does something outside of the
// step's transaction (docs/reeve-actors-design.md, 3). Its name in lower case, without a schema.
enum class InStep: uint8_t { fine, chance, outside };
InStep in_step(std::string_view name) noexcept;

// PB1: json_to_record 0, jsonb_ +1, _recordset +2, json_populate_ +4; -1: another name.
int json_record_fn(std::string_view name) noexcept;
std::string_view json_record_fn_name(int code) noexcept;

// PostgreSQL's name of the function a JsonSrf is for the type (errors).
std::string_view json_srf_name(JsonSrf fn, TypeId t) noexcept;

// The set-returning function of a name, and whether it is jsonb's.
std::optional<std::pair<JsonSrf, bool>> json_srf_of(std::string_view name) noexcept;

// Its rows' columns, PostgreSQL's names (a function of one column: its own name).
std::vector<RecordField> json_srf_columns(JsonSrf fn, SqlType jt);

namespace tsearch {

// A function of PostgreSQL's over tsvector and tsquery (Fn::ts_fn, args[0]
// the signature's index): `args` its arguments after the index.
struct Signature {
    std::string_view name;
    // The arguments' kinds: v tsvector, q tsquery, t text, c "char", T text[],
    // C "char"[], f float4[], i int4, s cstring (text), g regconfig, d
    // regdictionary, j json, J jsonb; the result's the same and b boolean,
    // r float4.
    std::string_view args;
    char result;
};
std::span<const Signature> signatures();
SqlType kind_type(char kind);
// The signatures of `name` (none: not one of them).
std::vector<int> signatures_of(std::string_view name);

// FTS4: pg_proc's provolatile 'i' (an index expression's, a generated
// column's): not the forms that read default_text_search_config (no
// regconfig first), get_current_ts_config, ts_rewrite by a query.
bool immutable(int sig) noexcept;

// The operators: a binary operator's signature of these argument types
// (-1: none), !! the unary's.
// FTS2: ts_match_tt (text @@ text) or ts_match_tq (text @@ tsquery).
int match_text_signature(bool text_text);
int operator_signature(std::string_view op, TypeId a, TypeId b);

// unnest(tsvector): its columns (lexeme text, positions int2[], weights text[]).
std::vector<RecordField> unnest_columns();

// FTS2: the set-returning functions of text search (unnest(tsvector) is
// FTS1's): ts_parse, ts_token_type, ts_debug, ts_stat.
enum class Srf: uint8_t { unnest, parse, token_type, debug, stat };
std::optional<Srf> srf_of(std::string_view name) noexcept;
// The arguments' types (to coerce to) of the given ones; nullopt: none fits.
std::optional<std::vector<SqlType>> srf_args(Srf f, std::span<const SqlType> given);
std::vector<RecordField> srf_columns(Srf f);

}   // namespace tsearch

namespace varbit {

// The functions of Fn::bit_fn (its first argument the Op): varbit.c's.
enum class Op: uint8_t {
    cat,              // bitcat: varbit || varbit -> varbit
    substr,           // bitsubstr(b, from, for) -> bit
    substr_no_len,    // bitsubstr_no_len(b, from) -> bit
    overlay,          // bitoverlay(b, placing, from, for) -> bit
    overlay_no_len,   // bitoverlay_no_len(b, placing, from) -> bit
    bit_count,        // bit_bit_count -> int8
    length,           // bitlength -> int4
    octet_length,     // bitoctetlength -> int4
    and_,             // bit_and -> bit
    or_,              // bit_or -> bit
    xor_,             // bitxor -> bit
    not_,             // bitnot -> bit
    cmp,              // bitcmp -> int4 (memcmp's value)
    shl,              // bitshiftleft(b, int4) -> bit
    shr,              // bitshiftright(b, int4) -> bit
    position,         // bitposition(b, sub) -> int4
    set_bit,          // bitsetbit(b, n, v) -> bit
    get_bit,          // bitgetbit(b, n) -> int4
};
// Its result's type.
SqlType result_type(Op op) noexcept;

}   // namespace varbit

}   // namespace memoria::sql
