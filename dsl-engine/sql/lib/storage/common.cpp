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

// The table model (docs/sql-architecture-design.md, M1): rows' documents, keys, the catalog's records.

#include "internal.hpp"

namespace memoria::sql {

namespace storage_impl {

CtrID ctr_id(uint64_t n)
{
    UID256 id(n, 0x5157, 0x5157, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

std::string fkparts_text(const ForeignKey& fk)
{
    std::string r;
    for (const auto& [rid, n]: fk.ref_parts) r += std::format("{}\x1f{}\x1e", rid, n);
    return r;
}

void apply_fkparts(ForeignKey& fk, std::string_view s)
{
    fk.ref_parts.clear();
    while (!s.empty()) {
        const size_t e = s.find('\x1e');
        const std::string_view item = s.substr(0, e);
        const size_t u = item.find('\x1f');
        if (u != std::string_view::npos) {
            uint64_t rid = 0;
            std::from_chars(item.data(), item.data() + u, rid);
            fk.ref_parts.emplace_back(rid, std::string(item.substr(u + 1)));
        }
        if (e == std::string_view::npos) break;
        s.remove_prefix(e + 1);
    }
}

ObjectComments comments_of_text(std::string_view s)
{
    ObjectComments r;
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (a != 1 || b == std::string_view::npos) continue;
        r[{rec[0], std::string(rec.substr(a + 1, b - a - 1))}] = std::string(rec.substr(b + 1));
    }
    return r;
}

// P1c2b: a table's keys' links as its catalog object keeps them (ObjDoc::keytree).
std::string keytree_text(const Table& t)
{
    std::string r;
    for (const auto& u: t.uniques) {
        if (u.index || (u.parent.empty() && !u.made_inh && !u.invalid)) continue;
        r += std::format("{}\x1f{}\x1f{}\x1e", u.name, u.parent, (u.made_inh ? 1 : 0) | (u.invalid ? 2 : 0));
    }
    for (const auto& c: t.cols) {
        if (c.nn_merged && c.not_null) r += std::format("{}\x1f\x1f4\x1e", c.nn_name);
    }
    return r;
}

void apply_keytree(Table& t, std::string_view s)
{
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (b == std::string_view::npos) continue;
        const std::string_view name = rec.substr(0, a);
        const int flags = b + 1 < rec.size() ? rec[b + 1] - '0' : 0;
        if (flags & 4) {   // a merged NOT NULL
            for (auto& c: t.cols) {
                if (c.not_null && c.nn_name == name) c.nn_merged = true;
            }
            continue;
        }
        for (auto& u: t.uniques) {
            if (u.index || u.name != name) continue;
            u.parent = std::string(rec.substr(a + 1, b - a - 1));
            u.made_inh = flags & 1;
            u.invalid = flags & 2;
        }
    }
}

// P1c2b: a table made again from its SQL keeps its keys' links (by name):
// those a caller set on `nt` stay.
void keep_keytree(Table& nt, const Table& old)
{
    if (nt.partition()) {
        for (auto& c: nt.cols) {
            if (c.nn_merged || !c.not_null) continue;
            const int o = old.find(c.name);
            if (o >= 0 && old.cols[size_t(o)].nn_merged && old.cols[size_t(o)].nn_name == c.nn_name) c.nn_merged = true;
        }
    }
    for (auto& u: nt.uniques) {
        if (u.index || !u.parent.empty() || u.made_inh || u.invalid) continue;
        for (const auto& x: old.uniques) {
            if (x.index || x.name != u.name) continue;
            if (nt.partition()) u.parent = x.parent;   // (DETACH: none)
            u.made_inh = x.made_inh;
            if (nt.part_spec) u.invalid = x.invalid;
        }
    }
}

std::string text_of_comments(const ObjectComments& c)
{
    std::string r;
    for (const auto& [k, v]: c) r += std::format("{}\x1f{}\x1f{}\x1e", k.first, k.second, v);
    return r;
}

// The system objects' OIDs: PostgreSQL's (its postgres database, pg_default,
// pg_catalog, public, information_schema).
uint32_t system_pg_oid(uint64_t rid)
{
    switch (rid) {
        case 1: return 5;
        case 2: return 1663;
        case 3: return 11;
        case 4: return 2200;
        case 5: return 13354;
        default: return 0;
    }
}

std::string name_key(uint64_t schema, char cls, std::string_view name) {
    return std::format("{}/{}/{}", schema, cls, name);
}
}   // namespace storage_impl

bool indexable(const Table& t, const std::vector<int>& cols)
{
    (void)t;
    return !cols.empty();
}
namespace storage_impl {

// The column a table is clustered by (T1, T-f): its primary key's when that
// is one column of an integer type; else -1 (a heap table). Keys of other
// types and of several columns keep a heap and an index: their RIDs would
// not be integers.
int cluster_column(const Table& t)
{
    // P1e: a partition's RIDs are tagged by its leaf (part_rid): never a key's.
    if (t.part_spec || t.partition()) return -1;
    if (t.uniques.empty() || !t.uniques[0].primary || t.uniques[0].cols.size() != 1) return -1;
    const int c = t.uniques[0].cols[0];
    return is_integer(t.cols[size_t(c)].type.id) ? c : -1;
}
}   // namespace storage_impl

int Table::find(std::string_view col) const noexcept
{
    for (size_t i = 0; i < cols.size(); i++) {
        if (cols[i].name == col) {
            return int(i);
        }
    }
    return -1;
}
namespace storage_impl {

thread_local const char* stack_top = nullptr;
thread_local const char* stack_low = nullptr;   // the stack's end plus StackReserve; null: unknown
// What stack_too_deep() compares with, one thread-local read on the hot path
// (X-R10: a second one, stack_low, cost 28 instructions a row of a probe in
// libmsql's dynamic TLS): the higher of stack_top - MaxStackDepth and
// stack_low; null outside a statement.
thread_local const char* stack_floor = nullptr;

void set_stack_bounds(const char* top, const char* low) noexcept
{
    stack_top = top;
    stack_low = low;
    if (!top) {
        stack_floor = nullptr;
        return;
    }
    const char* floor = uintptr_t(top) > MaxStackDepth ? top - MaxStackDepth : nullptr;
    stack_floor = low && low > floor ? low : floor;
}
// The thread's statement lock (P4) and the fiber holding it: a fiber that
// does not hold it waits at its outermost anchor (another fiber's statement
// may be suspended inside the store, its anchor still set).
thread_local fibers::mutex* statement_lock = nullptr;
thread_local fibers::fiber::id statement_owner{};
thread_local bool statement_held = false;   // a thread's main context has the default id

bool holds_statement_lock() noexcept
{
    return statement_held && statement_owner == fibers::this_fiber::get_id();
}

// The thread's lock, freed when the thread ends (X-R8: it was left, 32 bytes
// a thread, so a program of short-lived threads calling the C API leaked
// without bound). Made at the thread's first statement, after its fiber
// scheduler: destroyed before it.
struct StatementLockOwner {
    ~StatementLockOwner()
    {
        delete statement_lock;
        statement_lock = nullptr;
    }
};

fibers::mutex& the_statement_lock()
{
    if (!statement_lock) {
        thread_local StatementLockOwner owner;
        statement_lock = new fibers::mutex();
    }
    return *statement_lock;
}
}   // namespace storage_impl

StackAnchor::StackAnchor() noexcept
{
    if (!holds_statement_lock()) {
        the_statement_lock().lock();
        statement_owner = fibers::this_fiber::get_id();
        statement_held = true;
        locked_ = true;
    }
    prev_ = stack_top;
    prev_low_ = stack_low;
    if (!stack_top) {
        const auto* top = static_cast<const char*>(__builtin_frame_address(0));
        const auto* end = static_cast<const char*>(fibers::this_fiber::stack_limit());
        set_stack_bounds(top, !end ? nullptr : size_t(top - end) > StackReserve ? end + StackReserve : top);
    }
}

StackAnchor::~StackAnchor() noexcept
{
    set_stack_bounds(prev_, prev_low_);
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::StackSuspend() noexcept: saved_(stack_top), saved_low_(stack_low), locked_(holds_statement_lock())
{
    if (!locked_) {
        // H-R13: a fiber with no statement of its own (no anchor: a cluster's
        // operation run on its home thread by run_at): the thread's state is
        // another fiber's statement's, or none, not this fiber's to set aside. It
        // was cleared here and put back at the end, after that statement had
        // ended: the thread kept its stale stack bounds, and every later
        // statement there failed with 54001.
        foreign_ = true;
        return;
    }
    std::tie(session_, storage_) = session_scope_state();
    float_digits_ = extra_float_digits();
    ctype_utf8_ = default_ctype_collation() == CollCUtf8;
    public_visible_ = public_on_search_path();
    regex_ = pgre_raw::suspend_regex_state();
    set_stack_bounds(nullptr, nullptr);
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::~StackSuspend() noexcept
{
    if (foreign_) return;
    if (locked_) {
        the_statement_lock().lock();
        statement_owner = fibers::this_fiber::get_id();
        statement_held = true;
    }
    set_stack_bounds(saved_, saved_low_);   // another fiber's statement set its own meanwhile
    set_session_scope_state(session_, storage_);
    set_extra_float_digits(float_digits_);
    set_default_ctype_utf8(ctype_utf8_);
    set_public_on_search_path(public_visible_);
    pgre_raw::resume_regex_state(std::move(regex_));
}

bool stack_too_deep() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    // Below the floor; a frame on another fiber's stack above this one's is
    // not checked, as before (here > stack_top).
    return uintptr_t(here) < uintptr_t(stack_floor);
}
namespace storage_impl {

size_t stack_left() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    if (!stack_top || !stack_low || here > stack_top) return SIZE_MAX;
    return here > stack_low ? size_t(here - stack_low) : 0;
}
}   // namespace storage_impl

Unexpected stack_depth_error()
{
    // PostgreSQL's check_stack_depth's message (K-R7).
    return sql_error_detail_hint("54001", "stack depth limit exceeded", "",
                                 std::format("Increase the configuration parameter \"max_stack_depth\" (currently {}kB), after ensuring "
                                             "the platform's stack depth limit is adequate.", MaxStackDepth / 1024));
}

// A statement's stack while it is parsed (X-R10, measured with ulimit -s on
// msql, the deepest constructs: a parenthesis 24 kB a level, CASE ... END 49
// kB a level of three, the rest about 60 kB; build/asan 111 kB, 224 kB and
// 190 kB; a subquery 129 kB), with a margin.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr size_t ParseBaseStack = size_t(256) << 10;
constexpr size_t ParseLevelStack = size_t(160) << 10;
#else
constexpr size_t ParseBaseStack = size_t(96) << 10;
constexpr size_t ParseLevelStack = size_t(32) << 10;
#endif

Expected<void> check_nesting(std::string_view src)
{
    // The parser's recursion: a level a parenthesis, a bracket, a prefix
    // operator (NOT, unary + - ~) not followed yet by its operand.
    constexpr int MaxNesting = 200;
    // X-R10: CASE ... END nests without a parenthesis (3000 of them killed
    // the server), a level of two: the parser's frames for one are twice a
    // parenthesis' (measured, docs/system-review.md X-R10).
    int depth = 0, prefix = 0, worst = 0, cases = 0;
    bool operand_next = true;   // an operator now is a prefix one
    const size_t n = src.size();
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            int level = 0;
            while (i < n) {
                if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') { level++; i += 2; }
                else if (src[i] == '*' && i + 1 < n && src[i + 1] == '/') { level--; i += 2; if (level == 0) break; }
                else i++;
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            const bool escapes = c == '\'' && i > 0 && (src[i - 1] == 'E' || src[i - 1] == 'e');
            i++;
            while (i < n) {
                if (escapes && src[i] == '\\') { i += 2; continue; }
                if (src[i] == c) {
                    if (i + 1 < n && src[i + 1] == c) { i += 2; continue; }
                    break;
                }
                i++;
            }
            i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '$') {
            // A dollar quote: $tag$ ... $tag$ (a parameter $1 is an operand).
            size_t j = i + 1;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_')) j++;
            if (j < n && src[j] == '$' && !(j > i + 1 && std::isdigit(uint8_t(src[i + 1])))) {
                const std::string_view tag = src.substr(i, j - i + 1);
                const size_t end = src.find(tag, j + 1);
                i = end == std::string_view::npos ? n : end + tag.size();
                operand_next = false;
                prefix = 0;
                continue;
            }
            i = j;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '(' || c == '[') {
            depth++;
            operand_next = true;
            worst = std::max(worst, depth + prefix);
            i++;
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth > 0) depth--;
            operand_next = false;
            prefix = 0;
            i++;
            continue;
        }
        if (std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80) {
            size_t j = i;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_' || src[j] == '$' || uint8_t(src[j]) >= 0x80)) j++;
            std::string w(src.substr(i, j - i));
            for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
            i = j;
            if (w == "case") {
                depth += 2;
                cases++;
                worst = std::max(worst, depth + prefix);
                operand_next = true;
                continue;
            }
            if (w == "end" && cases > 0) {
                depth = std::max(0, depth - 2);
                cases--;
                operand_next = false;
                prefix = 0;
                continue;
            }
            if (w == "not" && operand_next) {
                prefix++;
                worst = std::max(worst, depth + prefix);
            }
            else if (w == "not" || w == "and" || w == "or" || w == "select" || w == "where" || w == "array" ||
                     w == "case" || w == "when" || w == "then" || w == "else" || w == "exists" || w == "in" ||
                     w == "is" || w == "like" || w == "between" || w == "from" || w == "on" || w == "having" ||
                     w == "by" || w == "values" || w == "set" || w == "return" || w == "as") {
                operand_next = true;
            }
            else {
                operand_next = false;
                prefix = 0;
            }
            continue;
        }
        if (std::isdigit(uint8_t(c)) || (c == '.' && i + 1 < n && std::isdigit(uint8_t(src[i + 1])))) {
            while (i < n && (std::isalnum(uint8_t(src[i])) || src[i] == '.' || src[i] == '_')) i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if ((c == '-' || c == '+' || c == '~' || c == '@') && operand_next) {
            prefix++;
            worst = std::max(worst, depth + prefix);
            i++;
            continue;
        }
        if (!std::isspace(uint8_t(c))) operand_next = true;
        if (c == ';') { depth = 0; prefix = 0; cases = 0; }
        i++;
        if (worst > MaxNesting) break;
    }
    if (worst > MaxNesting) {
        return sql_error_detail("54001", "stack depth limit exceeded",
                                std::format("The statement nests deeper than {} levels.", MaxNesting));
    }
    // The parser's recursion checks no stack (a generated parser): a level's
    // frames, measured on the deepest construct (CASE, per level of two), and
    // the stack left decide before it starts. A fiber's 8 MiB take about 200
    // levels; a thread's of 1 MiB about 30, and fail with this, not a crash.
    const size_t need = ParseBaseStack + size_t(worst) * ParseLevelStack;
    if (const size_t left = stack_left(); need > left) {
        return sql_error_detail("54001", "stack depth limit exceeded",
                                std::format("The statement nests {} levels: its parse needs about {} kB of stack, {} kB are left.",
                                            worst, need / 1024, left / 1024));
    }
    return {};
}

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
namespace storage_impl {

// A role this transaction read, dropped on the cluster's head by another
// session's committed DROP ROLE (CL3's check and its writes).
Unexpected role_dropped(uint64_t rid)
{
    return sql_error_detail("40001", "could not serialize access due to concurrent update",
                            std::format("A role this transaction refers to (RID {}) was dropped by another session.", rid));
}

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
}   // namespace storage_impl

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
namespace storage_impl {

Error error_of_fields(const Error& e, std::string_view query_field, std::string_view context, std::string_view tail,
                      std::optional<std::string> object = std::nullopt)
{
    const std::string detail = sql_detail(e), hint = sql_hint(e);
    if (!object) object = sql_field(e, ObjectMark);
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{}{}{}{}{}{}{}{}{}{}", sql_message(e), detail.empty() ? "" : DetailMark, detail,
                      hint.empty() ? "" : HintMark, hint, query_field.empty() ? "" : QueryMark, query_field,
                      context.empty() ? "" : ContextMark, context, object->empty() ? "" : ObjectMark, *object, tail);
}
}   // namespace storage_impl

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
}   // namespace storage_impl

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

// The part of a storage its sessions share (P1 step 2c,
// docs/msqld-parallelism-design.md): the store and its file, the committed
// catalog, the relations attached, the numbers given across sessions. A
// session (Impl) has its transaction's snapshot, its working catalog, its
// search path, temporary schema and savepoints.
// A version of the catalog (docs/msqld-parallelism-design.md, P2): what a
// statement binds against. Published, it is not changed (its tables' row
// estimates aside: Table::size_hint).
// CL7: the predefined roles as a catalog has them before its own (pg_monitor
// a member of pg_read_all_settings, pg_read_all_stats, pg_stat_scan_tables;
// pg_auth_members' OIDs PostgreSQL's).
const std::map<std::string, RoleP, std::less<>>& predefined_roles_map()
{
    static const auto m = [] {
        std::map<std::string, RoleP, std::less<>> r;
        for (const auto& p: PredefinedRoles) {
            auto x = std::make_shared<Role>();
            x->name = p.name;
            x->oid = predef_rid(p.oid);
            const uint32_t member_oid = p.oid == 3374 ? 6311 : p.oid == 3375 ? 6312 : p.oid == 3377 ? 6313 : 0;
            if (member_oid) x->members.push_back(Role::Member{.member = PgMonitor, .grantor = 0, .pg_oid = member_oid});
            r.emplace(std::string(p.name), RoleP(std::move(x)));
        }
        return r;
    }();
    return m;
}

std::string_view ts_kind_name(char kind)
{
    switch (kind) {
        case 'p': return "tsparser";
        case 't': return "tstemplate";
        case 'd': return "tsdict";
        default: return "tsconfig";
    }
}

char ts_kind_of(std::string_view name)
{
    if (name == "tsparser") return 'p';
    if (name == "tstemplate") return 't';
    if (name == "tsdict") return 'd';
    if (name == "tsconfig") return 'c';
    return 0;
}
}   // namespace memoria::sql

