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

// What a statement gives besides its rows and its error, and what bounds its run: notices,
// notifications, its columns' sources, a COPY's streams; an interrupt; the kind of a store
// (docs/sql-session-messages-design.md); a server's rows its sessions show (its domains,
// workers, cache budget, pg_hba.conf). sql-types: the engines below the session use them.

#pragma once

#include <memoria/core/error.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

// A notification (NOTIFY, docs/sql-notify-design.md): the sending session's
// process ID, the channel, the payload.
struct Notification {
    int32_t pid{};
    std::string channel;
    std::string payload;
};

// A result column's source, PostgreSQL's (RowDescription's table OID and
// attribute number): a table's or a view's column named in the select list,
// through subqueries and CTEs; {0, 0} for anything else.
struct ColumnOrigin {
    uint32_t table_oid{};
    int16_t column{};
};

// A message of a statement's run besides its rows and its error: PostgreSQL's
// NoticeResponse (docs/sql-session-messages-design.md, S2).
struct Notice {
    std::string severity;   // "NOTICE" or "WARNING"
    std::string sqlstate;
    std::string message;
    std::string detail;     // empty: none
    std::string context;    // CONTEXT (a COPY's "COPY t"); empty: none
    std::string hint;       // HINT (RAISE ... USING HINT); empty: none
    int position{};         // a place in the statement's text, as an error's (0: none)
};

// A COPY's stream (docs/sql-copy-design.md): FROM STDIN pulls chunks from `in`
// until it returns an empty optional (the end; a chunk need not end at a line's
// end); TO STDOUT pushes a chunk a row to `out` (the protocol's CopyData: a
// header line and json's brackets one each, binary's header with the first row,
// its trailer alone). An error a callback returns ends the statement with it
// (a client's CopyFail: 57014 "COPY from stdin failed: ...").
struct CopyStreams {
    std::function<Expected<std::optional<std::string_view>>()> in;
    std::function<Expected<void>(std::string_view)> out;
};

// What a COPY is, known after prepare (a server's CopyInResponse and
// CopyOutResponse): none for another statement.
enum class CopyDir: uint8_t { none, in, out };

// Stops a running statement (docs/sql-interrupt.md): request() from any
// thread, or a budget per statement. The statement fails with 57014
// (query_canceled). A request fails one statement: the one running, or the
// next when none runs (the failure consumes it); clear() drops a request
// not consumed (PostgreSQL's server drops a cancel reaching an idle session).
class Interrupt {
public:
    void request() noexcept { requested_.store(true, std::memory_order_relaxed); }
    // A deadline for each following statement from its start; 0: none.
    void set_budget(std::chrono::milliseconds budget) noexcept {
        budget_ms_.store(budget.count() > 0 ? budget.count() : 0, std::memory_order_relaxed);
    }
    std::chrono::milliseconds budget() const noexcept {
        return std::chrono::milliseconds(budget_ms_.load(std::memory_order_relaxed));
    }
    bool requested() const noexcept { return requested_.load(std::memory_order_relaxed) || ended(); }
    // From now on every statement, for good.
    void end() noexcept { ended_.store(true, std::memory_order_relaxed); }
    bool ended() const noexcept { return ended_.load(std::memory_order_relaxed); }
    void clear() noexcept { requested_.store(false, std::memory_order_relaxed); }

private:
    std::atomic<bool> requested_{false}, ended_{false};
    std::atomic<int64_t> budget_ms_{0};
};

// The store a new database file is made as (docs/msqld-parallelism-design.md,
// P0). memory: a memory store, its image written at checkpoints and at the
// end; oltp: an OLTP store, each commit durable; swmr: a store of branches
// and history (docs/sql-branches-design.md), each commit durable and a point.
enum class StoreKind { memory, oltp, swmr };

// A server's domains and threads (docs/msqld-parallelism-design.md,
// P3.4, P5): the msql_domains and msql_workers views list them, SELECT
// msql_set_domains('...') changes the domains. Set once, before the
// sessions are made; every session's.
struct DomainRow {
    int domain{};              // its number, from 0
    std::string cores;         // "0-7,16-23"
    int node{};                // its memory node
    int threads{};             // the server's threads on it
    int cache_key{-1};         // its cache's (the read contexts'), -1: none
};
// A server's database's part of the cache budget (msql_caches;
// docs/msqld-cache-budget-design.md).
struct CacheRow {
    std::string name;
    uint64_t share{};          // bytes of the budget
    uint64_t writer{}, domain{}, reader{};   // the bounds set from it
    uint64_t device_reads{};   // its store's and contexts', at the last division
    uint64_t resident{};       // its caches' bytes, at the last division
};
// The servers whose databases are copies of each other (msql_group; docs/msqld-copies-design.md, 13).
struct GroupRow {
    int64_t server{};
    std::string address;
    bool here{};                                // this one: the rest is what it knows
    bool leads{};
    bool connected{};
    std::optional<int64_t> term, confirmed, last, kept;     // of this one: entries of its log, the first that is there
    std::string trouble;
    std::optional<int64_t> certificate_until;   // microseconds from 2000-01-01. None: it has none, or this server is not connected to it
    std::string role;                           // votes, comes, goes
    std::string waits;                          // on the server that leads: what the next step of its coming or going waits for
};
// A database of this server that has copies (msql_copies).
// Of a database in a group (docs/replica-reads-design.md, 6): entries of the group's log.
struct LogPlace {
    uint64_t confirmed{};                       // the last one that this server knows to be
    uint64_t shown{};                           // its sessions see all that this one and those before it did
    std::optional<int64_t> behind_ms;           // how long ago that was all there was, as the leader said. None: it never was
};
struct CopyRow {
    std::string name;                           // empty: the system database, which has the roles
    std::string state;                          // leads, follows, waits, starts, stopped
    int64_t term{}, number{};                   // its last transaction's
    int64_t shown{};                            // the last one that sessions see
    std::string stopped;                        // why
    LogPlace place;
    // The last comparison with the copies of other servers (docs/copies-compared-design.md): when it was asked for, the transaction, how many servers with a vote
    // have the same as this one, itself too, and how many others. None: there was none since this server began, or it is not done yet.
    struct Compared {
        int64_t at{}, number{}, same{}, others{};
    };
    std::optional<Compared> compared{};
};
// How a database of the server is, and what the server does about it (msql_health; docs/self-healing-design.md, 9). Times are microseconds from 2000-01-01.
struct HealthRow {
    std::string name;                           // empty: the system database
    std::string state;                          // well; sick: its disk failed, and it is to be opened again; damaged: a block is bad, the rest is served;
                                                // stopped: another server is to give it
    std::string why;
    std::optional<int64_t> since;               // of a sick one
    int64_t tries{};
    std::optional<int64_t> next_try;
    int64_t healed{};                           // how often, since the server's start
    std::optional<int64_t> healed_at;           // the last time
};
// CL6 (docs/msqld-cluster-design.md, C5): a line of pg_hba.conf as
// pg_hba_file_rules shows it (an error line: its file, line and error).
struct HbaRuleRow {
    std::optional<int> rule_number;
    std::string file;
    int line{};
    std::string type;
    std::vector<std::string> databases, users;
    std::string address, netmask, method;
    std::vector<std::string> options;
    std::string error;
};
struct WorkerRow {
    int cpu{};                 // the reactor's thread
    int domain{};
    int sessions{};
    double busy{};             // the share of its time it worked, ~100 ms
    int running{};             // statements started and not ended (P5c)
    int queued{};              // statements waiting to start (P5c's cap)
    bool home{};               // the database's thread: the writes run there
    int64_t moves{};           // its sessions' reads sent to another thread (P5d)
};

}   // namespace memoria::sql
