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

// A database's transactions as commands for other servers (docs/replication-ddl-design.md,
// sections 3 and 4): their bytes, who is given them, and the recorder of a transaction.
//
// A transaction is a run of commands, each its length (a varint) and that many bytes: the
// command, then what it has. The run is cut into pieces at any byte, so a piece is bounded
// whatever a row's size. Numbers are varints, those that may be negative in zigzag.

#pragma once

#include "storage.hpp"
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::sql {

// Who is given a database's transactions. It is called on the database's thread, in the
// order of the commits, and never of two transactions at once: a transaction holds the
// writer. A transaction that wrote nothing is not told.
struct CommandSink {
    virtual ~CommandSink() = default;
    // The next piece of the transaction that `from` runs, `last` the one before its commit.
    // An error is the statement's (the transaction is rolled back).
    virtual Expected<void> piece(Storage& from, std::span<const uint8_t> bytes, bool last) = 0;
    // The transaction whose last piece was given is committed.
    virtual void committed() noexcept = 0;
    // The transaction some piece of which was given is not: it was rolled back.
    virtual void dropped() noexcept = 0;
    // In place of committed(): the last piece goes with that of `other`, another database's, whose transaction is about to commit, so that whoever is told
    // has both or none. False: not possible.
    virtual bool committed_with(CommandSink& other) noexcept { (void)other; return false; }
    // After committed_with(), there on the sink that was `other`: its transaction had nothing to tell, the piece goes alone.
    virtual void goes_alone() noexcept {}
    // After committed_with(): the other transaction failed, and the commit that was made here is to be taken back.
    virtual void take_back(const std::string& why) noexcept { (void)why; }
    // On the leader: its sessions see the commits up to `place` in a moment, and then: they do.
    virtual void shows(const SWMRPlace& place) noexcept { (void)place; }
    virtual void shown() noexcept {}
    // A piece's largest size.
    virtual size_t piece_bytes() const noexcept { return size_t(1) << 20; }
};

namespace storage_impl {

enum class Command: uint8_t {
    objects = 1,      // n, then n times: RID, 0 (dropped) or the document's size + 1, its bytes
    make_container,   // number, ContainerKind
    drop_container,   // number
    put_row,          // table's RID, 0 or 1, (1: the RID of the row replaced,) RID, the row
    drop_rows,        // table's RID, then for each row: RID less the one before and 1
    change_rows,      // table's RID, k, k columns, then for each row: RID as above, size, a row of these columns
    append_rows,      // table's RID, n, then n times: RID less the one before and 1, size, the row
    empty_table,      // table's RID
    fill_index,       // table's RID, the index's container
    skip_rids,        // a heap's container, its next RID
    set_sequence,     // the sequence's container, last value, whether it was given
    put_value,        // number, bytes (the outbox's)
    drop_values,      // up to which number (the outbox's)
    keep_rows,        // table's RID: its rows, before its container goes
    rows_anew,        // table's RID, how many rows, columns, for each: 0 (its values come) or the old column + 1
    values,           // of the last rows_anew: n; for each column with values: 0, or 1 (one value for these n rows); size, a row of the latter; if
                      // there are others, for each row: size, a row of them
    check,            // 8 bytes: the marks of the rows as they were
    index_keys,       // an index's container, then for each key: twice its size, 1 more if it is added; the key
};
std::string_view command_name(Command c) noexcept;

enum class ContainerKind: uint8_t { heap = 1, clustered, index };

inline void put_varint(std::vector<uint8_t>& out, uint64_t v)
{
    while (v >= 0x80) {
        out.push_back(uint8_t(v) | 0x80);
        v >>= 7;
    }
    out.push_back(uint8_t(v));
}
inline void put_signed(std::vector<uint8_t>& out, int64_t v) { put_varint(out, (uint64_t(v) << 1) ^ uint64_t(v >> 63)); }
inline void put_bytes(std::vector<uint8_t>& out, std::span<const uint8_t> b) { out.insert(out.end(), b.begin(), b.end()); }

// Marks of rows, one after another (Command::check).
inline uint64_t mark_after(uint64_t h, uint64_t m) noexcept { return (h ^ h >> 29) * 0x9E3779B97F4A7C15ull + m; }

// Reads what the above write. A read past the end, or of a number of more than 64 bits,
// gives 0 and leaves `bad` set: looked at once, after a command's reads.
struct CommandReader {
    std::span<const uint8_t> in;
    bool bad{};

    uint64_t varint() noexcept
    {
        uint64_t v = 0;
        for (size_t i = 0; i < in.size() && i < 10; i++) {
            if (i == 9 && in[i] > 1) break;
            v |= uint64_t(in[i] & 0x7F) << (7 * i);
            if (in[i] < 0x80) {
                in = in.subspan(i + 1);
                return v;
            }
        }
        bad = true;
        in = {};
        return 0;
    }
    int64_t signed_() noexcept
    {
        const uint64_t v = varint();
        return int64_t(v >> 1) ^ -int64_t(v & 1);
    }
    std::span<const uint8_t> bytes(uint64_t n) noexcept
    {
        if (n > in.size()) {
            bad = true;
            in = {};
            return {};
        }
        const auto r = in.first(size_t(n));
        in = in.subspan(size_t(n));
        return r;
    }
};

// A transaction's commands on their way to the sink. Documents wait: one is told in its
// last form, before the next command that needs the catalog or at the end.
class Recorder {
public:
    // Rows of about so many bytes are one command.
    static constexpr size_t RowsBytes = 64 * 1024;

    Recorder(CommandSink& sink, Storage& from): sink_(sink), from_(from) {}

    // The object's document changed, or the object is gone.
    void document(uint64_t rid) { docs_[rid] = true; }
    void no_document(uint64_t rid) { docs_[rid] = false; }

    Expected<void> make_container(uint64_t n, ContainerKind k);
    Expected<void> drop_container(uint64_t n);
    // Told once the documents have named the index.
    void fill_index(uint64_t table, uint64_t container) { fills_.emplace_back(table, container); }
    Expected<void> skip_rids(uint64_t container, int64_t next);
    Expected<void> set_sequence(uint64_t container, int64_t last, bool called);
    Expected<void> put_value(uint64_t number, std::span<const uint8_t> bytes);
    Expected<void> drop_values(uint64_t up_to);

    // Of an index whose keys are computed (Index::derived): its keys come from here. Such an index
    // may run a function of a user, which belongs to one server.
    Expected<void> index_key(uint64_t container, bool added, std::string_view key);

    // A table's rows written anew (the design, "Rows by what changed").
    Expected<void> keep_rows(uint64_t table);
    Expected<void> rows_anew(uint64_t table, uint64_t n, std::span<const int> from);
    // `body`: what comes after the command.
    Expected<void> values(std::span<const uint8_t> body);
    // What the transaction found: its rows as they were are to be the same elsewhere.
    void found(uint64_t mark) noexcept { mark_ = mark_after(mark_, mark), found_ = true; }

    // Documents or indexes wait: they are to be told before the commands below.
    bool waiting() const noexcept { return !docs_.empty() || !fills_.empty(); }
    bool waiting(uint64_t rid) const noexcept { return docs_.contains(rid); }
    // `read`: a document's bytes as they are now.
    Expected<void> tell_waiting(const std::function<Expected<std::vector<uint8_t>>(uint64_t rid)>& read);

    Expected<void> put_row(uint64_t table, std::optional<int64_t> old, int64_t rid, std::span<const uint8_t> row);
    Expected<void> drop_row(uint64_t table, int64_t rid);
    // A row changed where it is, in the columns `changed`: the columns whose values changed_row() is to have then, those and maybe more.
    const std::vector<uint32_t>& changes(uint64_t table, const std::vector<uint32_t>& changed);
    Expected<void> changed_row(int64_t rid, std::span<const uint8_t> values);
    Expected<void> empty_table(uint64_t table);
    // Rows appended: rows() before each run, then row() for each, then rows_end().
    void rows(uint64_t table);
    Expected<void> row(int64_t rid, std::span<const uint8_t> row);
    Expected<void> rows_end();

    // The last piece, before the commit: nothing is told after it.
    Expected<void> end();
    bool ended() const noexcept { return ended_; }
    // After end(): the transaction has commands.
    bool told_any() const noexcept { return given_; }
    void committed() noexcept;
    void dropped() noexcept;
    bool committed_with(CommandSink& other) noexcept { return given_ && sink_.committed_with(other); }

private:
    void start(Command c);
    // The keys and the rows that wait, before any other command. The two need not come in their order: a follower makes no such keys of the rows.
    void tell_keys();
    void tell_run();
    void run_of(Command what, uint64_t table);
    Expected<void> tell();
    Expected<void> tell_some();   // a piece, if there is enough for one
    Expected<void> give(bool last);

    CommandSink& sink_;
    Storage& from_;
    std::vector<uint8_t> out_;     // commands not given yet
    std::vector<uint8_t> body_;    // the command being made
    std::map<uint64_t, bool> docs_;
    std::vector<std::pair<uint64_t, uint64_t>> fills_;
    std::vector<uint8_t> rows_;    // rows_n_ rows of rows_table_
    uint64_t rows_table_{};
    uint64_t rows_n_{};
    int64_t rows_prev_{};
    std::vector<uint8_t> keys_;    // of the index keys_of_
    uint64_t keys_of_{};
    // A run of changed or removed rows (`what` none: there is none).
    struct Run {
        std::optional<Command> what;
        uint64_t table{};
        std::vector<uint32_t> cols;
        std::vector<uint8_t> rows;
        int64_t before{};
    } run_;
    uint64_t mark_{};
    bool found_{};
    bool given_{};                 // the sink has a piece
    bool ended_{};
    bool lost_{};                  // the sink refused a piece
};

}   // namespace storage_impl
}   // namespace memoria::sql
