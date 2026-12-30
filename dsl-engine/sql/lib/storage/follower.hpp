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

// Writes to a database what another server's transactions wrote to its own
// (docs/replication-ddl-design.md, section 4).

#pragma once

#include "commands.hpp"
#include "internal.hpp"

namespace memoria::sql {

// The database is the one the commands came from, as it was before them: a copy of its
// file, then every transaction in turn. Nobody else writes to it. Its sessions read, and
// see a transaction once it is committed.
//
// After an error of a piece the database is not the other's copy any more, or the commands
// are damaged: the transaction is dropped and no other can be applied.
class Follower {
public:
    // `s`: a session of the database's thread, with no transaction.
    explicit Follower(Storage& s);
    ~Follower() { m_.applying = false; }
    Follower(const Follower&) = delete;
    Follower& operator=(const Follower&) = delete;

    // The next piece of a transaction, `last` its last: all of it is written then, and
    // commit() or drop() follows.
    Expected<void> piece(std::span<const uint8_t> bytes, bool last);
    // `place`: the transaction's, of a database that has copies on other servers.
    Expected<void> commit(SWMRPlace place = {});
    void drop() noexcept;

    // What the contents of two databases differ in (RD1), or nothing: every container of
    // theirs but the state of the incremental views' circuit. Each as its session reads
    // it now: an open transaction, or its last commit. `entries`: how many were compared.
    static Expected<std::string> difference(Storage& a, Storage& b, uint64_t* entries = nullptr);

    // The commands applied since the last commit() or drop(), as text.
    const std::string& trace() const noexcept { return trace_; }

private:
    Expected<void> begin();
    Expected<void> apply(storage_impl::Command c, storage_impl::CommandReader in);
    Expected<void> objects(storage_impl::CommandReader& in);
    Expected<void> put_row(storage_impl::CommandReader& in);
    Expected<void> drop_row(storage_impl::CommandReader& in);
    Expected<void> append_rows(storage_impl::CommandReader& in);
    Expected<void> fill_index(storage_impl::CommandReader& in);
    Expected<void> index_keys(storage_impl::CommandReader& in);
    Expected<void> set_sequence(storage_impl::CommandReader& in);

    // The table as the documents have it now: the catalog is read again after they changed.
    Expected<std::shared_ptr<Table>> table(uint64_t rid);
    Expected<void> reload();
    // The row of `rid` out of its bytes, views into them.
    Expected<void> decode_row(const Table& t, std::span<const uint8_t> bytes, int64_t rid, Row& row) const;
    // The row of `rid` as the table has it.
    Expected<Row> stored_row(const Table& t, int64_t rid, TextPool& pool);
    // A heap's next RID is `rid`: those before it were not given to a row that is still there.
    Expected<void> next_is(const Table& t, int64_t rid);

    Storage& s_;
    Storage::Impl& m_;
    std::vector<uint8_t> in_;        // the start of a command whose rest has not come
    std::set<uint64_t> gone_;        // containers dropped, their indexes' documents still there
    std::shared_ptr<Table> last_;    // the table asked for last
    bool active_{};                  // a transaction has begun
    bool stale_{};                   // the documents changed since the catalog was read
    bool broken_{};
    std::string trace_;
};

}   // namespace memoria::sql
