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
#pragma once

// EntryLog (docs/log-list-design.md): a sequence of entries with consecutive
// indexes, a list of blocks in an OLTP store. It grows at the end, loses
// entries at both ends, and is read forward from any index.

#include <memoria/api/common/ctr_api.hpp>
#include <memoria/core/error.hpp>
#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/tools/block_hash.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace memoria {

class EntryLog {};

template <>
struct TypeHash<EntryLog>: UInt64Value<8203115947360127ull> {};

template <>
struct DataTypeTraits<EntryLog> {};

struct LogFlags {
    // A piece of a transaction, others follow.
    static constexpr uint8_t MORE = 1;
    // The transaction's pieces so far do not count.
    static constexpr uint8_t CANCEL = 2;
};

// An entry to be added. The log gives it its index.
struct LogRecord {
    uint64_t term{};
    std::span<const uint8_t> data;
    uint64_t txn{};             // 0: of no transaction
    uint8_t kind{};             // the user's
    uint8_t flags{};            // LogFlags
};

struct LogEntry {
    uint64_t index{};
    uint64_t term{};
    uint64_t txn{};
    uint64_t size{};
    uint8_t kind{};
    uint8_t flags{};
};

// A transaction with a first piece and no last one.
struct LogTransaction {
    uint64_t txn{};
    uint64_t first{};           // the first piece's index

    bool operator==(const LogTransaction&) const = default;
};

// The blocks of a log that count, and what its newest block says of it. A
// value: a copy shares the rows, and may be read in another thread while the
// log goes on.
class LogTable {
public:
    struct Row {
        uint64_t block{};       // the block's ID
        uint64_t first{};       // the first entry that begins there, or the next one to come
        Hash128 seal{};         // zero: the newest block's, not yet known

        bool operator==(const Row&) const = default;
    };

private:
    static constexpr uint64_t ROWS = 1024;

    // The rows of the blocks n * ROWS .. n * ROWS + ROWS - 1. A row below
    // `filled` changes no more.
    struct Chunk {
        uint64_t filled{};
        Row rows[ROWS];
    };

    std::vector<std::shared_ptr<Chunk>> chunks_;
    uint64_t first_chunk_{};
    Row newest_{};
    uint64_t newest_number_{};

public:
    uint64_t begin{1};          // the first entry that counts
    uint64_t end{1};            // the next one to come
    uint64_t begin_number{};    // the block where `begin` begins
    uint64_t begin_term{};      // the term of the entry before `begin`
    uint64_t end_term{};        // the term of the entry before `end`
    std::vector<LogTransaction> open;       // by their first pieces

    bool empty() const noexcept { return newest_number_ == 0; }
    uint64_t newest_number() const noexcept { return newest_number_; }
    const Row& newest() const noexcept { return newest_; }
    uint64_t blocks() const noexcept { return empty() ? 0 : newest_number_ - begin_number + 1; }

    // begin_number <= number <= newest_number()
    const Row& row(uint64_t number) const noexcept
    {
        return number == newest_number_ ? newest_
                                        : chunks_[number / ROWS - first_chunk_]->rows[number % ROWS];
    }

    // The block where entry `index` begins, begin <= index < end.
    uint64_t find(uint64_t index) const noexcept
    {
        uint64_t from = begin_number, to = newest_number_ + 1;
        while (to - from > 1) {
            const uint64_t mid = from + (to - from) / 2;
            (row(mid).first <= index ? from : to) = mid;
        }
        return from;
    }

    // The first block, or the newest one once more (a copy in its place).
    void set_newest(uint64_t number, const Row& row) noexcept
    {
        newest_number_ = number;
        newest_ = row;
    }

    // The newest block gets its seal, and another follows it.
    void add(const Hash128& seal, const Row& next)
    {
        newest_.seal = seal;
        put(newest_number_, newest_);
        set_newest(newest_number_ + 1, next);
    }

    // The rows of an open: from the newest block back to the first. The
    // chunks are made for begin_number at once.
    void prepend(uint64_t number, const Row& row)
    {
        if (chunks_.empty()) {
            first_chunk_ = begin_number / ROWS;
            chunks_.resize((newest_number_ - 1) / ROWS - first_chunk_ + 1);
        }
        auto& chunk = chunks_[number / ROWS - first_chunk_];
        if (!chunk) {
            chunk = std::make_shared<Chunk>();
            chunk->filled = number % ROWS + 1;
        }
        chunk->rows[number % ROWS] = row;
    }

    // The blocks before `number` are gone.
    void drop_front(uint64_t number)
    {
        begin_number = number;
        const uint64_t chunk = number / ROWS;
        if (!chunks_.empty() && chunk > first_chunk_) {
            chunks_.erase(chunks_.begin(), chunks_.begin() + std::ptrdiff_t(std::min<uint64_t>(chunk - first_chunk_, chunks_.size())));
            first_chunk_ = chunk;
        }
    }

    // Block `number` is the newest again, as `row` has it.
    void cut(uint64_t number, const Row& row)
    {
        if (!chunks_.empty()) {
            const uint64_t kept = number % ROWS ? number / ROWS + 1 : number / ROWS;
            chunks_.resize(kept > first_chunk_ ? std::min<uint64_t>(kept - first_chunk_, chunks_.size()) : 0);
        }
        set_newest(number, row);
    }

    bool operator==(const LogTable& other) const noexcept
    {
        if (begin != other.begin || end != other.end || begin_number != other.begin_number ||
            begin_term != other.begin_term || end_term != other.end_term || open != other.open || newest_number_ != other.newest_number_ ||
            newest_.block != other.newest_.block || newest_.first != other.newest_.first) {
            return false;
        }
        for (uint64_t n = begin_number; n < newest_number_; n++) {
            if (row(n) != other.row(n)) {
                return false;
            }
        }
        return true;
    }

private:
    void put(uint64_t number, const Row& row)
    {
        const uint64_t slot = number % ROWS;
        if (chunks_.empty()) {
            first_chunk_ = number / ROWS;
        }
        const uint64_t at = number / ROWS - first_chunk_;
        if (at == chunks_.size()) {
            chunks_.push_back(std::make_shared<Chunk>());
            chunks_[at]->filled = slot;
        }
        else if (chunks_[at]->filled != slot) {
            // Another table went on from here (a rollback's, one before a
            // cut): its rows stay as they are.
            auto chunk = std::make_shared<Chunk>();
            std::copy_n(chunks_[at]->rows, slot, chunk->rows);
            chunks_[at] = std::move(chunk);
        }
        chunks_[at]->rows[slot] = row;
        chunks_[at]->filled = slot + 1;
    }
};


template <typename Profile>
struct ICtrApi<EntryLog, Profile>: public CtrReferenceable<Profile> {

    // An entry's data come in pieces, in their order: `at` is the piece's
    // place in the data. An entry without data has one empty piece, no other
    // piece is empty. False ends the reading.
    using PieceFn = std::function<bool (const LogEntry& entry, uint64_t at, std::span<const uint8_t> piece)>;
    // An entry with its data whole.
    using EntryFn = std::function<bool (const LogEntry& entry, std::span<const uint8_t> data)>;

    // The entries are those from begin() to end() - 1. An empty log has
    // begin() == end().
    virtual Expected<uint64_t> begin() const = 0;
    virtual Expected<uint64_t> end() const = 0;

    // The term of entry `index`, begin() - 1 <= index < end().
    // INVALID_ARGUMENT for another one, here and below.
    virtual Expected<uint64_t> term(uint64_t index) const = 0;

    // The entries from `from` on, begin() <= from <= end().
    virtual Expected<void> read_pieces(uint64_t from, const PieceFn& fn) const = 0;

    // The same, the pieces of an entry put together where it has several.
    Expected<void> read(uint64_t from, const EntryFn& fn) const
    {
        std::vector<uint8_t> whole;
        return read_pieces(from, [&](const LogEntry& entry, uint64_t at, std::span<const uint8_t> piece) {
            if (piece.size() == entry.size) {
                return fn(entry, piece);
            }
            if (at == 0) {
                whole.clear();
                whole.reserve(entry.size);
            }
            whole.insert(whole.end(), piece.begin(), piece.end());
            return whole.size() < entry.size || fn(entry, whole);
        });
    }

    // The transactions with pieces and no last one, by their first pieces.
    virtual Expected<std::vector<LogTransaction>> open_transactions() const = 0;

    // The entries take the next indexes; that of the first is returned.
    // INVALID_ARGUMENT for flags that say nothing (a CANCEL of a transaction
    // that is not open), and nothing is added.
    //
    // A batch that fits into the newest block goes there. With a change of
    // the beginning in the same commit, append first: one block is written.
    virtual Expected<uint64_t> append(std::span<const LogRecord> records) { (void)records; return read_only(); }

    Expected<uint64_t> append(const LogRecord& record) { return append(std::span(&record, 1)); }

    // The entries before `index`, begin() <= index <= end(), are gone.
    // CONFLICT past the first piece of an open transaction.
    virtual Expected<void> drop_before(uint64_t index) { (void)index; return read_only(); }

    // The entries from `index` on, begin() <= index <= end(), are gone, and
    // their indexes will be given again.
    virtual Expected<void> drop_from(uint64_t index) { (void)index; return read_only(); }

    // All entries are gone. The next one is `next`, after an entry of `term`.
    virtual Expected<void> restart(uint64_t next, uint64_t term) { (void)next; (void)term; return read_only(); }

    // The table of this snapshot's log. Given to the log of the next one
    // (use_table()) it saves the walk along the blocks. Of a snapshot that
    // was rolled back it is of no use. INVALID_ARGUMENT: a table of another
    // state of the log.
    virtual Expected<LogTable> table() const = 0;
    virtual Expected<void> use_table(const LogTable& table) const = 0;

    MMA_DECLARE_ICTRAPI();

private:
    static Unexpected read_only() {
        return make_error(ErrorCode::REFUSED, "The log is read-only");
    }
};

}
