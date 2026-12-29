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

#include "signatures.hpp"

#include <memoria/sql/types.hpp>

#include <algorithm>
#include <iterator>

namespace memoria::sql {

// PostgreSQL's implicit casts (pg_cast's castcontext 'i'), and the binary
// coercions among the string types.
bool implicit_cast(SqlType from, SqlType to) noexcept
{
    const TypeId a = from.id, b = to.id;
    if (a == TypeId::unknown) return true;
    if (a == b) {
        if (a == TypeId::array) return from.elem == to.elem;
        if (a == TypeId::record) return to.mod < 0 || from.mod == to.mod || from.mod < 0;
        return true;
    }
    auto rank = [](TypeId t) {
        switch (t) {
            case TypeId::int2: return 1;
            case TypeId::int4: return 2;
            case TypeId::int8: return 3;
            case TypeId::numeric: return 4;
            case TypeId::float4: return 5;
            case TypeId::float8: return 6;
            default: return 0;
        }
    };
    if (rank(a) && rank(b)) return rank(a) < rank(b);
    auto str = [](TypeId t) { return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name; };
    if (str(a) && str(b)) return true;
    if (a == TypeId::char_ && b == TypeId::text) return true;   // G9: "char" to text
    if (is_bitstring(a) && is_bitstring(b)) return true;        // PB3: bit <-> varbit (pg_cast's 'i')
    if (a == TypeId::date) return b == TypeId::timestamp || b == TypeId::timestamptz;
    if (a == TypeId::timestamp) return b == TypeId::timestamptz;
    if (a == TypeId::time) return b == TypeId::interval;
    if ((a == TypeId::int2 || a == TypeId::int4 || a == TypeId::int8) && (b == TypeId::oid || is_reg(b))) return true;
    if (a == TypeId::oid && is_reg(b)) return true;
    if (is_reg(a) && b == TypeId::oid) return true;
    return false;
}

// PostgreSQL's preferred types of the categories (float8 numeric's, text string's).
bool preferred_type(TypeId t) noexcept
{
    return t == TypeId::float8 || t == TypeId::text || t == TypeId::timestamptz || t == TypeId::interval || t == TypeId::oid
        || t == TypeId::boolean;
}

std::vector<RecordField> aclexplode_columns()
{
    return {{"grantor", SqlType{TypeId::oid}}, {"grantee", SqlType{TypeId::oid}}, {"privilege_type", SqlType{TypeId::text}},
            {"is_grantable", SqlType{TypeId::boolean}}};
}

std::vector<RecordField> options_table_columns()
{
    return {{"option_name", SqlType{TypeId::text}}, {"option_value", SqlType{TypeId::text}}};
}

namespace {
constexpr std::string_view json_record_names[] = {"json_to_record", "jsonb_to_record", "json_to_recordset", "jsonb_to_recordset",
                                                  "json_populate_record", "jsonb_populate_record", "json_populate_recordset",
                                                  "jsonb_populate_recordset"};
}

InStep in_step(std::string_view name) noexcept
{
    static constexpr std::string_view chance[] = {"random", "random_normal", "setseed", "gen_random_uuid", "uuidv4", "uuidv7", "uuid_generate_v4",
                                                  "gen_random_bytes", "array_shuffle", "array_sample"};
    static constexpr std::string_view outside[] = {"set_config", "nextval", "currval", "lastval", "setval", "pg_sleep", "pg_sleep_for", "pg_sleep_until", "pg_notify",
                                                   "pg_cancel_backend", "pg_terminate_backend", "pg_reload_conf", "pg_export_snapshot", "changes_of"};
    static constexpr std::string_view families[] = {"pg_advisory_", "pg_try_advisory_", "reeve_", "memoria_", "msql_", "lo_"};
    if (name == "reeve_rows") return InStep::fine;         // the rows of a relation that is a value, in the texts that Reeve itself writes
    if (std::ranges::contains(chance, name)) return InStep::chance;
    if (std::ranges::contains(outside, name) || std::ranges::any_of(families, [&](std::string_view f) { return name.starts_with(f); })) return InStep::outside;
    return InStep::fine;
}

int json_record_fn(std::string_view name) noexcept
{
    for (int i = 0; i < 8; i++) {
        if (json_record_names[i] == name) return i;
    }
    if (name == "reeve_rows") return 16;
    if (name == "reeve_state") return 48;
    return -1;    // changes_of has columns of its own (JrecChanges)
}

std::string_view json_record_fn_name(int code) noexcept
{
    return code == JrecChanges ? "changes_of" : code == 48 ? "reeve_state" : code == 16 ? "reeve_rows" : code >= 0 && code < 8 ? json_record_names[code] : std::string_view();
}

std::string_view json_srf_name(JsonSrf fn, TypeId t) noexcept
{
    const bool b = t == TypeId::jsonb;
    switch (fn) {
        case JsonSrf::each: return b ? "jsonb_each" : "json_each";
        case JsonSrf::each_text: return b ? "jsonb_each_text" : "json_each_text";
        case JsonSrf::object_keys: return b ? "jsonb_object_keys" : "json_object_keys";
        case JsonSrf::array_elements: return b ? "jsonb_array_elements" : "json_array_elements";
        case JsonSrf::array_elements_text: return b ? "jsonb_array_elements_text" : "json_array_elements_text";
        case JsonSrf::path_query: return "jsonb_path_query";
    }
    return "";
}

std::optional<std::pair<JsonSrf, bool>> json_srf_of(std::string_view name) noexcept
{
    if (name == "jsonb_path_query" || name == "jsonb_path_query_tz") return std::pair{JsonSrf::path_query, true};
    static constexpr JsonSrf all[] = {JsonSrf::each, JsonSrf::each_text, JsonSrf::object_keys, JsonSrf::array_elements,
                                      JsonSrf::array_elements_text};
    for (const JsonSrf f: all) {
        if (name == json_srf_name(f, TypeId::json)) return std::pair{f, false};
        if (name == json_srf_name(f, TypeId::jsonb)) return std::pair{f, true};
    }
    return std::nullopt;
}

std::vector<RecordField> json_srf_columns(JsonSrf fn, SqlType jt)
{
    const SqlType text{TypeId::text};
    switch (fn) {
        case JsonSrf::each: return {{"key", text}, {"value", jt}};
        case JsonSrf::each_text: return {{"key", text}, {"value", text}};
        case JsonSrf::object_keys: return {{std::string(json_srf_name(fn, jt.id)), text}};
        case JsonSrf::array_elements: return {{"value", jt}};
        case JsonSrf::array_elements_text: return {{"value", text}};
        case JsonSrf::path_query: return {{"jsonb_path_query", jt}};
    }
    return {};
}

namespace tsearch {

namespace {

constexpr Signature Signatures[] = {
#define TS(name, args, result, fn) {name, args, result},
#include "tsearch_signatures.inc"
#undef TS
};

int index_of(std::string_view name, std::string_view args)
{
    for (size_t i = 0; i < std::size(Signatures); i++) {
        if (Signatures[i].name == name && Signatures[i].args == args) return int(i);
    }
    return -1;
}

bool oid_like(TypeId t) noexcept
{
    return t == TypeId::oid || t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8 || is_reg(t);
}

bool text_like(TypeId t) noexcept
{
    return t == TypeId::text || t == TypeId::varchar || t == TypeId::bpchar || t == TypeId::name || t == TypeId::unknown;
}

}   // namespace

std::span<const Signature> signatures() { return Signatures; }

SqlType kind_type(char kind)
{
    switch (kind) {
        case 'v': return SqlType{TypeId::tsvector};
        case 'q': return SqlType{TypeId::tsquery};
        case 't': case 's': return SqlType{TypeId::text};
        case 'c': return SqlType{TypeId::char_};
        case 'T': return SqlType::array_of(SqlType{TypeId::text});
        case 'C': return SqlType::array_of(SqlType{TypeId::char_});
        case 'f': return SqlType::array_of(SqlType{TypeId::float4});
        case 'i': return SqlType{TypeId::int4};
        case 'b': return SqlType{TypeId::boolean};
        case 'r': return SqlType{TypeId::float4};
        case 'g': return SqlType{TypeId::regconfig};
        case 'd': return SqlType{TypeId::regdictionary};
        case 'j': return SqlType{TypeId::json};
        case 'J': return SqlType{TypeId::jsonb};
        default: return SqlType{TypeId::unknown};
    }
}

std::vector<int> signatures_of(std::string_view name)
{
    std::vector<int> r;
    for (size_t i = 0; i < std::size(Signatures); i++) {
        if (Signatures[i].name == name) r.push_back(int(i));
    }
    return r;
}

bool immutable(int sig) noexcept
{
    const auto sigs = signatures();
    if (sig < 0 || size_t(sig) >= sigs.size()) return false;
    const Signature& s = sigs[size_t(sig)];
    const std::string_view n = s.name;
    if (n == "ts_match_tt" || n == "ts_match_tq" || n == "get_current_ts_config") return false;
    if (n == "ts_rewrite" && s.args == "qt") return false;
    const bool configured = !s.args.empty() && s.args[0] == 'g';
    if (!configured && (n == "to_tsvector" || n == "to_tsquery" || n == "plainto_tsquery" || n == "phraseto_tsquery"
                        || n == "websearch_to_tsquery" || n == "ts_headline" || n == "json_to_tsvector" || n == "jsonb_to_tsvector")) {
        return false;
    }
    return true;
}

int match_text_signature(bool text_text)
{
    return text_text ? index_of("ts_match_tt", "tt") : index_of("ts_match_tq", "tq");
}

int operator_signature(std::string_view op, TypeId a, TypeId b)
{
    const bool va = a == TypeId::tsvector, qa = a == TypeId::tsquery, vb = b == TypeId::tsvector, qb = b == TypeId::tsquery;
    if (op == "@@" || op == "@@@") {
        if (va && qb) return index_of("ts_match_vq", "vq");
        if (qa && vb) return index_of("ts_match_qv", "qv");
        return -1;
    }
    if (op == "||" && va && vb) return index_of("tsvector_concat", "vv");
    if (op == "!!" && qa && b == TypeId::unknown) return index_of("tsquery_not", "q");
    if (!qa || !qb) return -1;
    if (op == "||") return index_of("tsquery_or", "qq");
    if (op == "&&") return index_of("tsquery_and", "qq");
    if (op == "<->") return index_of("tsquery_phrase", "qq");
    if (op == "@>") return index_of("tsq_mcontains", "qq");
    if (op == "<@") return index_of("tsq_mcontained", "qq");
    return -1;
}

std::vector<RecordField> unnest_columns()
{
    return {{"lexeme", SqlType{TypeId::text}},
            {"positions", SqlType::array_of(SqlType{TypeId::int2})},
            {"weights", SqlType::array_of(SqlType{TypeId::text})}};
}

std::optional<Srf> srf_of(std::string_view name) noexcept
{
    if (name == "ts_parse") return Srf::parse;
    if (name == "ts_token_type") return Srf::token_type;
    if (name == "ts_debug") return Srf::debug;
    if (name == "ts_stat") return Srf::stat;
    return std::nullopt;
}

std::optional<std::vector<SqlType>> srf_args(Srf f, std::span<const SqlType> given)
{
    const SqlType text{TypeId::text}, oid{TypeId::oid};
    auto parser_type = [&](const SqlType& t) -> std::optional<SqlType> {
        if (oid_like(t.id)) return oid;
        if (text_like(t.id)) return text;
        return std::nullopt;
    };
    switch (f) {
        case Srf::token_type:
            if (given.size() != 1) return std::nullopt;
            if (auto p = parser_type(given[0])) return std::vector<SqlType>{*p};
            return std::nullopt;
        case Srf::parse:
            if (given.size() != 2 || !text_like(given[1].id)) return std::nullopt;
            if (auto p = parser_type(given[0])) return std::vector<SqlType>{*p, text};
            return std::nullopt;
        case Srf::debug:
            if (given.size() == 1 && text_like(given[0].id)) return std::vector<SqlType>{text};
            if (given.size() == 2 && (given[0].id == TypeId::regconfig || oid_like(given[0].id) || given[0].id == TypeId::unknown)
                && text_like(given[1].id)) {
                return std::vector<SqlType>{SqlType{TypeId::regconfig}, text};
            }
            return std::nullopt;
        case Srf::stat:
            if (given.empty() || given.size() > 2) return std::nullopt;
            for (const auto& t: given) {
                if (!text_like(t.id)) return std::nullopt;
            }
            return std::vector<SqlType>(given.size(), text);
        case Srf::unnest:
            if (given.size() == 1 && given[0].id == TypeId::tsvector) return std::vector<SqlType>{given[0]};
            return std::nullopt;
    }
    return std::nullopt;
}

std::vector<RecordField> srf_columns(Srf f)
{
    const SqlType text{TypeId::text}, int4{TypeId::int4};
    switch (f) {
        case Srf::unnest: return unnest_columns();
        case Srf::parse: return {{"tokid", int4}, {"token", text}};
        case Srf::token_type: return {{"tokid", int4}, {"alias", text}, {"description", text}};
        case Srf::debug:
            return {{"alias", text}, {"description", text}, {"token", text},
                    {"dictionaries", SqlType::array_of(SqlType{TypeId::regdictionary})}, {"dictionary", SqlType{TypeId::regdictionary}},
                    {"lexemes", SqlType::array_of(text)}};
        case Srf::stat: return {{"word", text}, {"ndoc", int4}, {"nentry", int4}};
    }
    return {};
}

}   // namespace tsearch

namespace varbit {

SqlType result_type(Op op) noexcept
{
    switch (op) {
        case Op::cat: return SqlType{TypeId::varbit};
        case Op::bit_count: return SqlType{TypeId::int8};
        case Op::length: case Op::octet_length: case Op::position: case Op::get_bit: case Op::cmp: return SqlType{TypeId::int4};
        default: return SqlType{TypeId::bit};
    }
}

}   // namespace varbit

}   // namespace memoria::sql
