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

// The container EntryLog (docs/log-list-design.md) over a store whose blocks
// have one parent (an OLTP store).

#include <memoria/api/entry_log/entry_log_api.hpp>

#include <memoria/profiles/common/block_operations.hpp>
#include <memoria/profiles/common/container_operations.hpp>
#include <memoria/profiles/common/metadata.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <sstream>
#include <type_traits>

namespace memoria {
namespace entry_log {

constexpr uint64_t BLOCK_TYPE_HASH = 5311048262719485071ull;
constexpr uint32_t MIN_BLOCK = 4096;
constexpr uint32_t MAX_BLOCK = 1u << 20;
// Every STRIDE-th block lists the STRIDE blocks before it.
constexpr uint64_t STRIDE = 32;

constexpr uint64_t padded(uint64_t size) noexcept { return (size + 7) & ~uint64_t{7}; }

// Before an entry's data, whole in one block.
struct Head {
    uint64_t index;
    uint64_t term;
    uint64_t txn;
    uint64_t size: 48;
    uint64_t kind: 8;
    uint64_t flags: 8;

    LogEntry entry() const noexcept {
        return LogEntry{index, term, txn, size, uint8_t(kind), uint8_t(flags)};
    }
};
static_assert(sizeof(Head) == 32 && std::is_trivially_copyable_v<Head>);

constexpr uint64_t MAX_SIZE = (uint64_t{1} << 48) - 8;

template <typename Profile>
struct Block: ProfileBlockType<Profile> {
    using Base = ProfileBlockType<Profile>;
    using BlockID = ProfileBlockID<Profile>;

    ProfileCtrID<Profile> ctr_id;
    ChildRef<BlockID> previous;     // null: the list began here
    uint64_t number;                // from 1
    uint64_t first;                 // the first entry that begins here, or the next one to come
    uint64_t first_term;            // the term of the entry before `first`
    uint64_t open_from;             // the first piece of the oldest transaction open after this block's entries

    // Of the log, in its newest block.
    uint64_t begin;
    uint64_t begin_number;
    uint64_t begin_term;

    uint32_t entries;               // begin here
    uint32_t first_head;            // `used` where none begins
    uint32_t used;                  // where the data end
    uint32_t rows;                  // of the blocks number - rows .. number - 1

    uint64_t next() const noexcept { return first + entries; }
    uint32_t size() const noexcept { return this->memory_block_size(); }
    uint32_t data_begin() const noexcept { return uint32_t(sizeof(Block) + rows * sizeof(LogTable::Row)); }

    const uint8_t* bytes() const noexcept { return reinterpret_cast<const uint8_t*>(this); }
    uint8_t* bytes() noexcept { return reinterpret_cast<uint8_t*>(this); }

    Head head(uint32_t at) const noexcept
    {
        Head h;
        std::memcpy(&h, bytes() + at, sizeof(h));
        return h;
    }
    LogTable::Row row(uint32_t n) const noexcept
    {
        LogTable::Row r;
        std::memcpy(&r, bytes() + sizeof(Block) + n * sizeof(r), sizeof(r));
        return r;
    }
    void set_row(uint32_t n, const LogTable::Row& r) noexcept {
        std::memcpy(bytes() + sizeof(Block) + n * sizeof(r), &r, sizeof(r));
    }

    // fn(head, offset) for the heads here; false ends it.
    template <typename Fn>
    void for_each_head(Fn&& fn) const
    {
        uint64_t at = first_head;
        for (uint32_t c = 0; c < entries; c++)
        {
            const Head h = head(uint32_t(at));
            if (!fn(h, uint32_t(at))) {
                return;
            }
            at += sizeof(Head) + padded(h.size);
        }
    }

    static const Block* of(const Base* block) noexcept { return static_cast<const Block*>(block); }

    // Loaded data: nothing here is read past the block, and what the
    // container's code relies on holds.
    Expected<void> validate() const
    {
        auto bad = [&](const char* what, uint64_t value) {
            return make_error(ErrorCode::CORRUPT_DATA, "block {} of a log: {} ({})", number, what, value);
        };
        if (size() < sizeof(Block) || rows > STRIDE || data_begin() > size()) return bad("its rows", rows);
        if (rows && (number % STRIDE || rows >= number)) return bad("rows in a block that has none", rows);
        if (used < data_begin() || used > size() || used % 8) return bad("the end of its data", used);
        if (first_head < data_begin() || first_head > used || first_head % 8) return bad("its first entry", first_head);
        if (!number || !first || first + entries < first) return bad("its first index", first);
        if (!begin_number || begin_number > number) return bad("the number of the log's first block", begin_number);
        if (!begin || begin > next()) return bad("the log's first index", begin);
        if (!open_from || open_from > next()) return bad("the oldest open transaction", open_from);
        if (previous.id().is_null() && begin_number < number) return bad("no block before it", begin_number);

        uint64_t at = first_head;
        for (uint32_t c = 0; c < entries; c++)
        {
            if (at + sizeof(Head) > used) return bad("an entry past its data", first + c);
            const Head h = head(uint32_t(at));
            if (h.index != first + c) return bad("an entry with another index", h.index);
            at += sizeof(Head) + padded(h.size);
        }
        // Only the last one may go on in the next block, of a full one.
        if (at > used ? used != size() : at != used) return bad("the end of its last entry", at);
        return {};
    }
};

template <typename Profile>
struct BlockOps final: IBlockOperations<Profile> {
    using Base = IBlockOperations<Profile>;
    using typename Base::BlockType;
    using typename Base::BlockID;
    using typename Base::IDValueResolver;
    using LogBlock = Block<Profile>;

    size_t serialize(const BlockType* block, void* buf, const IDValueResolver*) const override
    {
        std::memcpy(buf, block, block->memory_block_size());
        return block->memory_block_size();
    }

    Expected<void> deserialize(const void* buf, size_t buf_size, BlockType* block, size_t block_size) const override
    {
        if (buf_size > block_size) {
            return make_error(ErrorCode::CORRUPT_DATA, "a log's block of {} bytes in one of {}", buf_size, block_size);
        }
        std::memcpy(static_cast<void*>(block), buf, buf_size);
        return {};
    }

    void resize(const BlockType*, void* buffer, size_t new_size) const override {
        static_cast<BlockType*>(buffer)->set_memory_block_size(new_size);
    }

    uint64_t block_type_hash() const override { return BLOCK_TYPE_HASH; }

    Expected<void> validate(const BlockType* block) const override {
        return LogBlock::of(block)->validate();
    }

    // To the walks of trees a leaf.
    void for_each_child(const BlockType*, std::function<void (const BlockID&)>) const override {}
    void for_each_child_ref(BlockType*, std::function<void (ChildRef<BlockID>&)>) const override {}
    void for_each_unsealed_child_ref(BlockType*, std::function<void (ChildRef<BlockID>&)>) const override {}
    void cow_resolve_ids(BlockType*, const IDValueResolver*) const override {}

    ChildRef<BlockID> list_previous(const BlockType* newest, const BlockType* block) const override
    {
        const LogBlock* b = LogBlock::of(block);
        return b->number > LogBlock::of(newest)->begin_number ? b->previous : ChildRef<BlockID>{BlockID{}};
    }
};


template <typename Profile>
class Container final: public ICtrApi<EntryLog, ApiProfile<Profile>>, public CtrSharedFromThis<Container<Profile>> {
    using ApiProfileT           = ApiProfile<Profile>;
    using StoreT                = ProfileStoreType<Profile>;
    using StorePtr              = SnpSharedPtr<StoreT>;
    using BlockType             = ProfileBlockType<Profile>;
    using BlockID               = ProfileBlockID<Profile>;
    using CtrID                 = ProfileCtrID<Profile>;
    using SharedBlockPtr        = ProfileSharedBlockPtr<Profile>;
    using SharedBlockConstPtr   = ProfileSharedBlockConstPtr<Profile>;
    using LogBlock              = Block<Profile>;
    using Row                   = LogTable::Row;
    using Interface             = ICtrApi<EntryLog, ApiProfileT>;
    using CtrBlockPtrT          = CtrBlockPtr<ApiProfileT>;

    static_assert(sizeof(BlockID) == sizeof(uint64_t) && std::is_trivially_copyable_v<BlockID>);

public:
    using typename Interface::PieceFn;
    using Interface::append;

    static constexpr uint64_t CONTAINER_HASH = TypeHashV<EntryLog>;

private:
    CtrID name_;
    StorePtr holder_;
    StoreT* store_{};
    BlockID root_{};
    const bool writable_;
    uint32_t max_block_{MAX_BLOCK};

    // Made at the first use.
    mutable LogTable table_;
    mutable bool has_table_{};

    static uint64_t raw(const BlockID& id) noexcept { return std::bit_cast<uint64_t>(id); }
    static BlockID id_of(uint64_t raw) noexcept { return std::bit_cast<BlockID>(raw); }
    static Row row_of(const LogBlock* b, const Hash128& seal = {}) noexcept { return Row{raw(b->id()), b->first, seal}; }

    // A block of the list, held.
    struct Held {
        SharedBlockConstPtr handle;
        const LogBlock* operator->() const noexcept { return LogBlock::of(handle.block()); }
        const LogBlock* get() const noexcept { return LogBlock::of(handle.block()); }
    };

    bool is_own(const Held& block) const { return block->snapshot_id() == store_->snaphsot_Id(); }

    // An own block, to be changed.
    LogBlock* writable(const Held& block) const {
        return const_cast<LogBlock*>(block.get());
    }

    template <typename... Args>
    Unexpected corrupt(ErrorFormat<std::type_identity_t<Args>...> format, Args&&... args) const
    {
        return make_error(ErrorCode::CORRUPT_DATA, "log {}: {}", name_,
                          fmt::format(format.fmt, std::forward<Args>(args)...));
    }

    Expected<Held> load(uint64_t number, uint64_t block, const Hash128& seal) const
    {
        LOGOS_TRY(auto handle, store_->getChildBlock(id_of(block), seal));
        if (handle->ctr_type_hash() != CONTAINER_HASH || handle->block_type_hash() != BLOCK_TYPE_HASH) {
            return corrupt("block {} is of another container", number);
        }
        Held held{std::move(handle)};
        if (held->number != number || held->ctr_id != name_) {
            return corrupt("block {} is block {} of log {}", number, held->number, held->ctr_id);
        }
        return held;
    }

    // A block of the table.
    Expected<Held> load(uint64_t number) const
    {
        const Row& row = table_.row(number);
        LOGOS_TRY(Held held, load(number, row.block, row.seal));
        if (held->first != row.first) {
            return corrupt("block {} begins with entry {}, not {}", number, held->first, row.first);
        }
        return held;
    }

    Expected<Held> load_newest() const
    {
        if (!root_.is_set()) {
            return make_error(ErrorCode::NOT_FOUND, "log {}: it was dropped in this snapshot", name_);
        }
        LOGOS_TRY(auto handle, store_->getBlock(root_));
        if (handle->ctr_type_hash() != CONTAINER_HASH || handle->block_type_hash() != BLOCK_TYPE_HASH) {
            return corrupt("its newest block is of another container");
        }
        return Held{std::move(handle)};
    }

    static uint64_t last_term(const LogBlock* b)
    {
        uint64_t term = b->first_term;
        b->for_each_head([&](const Head& h, uint32_t) {
            term = h.term;
            return true;
        });
        return term;
    }

    // Whether the block after this one begins with a part of an entry.
    static bool goes_on(const LogBlock* b)
    {
        bool out = b->entries == 0 && b->used == b->size();     // or it may
        b->for_each_head([&](const Head& h, uint32_t at) {
            out = at + sizeof(Head) + padded(h.size) > b->used;
            return true;
        });
        return out;
    }

    // What the newest block says of the log.
    static void newest_into(LogTable& t, const LogBlock* b)
    {
        t.begin = b->begin;
        t.begin_number = b->begin_number;
        t.begin_term = b->begin_term;
        t.end = b->next();
        t.end_term = last_term(b);
        t.set_newest(b->number, row_of(b));
    }

    Expected<void> need_table() const
    {
        if (has_table_) [[likely]] {
            return {};
        }
        LOGOS_TRY(Held newest, load_newest());
        LogTable t;
        newest_into(t, newest.get());

        // From the newest back, by the links, and by the rows where a block
        // has them.
        const uint64_t open_from = newest->open_from;
        Held block = std::move(newest);
        for (uint64_t number = t.newest_number(); number > t.begin_number;)
        {
            uint64_t next_first = block->first;
            uint64_t to = number - 1;
            Row row{raw(block->previous.id()), 0, block->previous.hash()};
            const uint32_t rows = block->rows;
            for (uint32_t c = rows; c > 0 && to >= t.begin_number; c--) {
                row = block->row(c - 1);
                if (row.first > next_first) {
                    return corrupt("block {} says that block {} begins with entry {}, after {}", number, to, row.first, next_first);
                }
                next_first = row.first;
                t.prepend(to--, row);
            }
            if (rows) {
                if (to < t.begin_number) break;
                number = to + 1;
                LOGOS_TRY(block, load(number, row.block, row.seal));
            }
            else {
                LOGOS_TRY(block, load(to, row.block, row.seal));
                row.first = block->first;
                t.prepend(to, row);
                number = to;
            }
            if (block->first > next_first || block->next() < next_first) {
                return corrupt("block {} has the entries {} to {}, the next one begins with {}",
                               number, block->first, block->next(), next_first);
            }
        }
        table_ = std::move(t);
        has_table_ = true;

        // The open transactions.
        auto open = find_open(open_from, table_.end);
        if (!open) {
            has_table_ = false;
            return std::unexpected(std::move(open.error()));
        }
        table_.open = std::move(*open);
        return {};
    }

    // What entry `index` does to the open transactions. An entry that says
    // nothing is an error to a writer.
    static bool follow(std::vector<LogTransaction>& open, uint64_t txn, uint8_t flags, uint64_t index)
    {
        if (txn == 0) {
            return flags == 0;
        }
        auto it = std::ranges::find(open, txn, &LogTransaction::txn);
        const bool found = it != open.end();
        if (flags == LogFlags::MORE) {
            if (!found) open.push_back({txn, index});
            return true;
        }
        if (found) open.erase(it);
        return flags == 0 || (flags == LogFlags::CANCEL && found);
    }

    // Of the entries before `to`; the ones open there began at `from` or
    // later.
    Expected<std::vector<LogTransaction>> find_open(uint64_t from, uint64_t to) const
    {
        std::vector<LogTransaction> open;
        from = std::max(from, table_.begin);
        if (from >= to) {
            return open;
        }
        for (uint64_t number = table_.find(from); number <= table_.newest_number() && table_.row(number).first < to; number++)
        {
            LOGOS_TRY(Held block, load(number));
            block->for_each_head([&](const Head& h, uint32_t) {
                if (h.index >= from && h.index < to) {
                    follow(open, h.txn, uint8_t(h.flags), h.index);
                }
                return h.index < to;
            });
        }
        return open;
    }

    // ---- changes

    Expected<void> check_change() const
    {
        if (!writable_) {
            return make_error(ErrorCode::REFUSED, "log {}: its snapshot is read-only", name_);
        }
        LOGOS_TRY_VOID(store_->check_updates_allowed());
        return need_table();
    }

    // A change that has begun and failed: the snapshot can only be rolled
    // back.
    template <typename Fn>
    auto change(Fn&& fn) -> std::invoke_result_t<Fn>
    {
        auto result = fn();
        if (!result) {
            has_table_ = false;
            store_->mark_failed(result.error());
        }
        return result;
    }

    // The size of a new block for `left` bytes of heads and data. Not much
    // larger than they are, where the rest could go into smaller ones.
    uint32_t size_for(uint64_t left, uint64_t number) const
    {
        const uint64_t need = left + sizeof(LogBlock) + (number % STRIDE ? 0 : STRIDE * sizeof(Row));
        if (need >= max_block_) {
            return max_block_;
        }
        const uint64_t size = std::max<uint64_t>(std::bit_ceil(need), MIN_BLOCK);
        return uint32_t(size > 2 * MIN_BLOCK && (size - need) * 4 > size ? size / 2 : size);
    }

    Expected<void> reserve(uint64_t left, bool frees) const
    {
        const uint32_t size = size_for(left, 0);
        const uint64_t blocks = left / (size - sizeof(LogBlock) - STRIDE * sizeof(Row)) + 2;
        return frees ? store_->reserve_blocks_to_free(name_, blocks, int32_t(size))
                     : store_->reserve_blocks(name_, blocks, int32_t(size));
    }

    // The log's state into its newest block.
    void put_state(LogBlock* b) const
    {
        b->begin = table_.begin;
        b->begin_number = table_.begin_number;
        b->begin_term = table_.begin_term;
        b->open_from = table_.open.empty() ? b->next() : table_.open.front().first;
    }

    Expected<Held> make_block(uint32_t size, uint64_t number) const
    {
        LOGOS_TRY(SharedBlockPtr block, store_->createBlock(int32_t(size), name_));
        LogBlock* b = static_cast<LogBlock*>(block.block());
        b->ctr_type_hash() = CONTAINER_HASH;
        b->block_type_hash() = BLOCK_TYPE_HASH;
        b->ctr_id = name_;
        b->previous = ChildRef<BlockID>{BlockID{}};
        b->number = number;
        return Held{std::as_const(block).as_immutable()};
    }

    // A block after the newest one, `newest`, which is finished. Entry
    // table_.end begins there or later. Nothing refers to it yet.
    Expected<Held> next_block(Held newest, uint64_t left)
    {
        const BlockID before = newest->id();
        Hash128 seal = newest->seal();
        const uint64_t number = newest->number + 1;
        const bool own = is_own(newest);
        if (own) {
            put_state(writable(newest));
        }
        newest = Held{};
        if (own) {
            // It changes no more, and is not kept in memory for its seal.
            LOGOS_TRY(seal, store_->seal_finished(before));
        }
        LOGOS_TRY(Held held, make_block(size_for(left, number), number));
        LogBlock* b = writable(held);
        b->previous = ChildRef<BlockID>{before, seal};
        b->first = table_.end;
        b->first_term = table_.end_term;
        table_.add(seal, row_of(b));
        if (number % STRIDE == 0) {
            const uint64_t from = std::max(table_.begin_number, number - STRIDE);
            b->rows = uint32_t(number - from);
            for (uint64_t n = from; n < number; n++) {
                b->set_row(uint32_t(n - from), table_.row(n));
            }
        }
        b->used = b->first_head = b->data_begin();
        LOGOS_TRY_VOID(store_->ref_block(before));
        return held;
    }

    // The newest block's copy in its place.
    Expected<Held> replace(const Held& newest)
    {
        LOGOS_TRY(SharedBlockPtr copy, store_->cloneBlock(newest.handle, name_));
        table_.set_newest(newest->number, row_of(static_cast<const LogBlock*>(copy.block())));
        store_->content_moved_from(newest->id());
        LOGOS_TRY_VOID(set_root(copy->id()));
        return Held{std::as_const(copy).as_immutable()};
    }

    // The store drops its reference to the root before.
    Expected<void> set_root(const BlockID& id)
    {
        if (root_ != id) {
            LOGOS_TRY_VOID(store_->setRoot(name_, id));
            root_ = id;
        }
        return {};
    }

    // Blocks from .. to - 1 are of the list no more. They are not read.
    Expected<void> free_blocks(uint64_t from, uint64_t to)
    {
        for (uint64_t n = from; n < to; n++) {
            const BlockID id = id_of(table_.row(n).block);
            store_->content_moved_from(id);
            LOGOS_TRY_VOID(store_->unref_block(id));
        }
        return {};
    }

    Expected<void> do_append(std::span<const LogRecord> records, uint64_t left)
    {
        LOGOS_TRY(Held block, load_newest());
        const bool own = is_own(block);
        if (left > block->size() - block->used || (!own && block->size() > MIN_BLOCK)) {
            LOGOS_TRY(block, next_block(std::move(block), left));
        }
        else if (!own) {
            LOGOS_TRY(block, replace(block));
        }
        LogBlock* b = writable(block);
        auto more = [&]() -> Expected<void> {
            LOGOS_TRY(block, next_block(std::move(block), left));
            b = writable(block);
            return {};
        };

        for (const LogRecord& r: records)
        {
            if (b->size() - b->used < sizeof(Head)) {
                LOGOS_TRY_VOID(more());
            }
            const Head head{table_.end, r.term, r.txn, r.data.size(), r.kind, r.flags};
            std::memcpy(b->bytes() + b->used, &head, sizeof(head));
            if (b->entries++ == 0) {
                b->first_head = b->used;
            }
            b->used += sizeof(head);
            left -= sizeof(head);
            table_.end++;
            table_.end_term = r.term;
            follow(table_.open, r.txn, r.flags, head.index);

            for (std::span<const uint8_t> data = r.data; !data.empty();)
            {
                if (b->used == b->size()) {
                    LOGOS_TRY_VOID(more());
                }
                const size_t n = std::min<size_t>(data.size(), b->size() - b->used);
                std::memcpy(b->bytes() + b->used, data.data(), n);
                data = data.subspan(n);
                // The block came zeroed, or has zeros where nothing was
                // written.
                b->used += uint32_t(padded(n));
                left -= padded(n);
                if (b->entries == 0) {
                    b->first_head = b->used;
                }
            }
        }
        put_state(b);
        return set_root(b->id());
    }

public:
    // A log in the store, `root` its newest block.
    Container(const StorePtr& store, StoreT* raw_store, const SharedBlockConstPtr& root, bool writable):
        name_(LogBlock::of(root.block())->ctr_id), holder_(store), store_(raw_store), root_(root->id()), writable_(writable)
    {}

    // A new one, still without a block.
    Container(const StorePtr& store, const CtrID& name):
        name_(name), holder_(store), store_(store.get()), writable_(true)
    {}

    Expected<void> create(uint64_t next, uint64_t term)
    {
        if (store_->cow_has_counters()) {
            return make_error(ErrorCode::UNSUPPORTED, "log {}: a store of snapshots can't have a log, only an OLTP store", name_);
        }
        LOGOS_TRY_VOID(store_->reserve_blocks(name_, 1, int32_t(MIN_BLOCK)));
        return change([&] { return begin_with(next, term, 1); });
    }

    Expected<uint64_t> begin() const override { LOGOS_TRY_VOID(need_table()); return table_.begin; }
    Expected<uint64_t> end() const override { LOGOS_TRY_VOID(need_table()); return table_.end; }

    Expected<uint64_t> term(uint64_t index) const override
    {
        LOGOS_TRY_VOID(need_table());
        if (index + 1 == table_.begin) return table_.begin_term;
        if (index + 1 == table_.end) return table_.end_term;
        if (index < table_.begin || index >= table_.end) {
            return outside(index);
        }
        const uint64_t number = table_.find(index);
        LOGOS_TRY(Held block, load(number));
        uint64_t term = 0;
        block->for_each_head([&](const Head& h, uint32_t) {
            term = h.term;
            return h.index != index;
        });
        return term;
    }

    Expected<void> read_pieces(uint64_t from, const PieceFn& fn) const override
    {
        LOGOS_TRY_VOID(need_table());
        if (from < table_.begin || from > table_.end) {
            return outside(from);
        }
        if (from == table_.end) {
            return {};
        }
        LogEntry entry{};
        uint64_t done = 0;              // of `entry`'s data
        bool going = false;             // its rest is in the next block
        const uint64_t start = table_.find(from);
        uint64_t next = table_.row(start).first;
        for (uint64_t number = start; number <= table_.newest_number(); number++)
        {
            read_ahead(number);
            LOGOS_TRY(Held block, load(number));
            if (block->first != next) {
                return corrupt("block {} begins with entry {}, the one before it ends before entry {}", number, block->first, next);
            }
            next = block->next();
            if (going)
            {
                const uint64_t left = entry.size - done;
                const uint64_t here = block->first_head - block->data_begin();
                if (here == 0 || here > padded(left) || (here < padded(left) && (block->entries || block->used != block->size()))) {
                    return corrupt("{} bytes of entry {} are to be in block {}, it has {}", left, entry.index, number, here);
                }
                const uint64_t n = std::min(here, left);
                going = n < left;
                if (!fn(entry, done, {block->bytes() + block->data_begin(), size_t(n)})) return {};
                done += n;
            }
            else if (block->first_head != block->data_begin() && number != start) {
                return corrupt("block {} begins with data of no entry", number);
            }
            bool stop = false;
            block->for_each_head([&](const Head& h, uint32_t at) {
                if (h.index < from) return true;
                entry = h.entry();
                at += sizeof(Head);
                done = std::min<uint64_t>(entry.size, block->used - at);
                going = done < entry.size;
                // The head alone had room there: the first piece is in the next block.
                stop = (done || !going) && !fn(entry, 0, {block->bytes() + at, size_t(done)});
                return !stop;
            });
            if (stop) return {};
        }
        if (going) {
            return corrupt("entry {} has {} bytes, {} are there", entry.index, entry.size, done);
        }
        return {};
    }

    Expected<std::vector<LogTransaction>> open_transactions() const override {
        LOGOS_TRY_VOID(need_table());
        return table_.open;
    }

    Expected<LogTable> table() const override {
        LOGOS_TRY_VOID(need_table());
        return table_;
    }

    Expected<void> use_table(const LogTable& table) const override
    {
        LOGOS_TRY(Held newest, load_newest());
        if (table.empty() || table.newest().block != raw(root_) || table.newest_number() != newest->number ||
            table.begin != newest->begin || table.begin_number != newest->begin_number || table.end != newest->next()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "log {}: the table is of another state of it", name_);
        }
        table_ = table;
        has_table_ = true;
        return {};
    }

    Expected<uint64_t> append(std::span<const LogRecord> records) override
    {
        LOGOS_TRY_VOID(check_change());
        const uint64_t first = table_.end;
        if (records.empty()) {
            return first;
        }
        uint64_t bytes = 0;
        bool transactions = false;
        for (const LogRecord& r: records) {
            if (r.data.size() > MAX_SIZE) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "log {}: an entry of {} bytes", name_, r.data.size());
            }
            bytes += sizeof(Head) + padded(r.data.size());
            transactions = transactions || r.txn || r.flags;
        }
        if (transactions)
        {
            std::vector<LogTransaction> open = table_.open;
            uint64_t index = first;
            for (const LogRecord& r: records) {
                if (!follow(open, r.txn, r.flags, index++)) {
                    return make_error(ErrorCode::INVALID_ARGUMENT,
                        "log {}: an entry of transaction {} with the flags {}: {}", name_, r.txn, r.flags,
                        r.txn == 0 ? "they are for the entries of a transaction" :
                        r.flags == LogFlags::CANCEL ? "it is not open" : "MORE and CANCEL are apart, and there are no others");
                }
            }
        }
        LOGOS_TRY_VOID(add(records, bytes));
        return first;
    }

    // Entries of another log, which may have the end of a transaction and
    // not its beginning.
    Expected<void> append_copies(std::span<const LogRecord> records)
    {
        LOGOS_TRY_VOID(check_change());
        uint64_t bytes = 0;
        for (const LogRecord& r: records) {
            bytes += sizeof(Head) + padded(r.data.size());
        }
        return add(records, bytes);
    }

    Expected<void> drop_before(uint64_t index) override
    {
        LOGOS_TRY_VOID(check_change());
        if (index < table_.begin || index > table_.end) {
            return outside(index);
        }
        if (index == table_.begin) {
            return {};
        }
        if (!table_.open.empty() && index > table_.open.front().first) {
            return make_error(ErrorCode::CONFLICT,
                "log {}: entry {} is of transaction {}, which is open; the log can't begin with {}",
                name_, table_.open.front().first, table_.open.front().txn, index);
        }
        // Before anything changes. The block stays: nothing that goes is
        // read.
        const uint64_t number = index == table_.end ? table_.newest_number() : table_.find(index);
        uint64_t term = table_.end_term;
        if (index != table_.end)
        {
            LOGOS_TRY(Held block, load(number));
            term = block->first_term;
            block->for_each_head([&](const Head& h, uint32_t) {
                if (h.index < index) term = h.term;
                return h.index < index;
            });
        }
        LOGOS_TRY_VOID(reserve(0, true));
        return change([&]() -> Expected<void> {
            LOGOS_TRY_VOID(free_blocks(table_.begin_number, number));
            table_.begin = index;
            table_.begin_term = term;
            table_.drop_front(number);

            LOGOS_TRY(Held newest, load_newest());
            if (!is_own(newest)) {
                if (newest->size() > MIN_BLOCK) {
                    LOGOS_TRY(newest, next_block(std::move(newest), 0));
                }
                else {
                    LOGOS_TRY(newest, replace(newest));
                }
            }
            put_state(writable(newest));
            return set_root(newest->id());
        });
    }

    Expected<void> drop_from(uint64_t index) override
    {
        LOGOS_TRY_VOID(check_change());
        if (index < table_.begin || index > table_.end) {
            return outside(index);
        }
        if (index == table_.end) {
            return {};
        }
        uint64_t number = table_.find(index);
        auto loaded = load(number);
        if (!loaded && number > table_.begin_number && table_.row(number).first == index)
        {
            // Nothing of a damaged block stays, if no entry goes on into it.
            LOGOS_TRY(Held before, load(number - 1));
            if (!goes_on(before.get())) {
                loaded = std::move(before);
                number--;
            }
        }
        LOGOS_TRY(Held block, std::move(loaded));
        uint64_t open_from = table_.begin;
        if (number > table_.begin_number) {
            LOGOS_TRY(Held before, load(number - 1));
            open_from = before->open_from;
        }
        LOGOS_TRY(auto open, find_open(open_from, index));
        uint32_t used = block->used;
        uint64_t term = block->first_term;
        block->for_each_head([&](const Head& h, uint32_t at) {
            if (h.index < index) term = h.term;
            else used = at;
            return h.index < index;
        });
        const uint32_t size = std::bit_ceil(std::max(used, MIN_BLOCK));
        LOGOS_TRY_VOID(store_->reserve_blocks_to_free(name_, 2, int32_t(size)));

        return change([&]() -> Expected<void> {
            // What stays of the block, in a new one.
            LOGOS_TRY(Held held, make_block(size, number));
            LogBlock* b = writable(held);
            const LogBlock* from = block.get();
            b->previous = from->previous;
            b->first = from->first;
            b->first_term = from->first_term;
            b->rows = from->rows;
            std::memcpy(b->bytes() + sizeof(LogBlock), from->bytes() + sizeof(LogBlock), used - sizeof(LogBlock));
            b->entries = uint32_t(index - from->first);
            b->first_head = from->first_head;
            b->used = used;

            block = Held{};
            LOGOS_TRY_VOID(free_blocks(number, table_.newest_number()));
            store_->content_moved_from(root_);
            table_.cut(number, row_of(b));
            table_.end = index;
            table_.end_term = term;
            table_.open = std::move(open);
            put_state(b);
            return set_root(b->id());
        });
    }

    Expected<void> restart(uint64_t next, uint64_t term) override
    {
        LOGOS_TRY_VOID(check_change());
        if (next == 0) {
            return outside(next);
        }
        LOGOS_TRY_VOID(reserve(0, true));
        return change([&]() -> Expected<void> {
            LOGOS_TRY_VOID(free_blocks(table_.begin_number, table_.newest_number()));
            store_->content_moved_from(root_);
            return begin_with(next, term, table_.newest_number() + 1);
        });
    }

private:
    Expected<void> add(std::span<const LogRecord> records, uint64_t bytes)
    {
        if (records.empty()) {
            return {};
        }
        LOGOS_TRY_VOID(reserve(bytes, false));
        return change([&] { return do_append(records, bytes); });
    }

    Unexpected outside(uint64_t index) const {
        return make_error(ErrorCode::INVALID_ARGUMENT, "log {}: it has the entries {} to {}, not {}",
                          name_, table_.begin, table_.end - 1, index);
    }

    Expected<void> begin_with(uint64_t next, uint64_t term, uint64_t number)
    {
        LOGOS_TRY(Held held, make_block(MIN_BLOCK, number));
        LogBlock* b = writable(held);
        b->first = next;
        b->first_term = term;
        b->used = b->first_head = b->data_begin();
        table_ = LogTable{};
        table_.begin = table_.end = next;
        table_.begin_term = table_.end_term = term;
        table_.begin_number = number;
        table_.set_newest(number, row_of(b));
        put_state(b);
        has_table_ = true;
        return set_root(b->id());
    }

    // The blocks after `number` will be asked for.
    void read_ahead(uint64_t number) const
    {
        constexpr uint64_t AHEAD = 8;
        if (!store_->reads_ahead()) return;
        BlockID ids[AHEAD];
        size_t n = 0;
        for (uint64_t c = number; c <= table_.newest_number() && n < AHEAD; c++) {
            ids[n++] = id_of(table_.row(c).block);
        }
        store_->prefetch(std::span<const BlockID>(ids, n));
    }

public:
    // ---- CtrReferenceable

    const CtrID& name() const noexcept override { return name_; }
    const std::type_info& api_type_info() const noexcept override { return typeid(Interface); }
    CtrSharedPtr<CtrReferenceable<ApiProfileT>> shared_self() noexcept override { return this->shared_from_this(); }
    bool is_castable_to(uint64_t type_hash) const noexcept override { return type_hash == CONTAINER_HASH; }
    uint64_t type_hash() noexcept override { return CONTAINER_HASH; }
    U8String describe_type() const override { return TypeNameFactory<EntryLog>::name().to_u8(); }
    U8String describe_datatype() const override { return make_datatype_signature<EntryLog>().name(); }

    // The largest block the log makes, at least 8 KiB.
    void set_new_block_size(int32_t size) override {
        max_block_ = std::clamp(std::bit_ceil(uint32_t(std::max(size, 1))), 2 * MIN_BLOCK, MAX_BLOCK);
    }
    int32_t get_new_block_size() const override { return int32_t(max_block_); }

    Optional<U8String> get_ctr_property(U8StringView) const override { return {}; }
    size_t ctr_properties() const override { return 0; }
    void for_each_ctr_property(std::function<void (U8StringView, U8StringView)>) const override {}
    Optional<CtrID> get_ctr_reference(U8StringView) const override { return {}; }
    size_t ctr_references() const override { return 0; }
    void for_each_ctr_reference(std::function<void (U8StringView, const CtrID&)>) const override {}

    void drop() override
    {
        value_or_throw(check_change());
        value_or_throw(change([&]() -> Expected<void> {
            LOGOS_TRY_VOID(free_blocks(table_.begin_number, table_.newest_number()));
            store_->content_moved_from(root_);
            has_table_ = false;
            return set_root(BlockID{});
        }));
        store_->on_ctr_drop(name_);
    }

    void cleanup() override {
        value_or_throw(check_change());
        value_or_throw(restart(table_.end, table_.end_term));
    }

    void flush() override {}

    // Every block is read, and every entry.
    void check(const CheckResultConsumerFn& consumer) const override
    {
        auto run = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(need_table());
            for (uint64_t n = table_.begin_number; n <= table_.newest_number(); n++)
            {
                LOGOS_TRY(Held block, load(n));
                store_->check_storage(block.handle, consumer);
                const uint64_t next = n < table_.newest_number() ? table_.row(n + 1).first : table_.end;
                if (block->next() != next) {
                    return corrupt("block {} ends before entry {}, the next one begins with {}", n, block->next(), next);
                }
                if (n > table_.begin_number && (raw(block->previous.id()) != table_.row(n - 1).block ||
                                                block->previous.hash() != table_.row(n - 1).seal)) {
                    return corrupt("block {} names another one before it", n);
                }
            }
            return read_pieces(table_.begin, [](const LogEntry&, uint64_t, std::span<const uint8_t>) { return true; });
        };
        if (auto ok = run(); !ok) {
            consumer(CheckSeverity::ERROR, U8String(std::string(ok.error().message())));
        }
    }

    // The newest block of a snapshot's log, or another one, as it is.
    class CtrBlockImpl final: public CtrBlock<ApiProfileT> {
        CtrSharedPtr<Container> ctr_;
        Held block_;
    public:
        CtrBlockImpl(CtrSharedPtr<Container> ctr, Held block): ctr_(std::move(ctr)), block_(std::move(block)) {}

        std::vector<CtrBlockPtrT> children() const override { return {}; }
        size_t children_count() const override { return 0; }
        void for_each_child_id(const std::function<void (size_t, AnyID)>&) const override {}
        CtrBlockPtrT child(size_t idx) const override {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT, "a log's block has no child {}", idx));
        }
        Optional<size_t> child_index(const AnyID&) const override { return {}; }

        bool is_leaf() const override { return true; }
        bool is_root() const override { return block_->id() == ctr_->root_; }
        size_t level() const override { return 0; }
        size_t size_bytes() const override { return block_->size(); }
        AnyID block_id() const override { return block_->id().as_any_id(); }
        AnyID block_uid() const override { return block_->uid().as_any_id(); }
        AnyID next_leaf_id() const override { return AnyID{}; }
        const void* data() const override { return block_.get(); }
        std::vector<PackedStructInfo> packed_structs() const override { return {}; }
        Expected<void> validate() const override { return block_->validate(); }

        Hash128 version_mark() const override
        {
            struct Version {
                BlockID uid;
                std::remove_cvref_t<decltype(block_->snapshot_id())> snapshot;
            };
            static_assert(std::has_unique_object_representations_v<Version>);
            const Version v{block_->uid(), block_->snapshot_id()};
            return block_hash({reinterpret_cast<const uint8_t*>(&v), sizeof v});
        }

        void generate_data_events(IBlockDataEventHandler& handler) const override
        {
            const LogBlock* b = block_.get();
            handler.startBlock("EntryLogBlock", b);
            b->generateDataEvents(&handler);
            const BlockID previous = b->previous.id();
            handler.value("PREVIOUS", &previous);
            for (auto [name, value]: std::initializer_list<std::pair<const char*, uint64_t>>{
                    {"NUMBER", b->number}, {"FIRST", b->first}, {"ENTRIES", b->entries}, {"USED", b->used},
                    {"OPEN_FROM", b->open_from}, {"BEGIN", b->begin}, {"BEGIN_NUMBER", b->begin_number},
                    {"BEGIN_TERM", b->begin_term}, {"ROWS", b->rows}}) {
                handler.value(name, &value);
            }
            handler.startGroup("ENTRIES", b->entries);
            b->for_each_head([&](const Head& h, uint32_t) {
                const uint64_t fields[] = {h.index, h.term, h.txn, h.kind, h.flags, h.size};
                handler.value("ENTRY", fields, std::size(fields));
                return true;
            });
            handler.endGroup();
            handler.endBlock();
        }

        void describe(std::ostream& out) const override
        {
            TextBlockDumper dumper(out);
            generate_data_events(dumper);
        }
    };

    CtrBlockPtrT root_block() override {
        return std::make_shared<CtrBlockImpl>(this->shared_from_this(), value_or_throw(load_newest()));
    }

    CtrBlockPtrT find_block(const AnyID& block_id) override {
        return std::make_shared<CtrBlockImpl>(this->shared_from_this(),
                                              Held{value_or_throw(store_->getBlock(cast_to<BlockID>(block_id)))});
    }

    size_t tree_height() const override { return 1; }

    CtrStats stats(bool count_nodes) const override
    {
        value_or_throw(need_table());
        CtrStats stats;
        stats.size = table_.end - table_.begin;
        stats.root_id = root_.as_any_id();
        stats.height = 1;
        if (count_nodes) {
            stats.has_node_counts = true;
            stats.leaf_nodes = table_.blocks();
            for (uint64_t n = table_.begin_number; n <= table_.newest_number(); n++) {
                stats.bytes += value_or_throw(load(n))->size();
            }
        }
        return stats;
    }

    void dump_leafs(ApiProfileCtrSizeT<ApiProfileT> leafs) override
    {
        value_or_throw(need_table());
        for (uint64_t n = table_.begin_number; n <= table_.newest_number() && leafs != 0; n++, leafs--) {
            CtrBlockImpl(this->shared_from_this(), value_or_throw(load(n))).describe(std::cout);
        }
    }

    void internal_detouch_from_store() noexcept override { holder_.reset(); }
    void internal_attach_to_store(SnpSharedPtr<IStoreApiBase<ApiProfileT>> store) noexcept override {
        holder_ = memoria_static_pointer_cast<StoreT>(store);
        store_ = holder_.get();
    }
    void internal_configure_shared_from_this(SharedPtrHolder* holder) noexcept override {
        pool::detail::SharedFromThisHelper<Container>::initialize(this, holder);
    }

    // The blocks from the first to the newest, fn(block).
    template <typename Fn>
    void for_each_block(Fn&& fn) const
    {
        value_or_throw(need_table());
        for (uint64_t n = table_.begin_number; n <= table_.newest_number(); n++) {
            fn(value_or_throw(load(n)).get());
        }
    }
};


template <typename Profile>
struct ContainerOps final: ContainerOperations<Profile> {
    using Base = ContainerOperations<Profile>;
    using typename Base::CtrID;
    using typename Base::BlockID;
    using typename Base::BlockType;
    using typename Base::ApiProfileT;
    using typename Base::ROAllocator;
    using typename Base::ROAllocatorBasePtr;
    using typename Base::SharedBlockConstPtr;
    using typename Base::BlockCallbackFn;
    using typename Base::CtrReferenceableT;
    using typename Base::CtrReferenceableUPtr;
    using Log = Container<Profile>;

    static CtrSharedPtr<Log> open(const CtrID& name, const ROAllocatorBasePtr& store)
    {
        auto ctr = store->find(name);
        if (!ctr) {
            throw_error(make_error(ErrorCode::NOT_FOUND, "No container is found for id {}", name));
        }
        return memoria_static_pointer_cast<Log>(ctr);
    }

    U8String data_type_decl_signature() const override { return make_datatype_signature<EntryLog>().name(); }
    U8String ctr_name() const override { return TypeNameFactory<EntryLog>::name(); }
    U8String ctr_type_name() const override { return ctr_name(); }

    void check(const CtrID& name, ROAllocatorBasePtr store, const CheckResultConsumerFn& consumer) const override {
        open(name, store)->check(consumer);
    }

    CtrID get_ctr_id(const SharedBlockConstPtr& root) const override {
        return Block<Profile>::of(root.block())->ctr_id;
    }

    void walk(const CtrID& name, ROAllocatorBasePtr store, ContainerWalker<Profile>* walker) const override
    {
        auto log = open(name, store);
        walker->beginCtr(ctr_name().data(), name, value_or_throw(store->getRootID(name)));
        log->for_each_block([&](const BlockType* block) { walker->leaf(block); });
        walker->endCtr();
    }

    void for_each_ctr_node(const CtrID& name, ROAllocatorBasePtr store, BlockCallbackFn consumer) const override
    {
        open(name, store)->for_each_block([&](const BlockType* block) {
            consumer(block->uid(), block->id(), block);
        });
    }

    CtrReferenceableT create_ctr_instance(const SharedBlockConstPtr& root, ROAllocator* store, bool writable) const override {
        return allocate_shared<Log>(store->object_pools(), ROAllocatorBasePtr{}, store, root, writable);
    }

    CtrReferenceableUPtr create_ctr_instance(const ROAllocatorBasePtr& store, SharedBlockConstPtr root, bool writable) const override {
        return std::make_unique<Log>(store, store.get(), root, writable);
    }

    CtrID clone_ctr(const CtrID& name, const CtrID&, ROAllocatorBasePtr) const override {
        throw_error(make_error(ErrorCode::UNSUPPORTED, "container {}: clone_ctr() is not supported for its type", name));
    }

    CtrBlockDescription<ApiProfileT> describe_block1(const BlockID& id, ROAllocatorBasePtr store) const override
    {
        auto block = value_or_throw(store->getBlock(id));
        const auto* b = Block<Profile>::of(block.block());
        return CtrBlockDescription<ApiProfileT>(int32_t(b->size()), b->ctr_id, true, true, 0);
    }

    // The entries, added to a new log.
    bool copy_into(const CtrID& name, ROAllocatorBasePtr from, ROAllocatorBasePtr to) const override
    {
        constexpr uint64_t BATCH = MAX_BLOCK;
        auto source = open(name, from);
        const uint64_t begin = value_or_throw(source->begin());
        Log target(to, name);
        value_or_throw(target.create(begin, begin ? value_or_throw(source->term(begin - 1)) : 0));

        std::vector<LogEntry> entries;
        std::vector<uint8_t> bytes;
        auto flush = [&]() -> Expected<void> {
            std::vector<LogRecord> records;
            records.reserve(entries.size());
            size_t at = 0;
            for (const LogEntry& e: entries) {
                records.push_back(LogRecord{e.term, std::span(bytes).subspan(at, e.size), e.txn, e.kind, e.flags});
                at += e.size;
            }
            LOGOS_TRY_VOID(target.append_copies(records));
            entries.clear();
            bytes.clear();
            return {};
        };
        Expected<void> result;
        value_or_throw(source->read_pieces(begin, [&](const LogEntry& e, uint64_t at, std::span<const uint8_t> piece) {
            if (at == 0) entries.push_back(e);
            bytes.insert(bytes.end(), piece.begin(), piece.end());
            if (at + piece.size() == e.size && bytes.size() + entries.size() * sizeof(Head) >= BATCH) {
                result = flush();
            }
            return bool(result);
        }));
        value_or_throw(std::move(result));
        value_or_throw(flush());
        return true;
    }
};

template <typename Profile>
struct Factory final: CtrInstanceFactory<Profile> {
    using Base = CtrInstanceFactory<Profile>;
    using typename Base::ROAllocatorPtr;
    using typename Base::CtrID;
    using typename Base::CtrReferenceablePtr;

    CtrReferenceablePtr create_ctr_instance(const ROAllocatorPtr& store, const CtrID& name,
                                            const TypeSignature&, bool writable) const override
    {
        if (!writable) {
            throw_error(make_error(ErrorCode::REFUSED, "Can't create containers in read-only snapshots"));
        }
        auto log = std::make_unique<Container<Profile>>(store, name);
        value_or_throw(log->create(1, 0));
        return log;
    }
};

}

template <typename Profile>
template <typename ImplProfile>
void ICtrApi<EntryLog, Profile>::init_profile_metadata()
{
    static const bool done = [] {
        auto& metadata = ProfileMetadataStore<ImplProfile>::global();
        metadata.add_container_factories(make_datatype_signature<EntryLog>().name(),
                                         metadata_make_shared<entry_log::Factory<ImplProfile>>());
        metadata.add_container_operations(TypeHashV<EntryLog>, metadata_make_shared<entry_log::ContainerOps<ImplProfile>>());
        metadata.add_block_operations(TypeHashV<EntryLog>, metadata_make_shared<entry_log::BlockOps<ImplProfile>>());
        return true;
    }();
    (void)done;
}

}
