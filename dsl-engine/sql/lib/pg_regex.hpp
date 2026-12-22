// PostgreSQL's regular expressions, ported (docs/sql-regex-design.md):
// regexp.c's SQL functions (sql-exec), over lib/types/pg_regex_core.hpp.
#pragma once

#include "exec/exec.hpp"
#include "types/pg_regex_core.hpp"

#include <span>
#include <vector>

namespace memoria::sql::pgre {

// regexp.c's functions (R2) of their arguments, none NULL: regexp_match,
// regexp_replace (its 4th argument flags or a start, by its type),
// regexp_split_to_array, regexp_like, regexp_count, regexp_instr, regexp_substr.
Expected<Value> call(Fn fn, std::span<const Value> args, Ctx& ctx);
// regexp_matches' rows: a text[] each.
Expected<std::vector<std::vector<Value>>> matches_rows(std::span<const Value> args, Ctx& ctx);

}   // namespace memoria::sql::pgre
