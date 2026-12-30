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

// SQL errors: PostgreSQL's SQLSTATE and fields in an error's text.

#include "sql_types.hpp"

#include <memoria/fibers/fibers.hpp>

#include <format>

namespace memoria::sql {

Unexpected sql_error(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

// The fields after the message, each after its mark, in this order: the
// DETAIL, the HINT, the CONTEXT (F59), then the tail.
constexpr std::string_view DetailMark = "\nDETAIL:  ";
constexpr std::string_view HintMark = "\nHINT:  ";
constexpr std::string_view ContextMark = "\nCONTEXT:  ";
// "N:text": the internal query and its position (before the CONTEXT).
constexpr std::string_view QueryMark = "\nQUERY:  ";
// F14: the object's fields, last: each a letter ('s', 't', 'c', 'n', 'd') and
// its value, separated by \x1f.
constexpr std::string_view ObjectMark = "\nOBJECT:  ";

Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{} (SQLSTATE {})", message, DetailMark, detail, state);
}

Unexpected sql_error_fields(std::string_view state, std::string message, std::string_view detail, std::string_view hint,
                            std::string_view context)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{}{}{}{}{} (SQLSTATE {})", message, detail.empty() ? "" : DetailMark, detail,
                      hint.empty() ? "" : HintMark, hint, context.empty() ? "" : ContextMark, context, state);
}

Unexpected sql_error_context(std::string_view state, std::string message, std::string_view detail, std::string_view context)
{
    return sql_error_fields(state, std::move(message), detail, {}, context);
}

Unexpected sql_error_detail_hint(std::string_view state, std::string message, std::string_view detail, std::string_view hint)
{
    return sql_error_fields(state, std::move(message), detail, hint, {});
}

Unexpected sql_error_at(std::string_view state, std::string message, uint32_t pos)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {} at {})", message, state, pos);
}
namespace {


// An SQL error's tail: " (SQLSTATE XXXXX)" or " (SQLSTATE XXXXX at N)" at the
// end of its text.
struct SqlTail {
    size_t at = std::string::npos;   // where the tail starts
    std::string state;
    int position = 0;                // N + 1; 0: none
    bool unplaced = false;           // "at none": no position, and none to be added
};

SqlTail sql_tail(std::string_view text)
{
    SqlTail t;
    const auto at = text.rfind(" (SQLSTATE ");
    if (at == std::string_view::npos || at + 17 > text.size() || text.back() != ')') return t;
    const std::string_view rest = text.substr(at + 11, text.size() - at - 12);   // "XXXXX" or "XXXXX at N"
    if (rest.size() == 5) {
        t = SqlTail{at, std::string(rest), 0};
    }
    else if (rest.size() == 13 && rest.substr(5) == " at none") {
        t = SqlTail{at, std::string(rest.substr(0, 5)), 0, true};
    }
    else if (rest.size() > 9 && rest.substr(5, 4) == " at " &&
             rest.substr(9).find_first_not_of("0123456789") == std::string_view::npos) {
        t = SqlTail{at, std::string(rest.substr(0, 5)), int(std::stoul(std::string(rest.substr(9)))) + 1};
    }
    return t;
}

// The field after `mark` up to the next field or the tail; empty: none.
std::string sql_field(const Error& e, std::string_view mark)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return {};
    const auto f = text.find(mark);
    if (f == std::string::npos || f > t.at) return {};
    size_t end = t.at;
    for (auto m: {DetailMark, HintMark, QueryMark, ContextMark, ObjectMark}) {
        if (const auto n = text.find(m, f + mark.size()); n != std::string::npos && n < end) end = n;
    }
    return text.substr(f + mark.size(), end - f - mark.size());
}
}   // namespace

std::string sql_message(const Error& e)
{
    std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at != std::string::npos) {
        text.resize(t.at);
        for (auto m: {DetailMark, HintMark, QueryMark, ContextMark, ObjectMark}) {
            if (const auto d = text.find(m); d != std::string::npos) text.resize(d);
        }
    }
    return text;
}

std::string sql_detail(const Error& e) { return sql_field(e, DetailMark); }

std::string sql_error_object(const Error& e, char field)
{
    const std::string f = sql_field(e, ObjectMark);
    for (size_t i = 0; i < f.size();) {
        size_t end = f.find('\x1f', i);
        if (end == std::string::npos) end = f.size();
        if (f[i] == field) return f.substr(i + 1, end - i - 1);
        i = end + 1;
    }
    return {};
}
std::string sql_hint(const Error& e) { return sql_field(e, HintMark); }
std::string sql_context(const Error& e)
{
    // G5: an inlined SQL function's provisional lines (\x03...) are not shown.
    std::string c = sql_field(e, ContextMark);
    if (c.find('\x03') == std::string::npos) return c;
    std::string r;
    for (size_t i = 0; i <= c.size();) {
        size_t end = c.find('\n', i);
        if (end == std::string::npos) end = c.size();
        if (end > i && c[i] != '\x03') r += (r.empty() ? "" : "\n") + c.substr(i, end - i);
        i = end + 1;
    }
    return r;
}

std::string sql_context_raw(const Error& e) { return sql_field(e, ContextMark); }

std::string sql_internal_query(const Error& e)
{
    const std::string f = sql_field(e, QueryMark);
    const auto c = f.find(':');
    return c == std::string::npos ? std::string() : f.substr(c + 1);
}

int sql_internal_position(const Error& e)
{
    const std::string f = sql_field(e, QueryMark);
    return f.empty() ? 0 : std::atoi(f.c_str());
}

bool has_sqlstate(const Error& e)
{
    return sql_tail(to_string(e)).at != std::string::npos;
}

std::string sqlstate(const Error& e)
{
    const auto t = sql_tail(to_string(e));
    if (t.at != std::string::npos) return t.state;
    // A store's error (X-R7: a full disk at a commit was XX000): its code's
    // PostgreSQL class, as errcode_for_file_access and the checksums' have it.
    switch (error_code(e)) {
        case ErrorCode::OUT_OF_SPACE: return "53100";   // disk_full
        case ErrorCode::IO: return "58030";             // io_error
        case ErrorCode::CORRUPT_DATA: return "XX001";   // data_corrupted
        case ErrorCode::CONFLICT:                       // a store after a failed write (HS8): the disk's error, till it is opened again
            return to_string(e).contains("The store takes no writers") ? "58030" : "XX000";
        default: return "XX000";
    }
}

int sql_position(const Error& e)
{
    return sql_tail(to_string(e)).position;
}

int pg_error_position(const Error& e, std::string_view text, size_t offset)
{
    const int p = sql_position(e);
    if (p <= 0) return 0;
    const size_t end = std::min(text.size(), offset + size_t(p - 1));
    int chars = 1;
    for (size_t i = 0; i < end; i++) chars += (uint8_t(text[i]) & 0xC0) != 0x80;
    return chars;
}
namespace {

Error error_of_fields(const Error& e, std::string_view query_field, std::string_view context, std::string_view tail,
                      std::optional<std::string> object = std::nullopt)
{
    const std::string detail = sql_detail(e), hint = sql_hint(e);
    if (!object) object = sql_field(e, ObjectMark);
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{}{}{}{}{}{}{}{}{}{}", sql_message(e), detail.empty() ? "" : DetailMark, detail,
                      hint.empty() ? "" : HintMark, hint, query_field.empty() ? "" : QueryMark, query_field,
                      context.empty() ? "" : ContextMark, context, object->empty() ? "" : ObjectMark, *object, tail);
}
}   // namespace

Unexpected about(Unexpected&& e, const ErrorObject& o)
{
    return Unexpected(with_object(std::move(e.error()), o));
}

ErrorObject domain_object(std::string_view shown, std::string_view constraint)
{
    ErrorObject o;
    const auto dot = shown.find('.');
    o.schema = dot == std::string_view::npos ? "public" : std::string(shown.substr(0, dot));
    o.datatype = std::string(dot == std::string_view::npos ? shown : shown.substr(dot + 1));
    o.constraint = std::string(constraint);
    return o;
}

Error with_object(Error&& e, const ErrorObject& o)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return std::move(e);
    std::string f;
    auto add = [&](char k, const std::string& v) {
        if (v.empty()) return;
        if (!f.empty()) f += '\x1f';
        f += k;
        f += v;
    };
    add('s', o.schema);
    add('t', o.table);
    add('c', o.column);
    add('n', o.constraint);
    add('d', o.datatype);
    return error_of_fields(e, sql_field(e, QueryMark), sql_context(e), text.substr(t.at), std::move(f));
}

Error with_context_replaced(Error&& e, std::string_view context)
{
    return error_of_fields(e, sql_field(e, QueryMark), context, std::format(" (SQLSTATE {})", sqlstate(e)));
}

Error with_context(Error&& e, std::string_view context)
{
    const std::string own = sql_context(e);
    const std::string all = own.empty() ? std::string(context) : own + "\n" + std::string(context);
    return error_of_fields(e, sql_field(e, QueryMark), all, std::format(" (SQLSTATE {})", sqlstate(e)));
}

Error with_query(Error&& e, std::string_view query, int shift)
{
    const int p = sql_position(e);
    if (p <= 0 || !sql_field(e, QueryMark).empty()) return std::move(e);
    const size_t end = std::min(query.size(), size_t(std::max(0, p - 1 - shift)));
    int chars = 1;
    for (size_t i = 0; i < end; i++) chars += (uint8_t(query[i]) & 0xC0) != 0x80;
    return error_of_fields(e, std::format("{}:{}", chars, query), sql_context(e), std::format(" (SQLSTATE {} at none)", sqlstate(e)));
}

Error with_position(Error&& e, uint32_t pos)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.position || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at {})", text.substr(0, t.at), t.state, pos);
}

Error repositioned(Error&& e, uint32_t pos)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at {})", text.substr(0, t.at), t.state, pos);
}

Error placeless(Error&& e)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at none)", text.substr(0, t.at), t.state);
}

Error unplaced(Error&& e)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.position || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at none)", text.substr(0, t.at), t.state);
}

}   // namespace memoria::sql
