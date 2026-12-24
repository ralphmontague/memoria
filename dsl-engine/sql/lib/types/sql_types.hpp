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

// The engine's foundations below the catalog (sql-types): an error's place and
// context, a statement's stack and its thread's state, the type names a scope
// resolves, a user type's definition.

#pragma once

#include "rows.hpp"
#include "ts_objects.hpp"

#include <memoria/sql/acl.hpp>
#include "../ir/ast.hpp"   // B6e3b: the AST, the writer's input (memoria/sql/ast.hpp with it)
#include <memoria/sql/collation.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/statement_types.hpp>
#include <memoria/sql/timezone.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/store/device/domain_cache.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace memoria {
class UUID;
}   // namespace memoria

namespace memoria::sql::plpgsql {

struct Function;

}   // namespace memoria::sql::plpgsql

namespace memoria::sql {

struct NativeFunction;
class SpillCtr;
class SpillFile;
class RowCodec;
class TextPool;
struct GinQuery;
class Relation;
struct JitFragment;
class HashedSpill;
struct DlState;
struct SessionStore;
struct Prepared;
class Database;
class Engine;
struct NamedStatements;

}   // namespace memoria::sql

namespace memoria::tables {
class Relation;
}   // namespace memoria::tables

namespace memoria::sql {

struct Ctx;

}   // namespace memoria::sql

namespace memoria::sql::pgre_raw {

struct RegexThreadState;

}   // namespace memoria::sql::pgre_raw

namespace memoria::sql {

class Session;
class StoreAccess;
struct TypeScope;
struct UserType;

}   // namespace memoria::sql

namespace memoria::sql {

// An error with PostgreSQL's SQLSTATE: "<message> (SQLSTATE <state>)".
Unexpected sql_error(std::string_view state, std::string message);

// It carries one (an SQL error), not only a store's error code.
bool has_sqlstate(const Error& e);

// A regular expression the engine compiles (ECMAScript's, cached): 2201B with
// pg_regerror's text when it does not.
// The pattern compiles under the regex engine's flags (docs/sql-regex-design.md).
Expected<void> check_regex(std::string_view pattern, int cflags);

struct TypeScope {
    // `schema` empty: by the search path.
    virtual std::optional<SqlType> user_type(std::string_view schema, std::string_view name) const = 0;
    // G3b: the user type's definition (a domain's), null when none.
    virtual std::shared_ptr<const UserType> user_type_def(std::string_view schema, std::string_view name) const = 0;
    virtual std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const = 0;
    // G15: a user collation's id (CREATE COLLATION's), none when there is none.
    virtual std::optional<uint16_t> user_collation(std::string_view, std::string_view) const { return std::nullopt; }
protected:
    ~TypeScope() = default;
};

Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope = nullptr);

// G15: a collation by its name ("schema.name" qualified; pg_catalog's the
// built-ins, a user one's by the scope); 42704 when there is none.
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope = nullptr);

// G3b: the domain a type's name names (not an array's), or null.
std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope);

// PostgreSQL's check_stack_depth (Q-R9: a query of 1000 nested parentheses,
// or 20000 `1+`, overflowed a server fiber's stack and killed the server).
// An anchor at each entry (prepare, exec, step) marks the stack's top; a
// recursion (the binder's, eval's) past MaxStackDepth below it is 54001. An
// anchor inside another keeps the outer one's top.
// Statements run on fibers: a deep stack is not an option (K-R10). A deeper
// recursion of user functions than this allows wants the calls' frames in a
// structure of their own (docs/fk-functions-review.md, K-R10), not more stack.
constexpr size_t MaxStackDepth = size_t(2) << 20;

// X-R10: and never closer than this to the stack's real end (the fiber's,
// the thread's: a C API caller's thread may have less than MaxStackDepth),
// what a frame of the deepest check's callees needs.
constexpr size_t StackReserve = size_t(256) << 10;

class StackAnchor {
public:
    StackAnchor() noexcept;
    ~StackAnchor() noexcept;
    StackAnchor(const StackAnchor&) = delete;
    StackAnchor& operator=(const StackAnchor&) = delete;
private:
    const char* prev_{};
    const char* prev_low_{};
    bool locked_{};
};

}   // namespace memoria::sql

namespace memoria::sql::pgre_raw {

struct RegexThreadState {
    Ctx* ctx{};
    std::optional<Error> interrupt;
    uint32_t ticks{};
};

RegexThreadState suspend_regex_state() noexcept;

void resume_regex_state(RegexThreadState&& s) noexcept;

}   // namespace memoria::sql::pgre_raw

namespace memoria::sql {

// The running statement's interrupt check (Ctx::poll_interrupt), for the code
// below the row engine that runs long (a regex's match): lib/exec/exec.cpp sets it
// at its start, lib/types/regex.cpp calls it.
extern Expected<void> (*poll_statement_interrupt)(Ctx* ctx);

class StackSuspend {
public:
    StackSuspend() noexcept;
    ~StackSuspend() noexcept;
    StackSuspend(const StackSuspend&) = delete;
    StackSuspend& operator=(const StackSuspend&) = delete;
private:
    const char* saved_;
    const char* saved_low_;
    const Session* session_;
    StoreAccess* storage_;
    int float_digits_;
    bool ctype_utf8_{};   // L1: the thread's default ctype
    bool public_visible_{true};   // docs/sql-pg-dump-design.md: public_on_search_path
    bool locked_;
    bool foreign_{};   // H-R13: another fiber's statement owns the thread's state: nothing set aside
    pgre_raw::RegexThreadState regex_;
};

std::pair<const Session*, StoreAccess*> session_scope_state() noexcept;

void set_session_scope_state(const Session* s, StoreAccess* st) noexcept;

// The session and the storage a statement reading the catalog runs in (pg_settings): set by
// run_external around a relation's open() (SessionScope), lib/types/stack.cpp.
extern thread_local const Session* tls_session;

extern thread_local StoreAccess* tls_storage;

bool stack_too_deep() noexcept;

Unexpected stack_depth_error();

// The text nests deeper than the parser's stack takes (parentheses,
// brackets, prefix operators): 54001 before it is parsed.
Expected<void> check_nesting(std::string_view source);

// One at a byte offset of the statement's text (S1).
Unexpected sql_error_at(std::string_view state, std::string message, uint32_t pos);

// The SQL error with the position, unless it has one or is not an SQL error.
Error with_position(Error&& e, uint32_t pos);

// The SQL error at the position, its own replaced.
Error repositioned(Error&& e, uint32_t pos);

// The error with a CONTEXT line added after its own (PostgreSQL's error context
// stack, innermost first); its position dropped.
Error with_context(Error&& e, std::string_view context);

// G5 (F59): the CONTEXT with an inlined SQL function's provisional lines
// (\x03 first: kept until the call's arguments are known to be constants;
// sql_context drops them), and the error with another CONTEXT.
std::string sql_context_raw(const Error& e);

Error with_context_replaced(Error&& e, std::string_view context);

// F14: the error with its object's fields (ErrorObject's). A domain's: its
// schema and name from its shown name (qualified outside public).
Unexpected about(Unexpected&& e, const ErrorObject& o);

ErrorObject domain_object(std::string_view shown, std::string_view constraint = {});

// A nested statement's error placed in its text (`shift` bytes before the
// position's start): the text as its internal query, the position as its
// internal position, no position of the outer statement. None placed: as it is.
Error with_query(Error&& e, std::string_view query, int shift = 0);

// An error PostgreSQL reports with no position (a function's, run while the
// plan is made: a cast of a constant): with_position adds none to it.
Error unplaced(Error&& e);

// G2: e with no position, whatever it had (an error of another statement's text).
Error placeless(Error&& e);

// A user type (docs/sql-pg-gaps-design.md, G3): the catalog's object of kind
// "type", its SQL its CREATE TYPE and the ALTER TYPEs since (replayed at a load).
struct UserType {
    std::string name;
    uint64_t schema{};               // its schema's OID
    uint64_t oid{};                  // the object's RID
    std::string sql;
    char kind{'e'};                  // 'e' an enum, 'd' a domain, 'c' a composite, 'r' a range (G14)
    std::string shown;               // as format_type shows it (qualified outside public; made with `mod`)
    // An enum's labels: order keys and labels, in their order.
    std::vector<std::pair<int64_t, std::string>> labels;
    // H-R3: in memory only. An enum made by this transaction (`fresh`): its new
    // labels usable at once; else the labels it added (`pending`) are not
    // until the commit (pending_enums_committed clears both).
    bool fresh{};
    std::set<std::string> pending;
    // Its SqlType's (an enum's description: memoria/sql/enum.hpp), made when
    // the catalog has its OIDs (Storage::create_type, the load).
    int32_t mod{-1};
    // A domain's (G3b): its base type (a domain's base: that domain's base,
    // `parent` that domain's RID), NOT NULL, default, checks over VALUE.
    SqlType base;
    ast::TypeName base_name;         // as written (a domain's: that domain's name)
    uint64_t parent{};
    bool not_null{};
    ExprH default_;
    struct Check {
        std::string name;
        ExprH expr;
        bool validated{true};
    };
    std::vector<Check> checks;
    // A composite's (G3c): its attributes (their types resolved), a domain's
    // RID where one is a domain's; `mod` its record shape (named by it).
    std::vector<RecordField> attrs;
    std::vector<uint64_t> attr_domains;
    // A range's (G14): its subtype in `base`; its multirange's name, that
    // name's schema as written (empty: the range's) and its OID.
    std::string mr_name;
    std::string mr_schema_name;
    uint64_t mr_schema{};

    SqlType type() const noexcept
    {
        if (kind == 'd') return base;
        if (kind == 'r') return SqlType{TypeId::range, mod};
        return SqlType{kind == 'c' ? TypeId::record : TypeId::enum_, mod};
    }
    // The type a name of it names: a range's multirange by that name.
    SqlType type_named(std::string_view n) const noexcept
    {
        if (kind == 'r' && n == mr_name && n != name) return SqlType{TypeId::multirange, mod};
        return type();
    }
};

// A qualified name's parts (regclass input): split at dots outside quotes,
// unquoted parts in lower case.
std::vector<std::string> name_parts(std::string_view text);

// quote_ident's (PostgreSQL's quote_identifier): keywords that are not unreserved quoted too.
std::string quote_ident_text(std::string_view s);

// The value as a string kept in the pool (a view into a scan's leaf, a
// parameter's text).
Value own(const Value& v, TextPool& pool);

// The session of the statement that opens the catalog's relations (pg_settings,
// pg_roles: its settings) and its storage (pg_class and the others: its
// catalog, P1 step 3: the storage they were attached to was the first
// session's), for the scope's life (run_external's).
class SessionScope {
public:
    SessionScope(const class Session* s, StoreAccess* st) noexcept;
    ~SessionScope();
    SessionScope(const SessionScope&) = delete;
    SessionScope& operator=(const SessionScope&) = delete;

private:
    const class Session* saved_;
    StoreAccess* saved_st_;
};

}   // namespace memoria::sql
