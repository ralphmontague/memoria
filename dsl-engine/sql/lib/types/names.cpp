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

// PostgreSQL's identifiers: a qualified name's parts, a name quoted as quote_ident quotes it.

#include "sql_types.hpp"

#include <algorithm>

namespace memoria::sql {

// A qualified name's parts as PostgreSQL's identifiers: split at dots outside
// quotes, unquoted parts in lower case.
std::vector<std::string> name_parts(std::string_view text)
{
    std::vector<std::string> parts(1);
    bool quoted = false;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '"') {
            if (quoted && i + 1 < text.size() && text[i + 1] == '"') {
                parts.back() += '"';
                i++;
            }
            else {
                quoted = !quoted;
            }
        }
        else if (c == '.' && !quoted) {
            parts.emplace_back();
        }
        else {
            parts.back() += quoted ? c : char(std::tolower(uint8_t(c)));
        }
    }
    return parts;
}

// quote_ident's: a name that is not a plain lower-case word, or a keyword that
// is not unreserved, quoted (PostgreSQL 19's list; Q-R36: by this grammar's,
// 90 words differed).
std::string quote_ident_text(std::string_view s)
{
    static constexpr std::string_view quoted[] = {
                "all", "analyse", "analyze", "and", "any", "array", "as", "asc", "asymmetric",
                "authorization", "between", "bigint", "binary", "bit", "boolean", "both", "case",
                "cast", "char", "character", "check", "coalesce", "collate", "collation", "column",
                "concurrently", "constraint", "create", "cross", "current_catalog", "current_date",
                "current_role", "current_schema", "current_time", "current_timestamp",
                "current_user", "dec", "decimal", "default", "deferrable", "desc", "distinct", "do",
                "else", "end", "except", "exists", "extract", "false", "fetch", "float", "for",
                "foreign", "freeze", "from", "full", "grant", "greatest", "group", "grouping",
                "having", "ilike", "in", "initially", "inner", "inout", "int", "integer",
                "intersect", "interval", "into", "is", "isnull", "join", "json", "json_array",
                "json_arrayagg", "json_exists", "json_object", "json_objectagg", "json_query",
                "json_scalar", "json_serialize", "json_table", "json_value", "lateral", "leading",
                "least", "left", "like", "limit", "localtime", "localtimestamp", "merge_action",
                "national", "natural", "nchar", "none", "normalize", "not", "notnull", "null",
                "nullif", "numeric", "offset", "on", "only", "or", "order", "out", "outer",
                "overlaps", "overlay", "placing", "position", "precision", "primary", "real",
                "references", "returning", "right", "row", "select", "session_user", "setof",
                "similar", "smallint", "some", "substring", "symmetric", "system_user", "table",
                "tablesample", "then", "time", "timestamp", "to", "trailing", "treat", "trim",
                "true", "union", "unique", "user", "using", "values", "varchar", "variadic",
                "verbose", "when", "where", "window", "with", "xmlattributes", "xmlconcat",
                "xmlelement", "xmlexists", "xmlforest", "xmlnamespaces", "xmlparse", "xmlpi",
                "xmlroot", "xmlserialize", "xmltable"};
    std::string q = sql_ident(s);
    if (q.size() == s.size() && std::ranges::binary_search(quoted, s)) q = "\"" + q + "\"";
    return q;
}

}   // namespace memoria::sql
