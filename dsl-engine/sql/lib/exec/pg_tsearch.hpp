// Full text search (docs/sql-fts-extensions-design.md, FTS1): tsvector and
// tsquery, PostgreSQL 19.0's sources ported (pg_tsearch_port.cpp), on the
// engine's values. A value's bytes (Value::s) are PostgreSQL's image of it
// without the varlena header (TSVectorData, TSQueryData from `size` on).
#pragma once

#include "../core/signatures.hpp"
#include "exec.hpp"
#include "../types/tsearch_types.hpp"
#include "gin.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::tsearch {

// Fn::ts_fn: the signature's function of its arguments, none NULL.
Expected<Value> call(int sig, std::span<const Value> args, Ctx& ctx);

// unnest(tsvector)'s rows (unnest_columns).
Expected<std::vector<std::vector<Value>>> unnest_rows(const Value& v, Ctx& ctx);

// A set-returning function's rows (an argument NULL: none).
Expected<std::vector<std::vector<Value>>> srf_rows(Srf f, std::span<const Value> args, Ctx& ctx);

// FTS2: tsvector_update_trigger's: the configuration named by a qualified
// name (22023 unqualified, 42704 none), the tsvector of the texts parsed
// one after another (parsetext into one ParsedText, make_tsvector).
Expected<uint32_t> trigger_config(std::string_view name, const Objects* objs);

// FTS3: a dictionary's option as written: its value's kind (Stmt's
// option_kinds: 's', 'n', 'q', 'i', 'f', 'k'; a DefElem's String, Integer,
// Float node).
struct DefOption {
    std::string name;
    std::string value;
    char kind{};
};
// A DefOption kept in a dictionary's definition: an integer literal outside
// int4 a Float, as PostgreSQL's NumericOnly makes it.
DictOption dict_option(const DefOption& o);
// verify_dictoptions: the template's init run on the options (its errors
// the options'); a template without init takes none.
Expected<void> verify_dict_options(uint32_t tmpl, std::span<const DefOption> opts, Ctx& ctx);
Expected<Value> tsvector_of_texts(uint32_t cfg, std::span<const std::string_view> texts, Ctx& ctx);

// FTS4: GIN's tsvector_ops and tsquery_ops (gin.hpp). A lexeme an entry, a
// long one its first MaxLexemeEntry bytes (the rows rechecked: a prefix's
// range finds it still); a tsvector's lexemes, a tsquery's operands' (sorted,
// distinct); `@@`'s query: its tree of the lexemes a match requires
// (tsquery_requires_match's: a NOT requires none, an OR all of its sides),
// a prefix `:*` its entries' range; none required: the scan; no item: none.
inline constexpr size_t MaxLexemeEntry = 1717;
std::vector<std::string> gin_vector_entries(std::string_view image);
std::vector<std::string> gin_query_lexemes(std::string_view image);
GinQuery gin_match_query(std::string_view image);

// ts_rewrite(query, select): the rows' (target, substitute) pairs applied as
// tsquery_rewrite_query's loop (the query run by the caller).
Expected<Value> rewrite_pairs(const Value& query, std::span<const std::pair<Value, Value>> pairs, Ctx& ctx);

}
