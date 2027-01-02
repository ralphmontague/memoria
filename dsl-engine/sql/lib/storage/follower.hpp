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

// How an error of a database begins that is not as the one of the leader: no disk is the cause, and a copy may differ again.
inline constexpr std::string_view Differs = "the database differs from the one it follows";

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

    // A session's view of its last commit for as long as this is there, if it has none of its own.
    struct Reading {
        Storage::Impl& m;
        bool opened{};
        explicit Reading(Storage::Impl& m): m(m) {}
        Reading(const Reading&) = delete;
        ~Reading() { if (opened) m.drop_branch(); }
        Expected<void> begins()
        {
            if (m.open()) return {};
            opened = true;
            return m.open_view();
        }
    };

    // The commands applied since the last commit() or drop(), as text.
    const std::string& trace() const noexcept { return trace_; }

private:
    Expected<void> begin();
    Expected<void> apply(storage_impl::Command c, storage_impl::CommandReader in);
    Expected<void> objects(storage_impl::CommandReader& in);
    Expected<void> put_row(storage_impl::CommandReader& in);
    Expected<void> drop_rows(storage_impl::CommandReader& in);
    Expected<void> change_rows(storage_impl::CommandReader& in);
    Expected<void> keep_rows(storage_impl::CommandReader& in);
    Expected<void> rows_anew(storage_impl::CommandReader& in);
    Expected<void> values(storage_impl::CommandReader& in);
    // The next `n` of the rows written anew; value_of(i, c): that of column c, in the i-th of these, if it does not come from the old one.
    Expected<void> write_anew(size_t n, const std::function<Value (size_t i, size_t c)>& value_of);
    Expected<void> append_rows(storage_impl::CommandReader& in);
    Expected<void> fill_index(storage_impl::CommandReader& in);
    Expected<void> index_keys(storage_impl::CommandReader& in);
    Expected<void> set_sequence(storage_impl::CommandReader& in);

    // The table as the documents have it now: the catalog is read again after they changed.
    Expected<std::shared_ptr<Table>> table(uint64_t rid);
    Expected<void> reload();
    // The catalog's objects that are to be read again after the documents of `changed_`: these, what is made of them, and
    // the tables that have them. Nothing: all are.
    Expected<std::optional<std::map<uint64_t, storage_impl::ObjDoc>>> affected();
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
    // A table's rows while its container is another one (Command::keep_rows).
    struct Kept {
        uint64_t table{};
        bool heap{};
        Rows rows;
        std::vector<int64_t> rids;
        std::vector<SqlType> types;
        std::vector<int> from;       // rows_anew came
        size_t at{};                 // of the rows, written
        std::vector<uint64_t> marks;
        uint64_t mark{};
    };
    std::optional<Kept> kept_;
    uint64_t mark_{};                // of the rows found here, as the recorder's
    bool to_check_{};
    void found(uint64_t mark) noexcept { mark_ = storage_impl::mark_after(mark_, mark), to_check_ = true; }
    bool active_{};                  // a transaction has begun
    bool stale_{};                   // the documents changed since the catalog was read
    std::set<uint64_t> changed_;     // these
    std::set<uint64_t> beside_;      // what the changed ones belong to, or did
    bool all_{};                     // one changed that is in more than `Depends` says
    // The catalog was read from the documents: that of the last commit here, and as it is now. What statements made of it
    // while the server led has the same meaning, but not the same texts.
    bool read_{}, read_now_{};
    bool broken_{};
    std::string trace_;
};

}   // namespace memoria::sql
