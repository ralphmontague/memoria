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

// A session (sql-session): its registry, cursors, PL/pgSQL's calls, a
// statement's deferred checks.

#pragma once

#include "../storage/storage.hpp"

#include <memoria/sql/database.hpp>

namespace memoria::sql {

struct TriggerCall;

}   // namespace memoria::sql

namespace memoria::sql {

// Calls of user functions nested in a statement (a net under the stack's
// check: a recursion whose frames are off eval's checks still stops).
constexpr int MaxFnDepth = 4000;

// A PL/pgSQL exception condition's name (pg_errcodes.inc, OTHERS, SQLSTATE 'xxxxx').
bool plpgsql_condition_known(std::string_view name);

// plpgsql_exec.cpp: a PL/pgSQL function's call (its value; a SETOF one's rows),
// a DO block's run.
Expected<Value> plpgsql_call(const Function& f, std::span<const Value> args, Ctx& ctx);

Expected<std::vector<std::vector<Value>>> plpgsql_call_rows(const Function& f, std::span<const Value> args, Ctx& ctx);

Expected<void> plpgsql_do(const plpgsql::Function& code, Ctx& ctx);

// F5: a trigger's call of its function: PostgreSQL's TriggerData as the
// variables NEW, OLD and TG_* (pl_comp.c's).
struct TriggerCall {
    std::string_view name;             // TG_NAME
    std::string_view when;             // TG_WHEN: "BEFORE", "AFTER"
    bool row{};                        // TG_LEVEL: ROW | STATEMENT
    std::string_view op;               // TG_OP: "INSERT", "UPDATE", "DELETE", "TRUNCATE"
    uint32_t relid{};                  // TG_RELID
    std::string_view table, schema;    // TG_TABLE_NAME (TG_RELNAME), TG_TABLE_SCHEMA
    const std::vector<std::string>* args{};   // TG_NARGS
    Value argv;                        // TG_ARGV, a text[] (its bytes alive through the call)
    SqlType row_type;                  // the table's row type (a record of its shape)
    Value new_, old_;                  // NULL where the operation has none
};

// Its result: the function's RETURN's (a record, or NULL).
Expected<Value> plpgsql_trigger(const Function& f, const TriggerCall& call, Ctx& ctx);

// The session's settings as a statement reads and writes them
// (current_setting, set_config: docs/sql-pg-compat-design.md, P4).
// FK3 (docs/sql-foreign-keys-design.md): a transaction's deferred foreign
// key checks. A key is kept in the parent's key order and types, with the
// subtransaction that made it (ROLLBACK TO drops a savepoint's and later).
struct FkDeferred {
    std::optional<bool> all;                    // SET CONSTRAINTS ALL DEFERRED | IMMEDIATE
    std::unordered_map<uint64_t, bool> modes;   // SET CONSTRAINTS name: by the foreign key's RID
    // (the foreign key's RID, 'c' a child's new key | 'p' a parent's old key, the subtransaction)
    std::map<std::tuple<uint64_t, char, uint64_t>, Rows> pending;

    bool deferred(const ForeignKey& fk) const noexcept
    {
        if (!fk.deferrable) return false;
        if (auto it = modes.find(fk.oid); it != modes.end()) return it->second;
        if (all) return *all;
        return fk.deferred;
    }
    void clear() noexcept
    {
        all.reset();
        modes.clear();
        pending.clear();
    }
};

// P1e: the leaf a row written to a partitioned table goes to (check_row's
// route, given to the write: Ctx::route_out); none: not routed.
struct PartRoute {
    std::shared_ptr<Table> table;
    uint32_t tag{};
    bool reordered{};   // E4: the leaf's columns in another order than the written relation's
};

struct Bound {
    PlanP plan;
};

struct SessionRegistry {
    std::mutex mutex;   // P3.2: sessions of several threads
    // G13: the database's advisory locks held and waited for (under `mutex`).
    std::map<AdvisoryKey, AdvisoryLock> advisory;
    uint64_t advisory_seq{};
    std::vector<std::weak_ptr<SessionEntry>> sessions;
    void add(const std::shared_ptr<SessionEntry>& s)
    {
        std::lock_guard lk(mutex);
        sessions.push_back(s);
    }
    // The live ones (the gone pruned).
    std::vector<std::shared_ptr<SessionEntry>> live()
    {
        std::lock_guard lk(mutex);
        std::vector<std::shared_ptr<SessionEntry>> r;
        std::erase_if(sessions, [&](const auto& w) {
            auto s = w.lock();
            if (!s || s->ended) return true;
            r.push_back(std::move(s));
            return false;
        });
        return r;
    }
};

// The store behind a statement's StoreAccess (Ctx::st), for the layers above
// the engines (sql-storage, sql-session) that made the statement: Storage is
// the only implementation of StoreAccess (docs/sql-catalog-split-design.md, 2.3).
inline Storage& storage_of(StoreAccess& a) noexcept { return static_cast<Storage&>(a); }

inline const Storage& storage_of(const StoreAccess& a) noexcept { return static_cast<const Storage&>(a); }

inline Storage* storage_of(StoreAccess* a) noexcept { return static_cast<Storage*>(a); }

// The rows a FETCH (or MOVE) gives, in order (their positions - 1), and the
// cursor moved: PostgreSQL's for each direction; 55000 for a move backward of
// a NO SCROLL cursor. The cursor's rows up to what it reaches are taken
// (cursor_needs()), or all of them.
Expected<std::vector<size_t>> cursor_fetch(Cursor& c, const ast::FetchDef& f);

// The last position a FETCH (or MOVE) reaches: INT64_MAX for the end.
int64_t cursor_needs(const Cursor& c, const ast::FetchDef& f);

// The end of a transaction for the session's cursors: WITHOUT HOLD ones closed;
// at a rollback, the WITH HOLD ones declared in it too.
void cursors_at_end(Cursors& cs, bool commit);

}   // namespace memoria::sql
