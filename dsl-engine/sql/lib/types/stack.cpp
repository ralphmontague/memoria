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

// A statement's stack: its bounds, the depth checks and the thread's statement lock.

#include "sql_types.hpp"

#include <memoria/fibers/fibers.hpp>

#include <array>
#include <format>

namespace memoria::sql {

namespace {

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
}   // namespace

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
namespace {

size_t stack_left() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    if (!stack_top || !stack_low || here > stack_top) return SIZE_MAX;
    return here > stack_low ? size_t(here - stack_low) : 0;
}
}   // namespace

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

namespace {

// The bytes' classes, as scan.l has them: a name's letters are the bytes past ASCII too.
enum : uint8_t { Space = 1, Letter = 2, Digit = 4, Dollar = 8 };

constexpr auto ByteClasses = [] {
    std::array<uint8_t, 256> r{};
    for (char c: {' ', '\t', '\n', '\v', '\f', '\r'}) r[uint8_t(c)] = Space;
    for (int c = 'a'; c <= 'z'; c++) r[size_t(c)] = r[size_t(c - 'a' + 'A')] = Letter;
    for (int c = 0x80; c <= 0xFF; c++) r[size_t(c)] = Letter;
    for (int c = '0'; c <= '9'; c++) r[size_t(c)] = Digit;
    r['_'] = Letter;
    r['$'] = Dollar;
    return r;
}();

constexpr bool is(char c, uint8_t classes) noexcept
{
    return (ByteClasses[uint8_t(c)] & classes) != 0;
}

// A word as a number, its case dropped; 0: longer than 8 bytes, no keyword here.
constexpr uint64_t word_of(std::string_view w) noexcept
{
    uint64_t r = 0;
    if (w.size() > sizeof(r)) return r;
    for (char c: w) r = r << 8 | uint8_t(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return r;
}

}   // namespace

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
        if (is(c, Space)) {
            i++;
            continue;
        }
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
        if (is(c, Letter)) {
            size_t j = i;
            while (j < n && is(src[j], Letter | Digit | Dollar)) j++;
            const uint64_t w = word_of(src.substr(i, j - i));
            i = j;
            switch (w) {
                case word_of("not"):
                    if (operand_next) {
                        prefix++;
                        worst = std::max(worst, depth + prefix);
                    }
                    operand_next = true;
                    break;
                case word_of("case"):
                    depth += 2;
                    cases++;
                    worst = std::max(worst, depth + prefix);
                    operand_next = true;
                    break;
                case word_of("and"): case word_of("or"): case word_of("select"): case word_of("where"):
                case word_of("array"): case word_of("when"): case word_of("then"): case word_of("else"):
                case word_of("exists"): case word_of("in"): case word_of("is"): case word_of("like"):
                case word_of("between"): case word_of("from"): case word_of("on"): case word_of("having"):
                case word_of("by"): case word_of("values"): case word_of("set"): case word_of("return"):
                case word_of("as"):
                    operand_next = true;
                    break;
                case word_of("end"):
                    if (cases > 0) {
                        depth = std::max(0, depth - 2);
                        cases--;
                    }
                    [[fallthrough]];
                default:
                    operand_next = false;
                    prefix = 0;
            }
            continue;
        }
        if (is(c, Digit) || (c == '.' && i + 1 < n && is(src[i + 1], Digit))) {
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
        operand_next = true;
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

// The session a statement reading the catalog runs in (pg_settings): set by
// run_external around a relation's open().
thread_local const Session* tls_session = nullptr;
thread_local StoreAccess* tls_storage = nullptr;

std::pair<const Session*, StoreAccess*> session_scope_state() noexcept
{
    return {tls_session, tls_storage};
}

namespace {
thread_local bool tl_ctype_utf8 = false;   // L1: the running statement's database's (Storage::begin_statement)
}

uint16_t default_ctype_collation() noexcept
{
    return tl_ctype_utf8 ? CollCUtf8 : CollDefault;
}

void set_default_ctype_utf8(bool on) noexcept
{
    tl_ctype_utf8 = on;
}

void set_session_scope_state(const Session* s, StoreAccess* st) noexcept
{
    tls_session = s;
    tls_storage = st;
}

SessionScope::SessionScope(const Session* s, StoreAccess* st) noexcept: saved_(tls_session), saved_st_(tls_storage)
{
    tls_session = s;
    if (st) tls_storage = st;
}

SessionScope::~SessionScope()
{
    tls_session = saved_;
    tls_storage = saved_st_;
}

}   // namespace memoria::sql
