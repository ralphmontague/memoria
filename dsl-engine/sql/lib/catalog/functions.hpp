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

// A user function's definition (docs/sql-functions-design.md): made of its CREATE, printed,
// specialized for a call, checked against the C++ functions registered.

#pragma once

#include "catalog.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace memoria::sql {

// PB1 (docs/sql-pgboss-design.md): RETURNS [SETOF] record without OUT
// parameters (its columns a call's column definition list's).
bool anonymous_record(const Function& f) noexcept;

// A table's row type, as a function's argument or result type: the table
// named (schema: empty for the search path's) and its schema's name.
struct RowTypeRef {
    std::shared_ptr<const Table> table;
    std::string schema_name;
};

using RowTypeLookup = std::function<std::optional<RowTypeRef> (std::string_view schema, std::string_view name)>;

// functions.cpp: CREATE FUNCTION's definition checked (PostgreSQL's errors);
// its canonical CREATE (`schema_name` empty: unqualified); one made from it.
Expected<std::shared_ptr<Function>> function_of_def(const Stmt& create, const RowTypeLookup& rows,
                                                   const TypeScope* scope = nullptr);

// A PL/pgSQL body parsed into `f.pl` (its syntax errors placed in the body).
Expected<void> function_compile(Function& f);

// A LANGUAGE c function's declaration against its registration (F-L8): 42883
// none, 42P13 a mismatch.
Expected<void> native_check(const Function& f);

std::string function_sql(const Function& f, std::string_view schema_name);
// The name of a table's row type in a function's SQL.
std::string rowtype_name(std::string_view schema, std::string_view table);

Expected<std::shared_ptr<Function>> function_of_sql(std::string_view sql, const RowTypeLookup& rows, const TypeScope* scope = nullptr);

// Its identity in its schema: name(input types).
std::string function_identity(const Function& f);

// F7 (docs/sql-functions-design.md 8.7): a pseudo-type's code (Function::Arg::poly);
// a polymorphic function specialized for a call's types.
char poly_code(std::string_view n);

std::shared_ptr<Function> specialize(const Function& f, SqlType elem, SqlType common, SqlType rng1 = {}, SqlType rng2 = {});

// pg_get_function_arguments's (names, defaults, OUT ones) and
// pg_get_function_identity_arguments's text; a message's "f(integer)".
// The name of a function's type (Arg::type_name, ret_name) as it is shown: a user's in public
// with its schema when the search path has not got it (format_type's).
std::string shown_type(const std::string& name);
// `shown`: a DEFAULT's text as it is shown (default_shown, lib/analyze/stored_names.hpp; null: as it is kept).
using DefaultShown = std::string (*)(const std::string& text);
std::string function_args_text(const Function& f, bool with_names, bool with_defaults, bool outs, DefaultShown shown = nullptr);

// pg_get_functiondef's text (`schema_name` its schema's).
// `sqlbody`: the SQL-standard body's text, printed from its tree (M3 Q7), else function_sqlbody's.
std::string function_definition(const Function& f, std::string_view schema_name, const std::string* sqlbody = nullptr, DefaultShown shown = nullptr);

// An SQL-standard body's text (RETURN expr, BEGIN ATOMIC ... END); empty for an AS body.
std::string function_sqlbody(const Function& f);

// An argument's type in DROP | ALTER FUNCTION's list: the type, a row type's table.
Expected<std::pair<SqlType, uint64_t>> function_arg_type(const TypeName& t, const RowTypeLookup& rows,
                                                         const TypeScope* scope = nullptr);

// External relations (tables::Relation): one as the catalog has it; the access pattern with
// nothing bound, or -1.
Expected<std::shared_ptr<External>> make_external(std::string name, std::shared_ptr<const tables::Relation> rel);
int32_t scan_pattern_of(const External& e);

}   // namespace memoria::sql
