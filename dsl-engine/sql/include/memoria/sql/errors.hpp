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

// SQL errors as the engine reports them: an error's text carries PostgreSQL's
// SQLSTATE and its fields (DETAIL, HINT, CONTEXT, the internal query, the
// object), and these read them back or make one.

#pragma once

#include <memoria/core/error.hpp>

#include <string>
#include <string_view>

namespace memoria::sql {

// The SQLSTATE of an engine's error ("XX000" when it has none).
std::string sqlstate(const Error& e);
// The error's message without its SQLSTATE (PostgreSQL's ErrorResponse 'M').
std::string sql_message(const Error& e);
// Its DETAIL (PostgreSQL's ErrorResponse 'D'); empty: none.
std::string sql_detail(const Error& e);
// Its CONTEXT (ErrorResponse 'W': where it happened, "JSON data, line 1: ..."); empty: none.
std::string sql_context(const Error& e);
// An error of a statement a function ran (PostgreSQL's internal query): its
// text and the place in it (1-based characters); empty, 0: none.
std::string sql_internal_query(const Error& e);
int sql_internal_position(const Error& e);
// An error of that SQLSTATE, message and DETAIL (a server's own errors too).
Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail);
// Its HINT (ErrorResponse 'H'); empty: none.
std::string sql_hint(const Error& e);
// The object an error is about (F14, docs/sql-pg-gaps-design.md G5):
// ErrorResponse's 's' SCHEMA NAME, 't' TABLE NAME, 'c' COLUMN NAME,
// 'n' CONSTRAINT NAME, 'd' DATA TYPE NAME, as PostgreSQL's errtable,
// errtablecol, errtableconstraint, errdatatype, errdomainconstraint set them;
// empty: none.
std::string sql_error_object(const Error& e, char field);
struct ErrorObject {
    std::string schema, table, column, constraint, datatype;
};
// The error with those fields (the empty ones: none).
Error with_object(Error&& e, const ErrorObject& o);
// The same with a CONTEXT, a HINT, or any of them (an empty one: none).
Unexpected sql_error_context(std::string_view state, std::string message, std::string_view detail, std::string_view context);
Unexpected sql_error_detail_hint(std::string_view state, std::string message, std::string_view detail, std::string_view hint);
Unexpected sql_error_fields(std::string_view state, std::string message, std::string_view detail, std::string_view hint,
                            std::string_view context);
// Where in the statement's text the error is: 1 + its byte offset in the text
// the statement was prepared from; 0 when it has no position
// (docs/sql-session-messages-design.md, S1).
int sql_position(const Error& e);
// PostgreSQL's ErrorResponse 'P' of the error of a statement at byte `offset`
// of `text` (a script's statement: its Stmt::pos): 1-based, in characters
// (UTF-8 code points) of `text`; 0 when the error has no position.
int pg_error_position(const Error& e, std::string_view text, size_t offset = 0);

}   // namespace memoria::sql
