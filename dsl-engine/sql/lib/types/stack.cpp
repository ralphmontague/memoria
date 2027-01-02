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

Unexpected stack_depth_error()
{
    // PostgreSQL's check_stack_depth's message (K-R7).
    return sql_error_detail_hint("54001", "stack depth limit exceeded", "",
                                 std::format("Increase the configuration parameter \"max_stack_depth\" (currently {}kB), after ensuring "
                                             "the platform's stack depth limit is adequate.", MaxStackDepth / 1024));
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
