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

// The block cache (docs/swmr-aio-design.md, A3, A4): resident copies of a
// device's blocks, one cache per store, shared by its writer and its readers.
// One thread uses it (S5 D0), concurrently by its fibers: no locks, no
// atomics; a fiber that finds a block loading or being written back waits on
// the block, the fiber that started it wakes it.
//
// - A block is keyed by its position on the device. get() pins it, loading
//   it on a miss (one loader; the others wait on the entry) and validating it
//   then; create() makes a new block, zeroed and dirty, without reading.
// - Placement is buddy-like: a block's size is a power of two times the
//   device's alignment, up to max_block_size, and its position is a multiple
//   of its size. So create() finds every resident block it overlaps (freed
//   blocks, whose stale bytes must never be written back over it).
// - A pinned block is never evicted, never moves and is never written back
//   half-updated: its holder may change its bytes (the writer's own blocks).
// - The bound is in bytes. Past it, the call that grew the cache evicts
//   unpinned blocks by CLOCK; a dirty one is written to its own position
//   first (crash-safe: its extent was free at the last consistency point,
//   A4). The bound is exceeded while too much is pinned.
// - flush() writes every dirty block in position order and makes them clean
//   (step 1 of a consistency point; the barrier is the device's). A block that
//   somebody else has pinned then stays dirty, unless it is sealed or its
//   holders mark what they change (BC20): it may be changed at any time.
// - The write-back controller (docs/io-stack-design.md, I3 W2), off unless
//   set_dirty_thresholds() turns it on: past dirty_background bytes not yet
//   written, a call that dirtied a block starts writing the oldest dirty
//   unpinned blocks and does not wait; past dirty_limit, create() waits for
//   those writes. A block stays WRITING
//   while any write of it is in flight; changed (marked dirty) meanwhile, it
//   is dirty again when the write ends.
// - discard() forgets a freed block's bytes: it is never written back. A load
//   in flight there ends for its loader alone (C8).
// - prefetch() starts a block's load that nobody waits for (readahead,
//   docs/io-stack-design.md I3 R1): the block is LOADING, then CLEAN and
//   referenced (a second chance in the CLOCK sweep); the first get()
//   validates it. A failed or refused prefetch leaves nothing resident.
// - hold() keeps a block a prepared commit freed dirty and unwritten: off
//   the dirty list (not counted by dirty_bytes()), never evicted.
// - A block that leaves the cache while pinned (created over, discarded,
//   cleared) is detached: its holders keep its bytes; it is never written.
//
// Laws (tests/unit/block_cache_test.cpp):
//   C1 a pinned block's bytes are the last ones its holders wrote, or the
//      device's when it was loaded;
//   C2 get() after any evictions returns the bytes last written to the block
//      (through the cache or before it was loaded) unless it was discarded;
//   C3 after flush() the device holds every block's latest bytes, and no
//      block is dirty but those pinned by holders that may change them (BC20);
//   C4 resident_bytes() <= bound after shrink() returns with nothing pinned
//      (get() and create() shrink too, around their own pin);
//   C5 a write that ends never makes clean a block marked dirty after it
//      started (C2 holds over the controller's writes);
//   C6 after create() returns, dirty_bytes() <= dirty_limit, unless the
//      blocks over it are pinned (or their writes failed);
//   C7 a prefetched block, when got, has the device's bytes and is
//      validated as a loaded one;
//   C8 after discard() of a position no get() of it gives, and no domain is
//      given, bytes read from the device before: a load in flight too.
//
// A second level (set_domain(), docs/msqld-parallelism-design.md P3.3): a
// read context's cache takes a missed block from its domain's cache when it
// is there (its bytes were validated by the cache that put them; the call's
// validator still checks it), and puts each block it loads and validates.
// The hit path is unchanged.

#pragma once

#include <memoria/store/device/block_device.hpp>
#include <memoria/store/device/domain_cache.hpp>
#include <memoria/store/device/io_queue.hpp>

#include <memoria/fibers/mutex.hpp>

#include <array>
#include <bit>
#include <functional>
#include <utility>
#include <vector>

namespace memoria::store {

class BlockCache;

namespace detail {

struct CacheEntry {
    enum State: uint8_t { LOADING, CLEAN, DIRTY, WRITING, FAILED };

    uint64_t pos;
    AlignedBuffer bytes;
    // Pins; ERASED is added when the entry leaves the map while pinned (a
    // failed load): the unpin that leaves ERASED alone deletes it. An entry
    // that leaves the map unpinned is deleted by whoever removed it.
    int32_t pins{0};
    static constexpr int32_t ERASED = 1 << 30;
    uint8_t state{LOADING};
    bool referenced{true};
    // WRITING: marked dirty, or discarded, while the write is in flight.
    bool redirtied{false};
    bool discarded{false};
    // Loaded by prefetch() and not yet got: validated by the first get().
    bool prefetched{false};
    // Its bytes the domain's cache's (P3.3): the store's validator passed
    // them where they were loaded.
    bool from_domain{false};
    // Freed by a prepared commit: flush() leaves it dirty (R6): the commit
    // forgets it, a rollback keeps it.
    bool held{false};
    // On the cache's dirty list (DIRTY or WRITING, not discarded), oldest
    // first.
    bool listed{false};
    // What the store's sealer makes of the block before each write (0:
    // nothing; docs/merkle-design.md S2).
    uint8_t seal_kind{0};
    // Sealed by the store since it was last marked dirty (the commit's M1):
    // its write does not seal it again.
    bool sealed{false};
    // Its holders mark it dirty with each change (BC20).
    bool marks_changes{false};
    // Checked against a parent's reference (E1, docs/merkle-design.md 2.4):
    // a block loaded by its ID alone is checked when first got through one.
    bool attested{false};
    CacheEntry* dirty_prev{};
    CacheEntry* dirty_next{};
    size_t ring_index{};       // in the ring, for CLOCK
    // Fibers waiting for LOADING or WRITING to end; they hold pins.
    fibers::wait_list waiters;

    CacheEntry(uint64_t p, size_t size): pos(p), bytes(size, AlignedBuffer::Uninitialized{}) {}

    // As a new entry over the same buffer. Nothing of the block before stays:
    // it was unpinned (so nobody waits), off the dirty list and the ring.
    void renew(uint64_t p) noexcept
    {
        pos = p;
        pins = 0;
        state = LOADING;
        referenced = true;
        redirtied = discarded = prefetched = from_domain = held = listed = sealed = attested = marks_changes = false;
        seal_kind = 0;
        dirty_prev = dirty_next = nullptr;
        ring_index = 0;
    }
};

// The resident entries by position: open addressing with linear probing, at
// most half full, a removal closes the gap. A look is one multiplication and
// most often one line of memory; a commit makes some fifty.
class PositionMap {
    struct Slot {
        uint64_t pos{};
        CacheEntry* entry{};        // null: a free slot
    };
    std::vector<Slot> slots_;
    size_t size_{};
    unsigned shift_{64};

    static constexpr size_t MIN_SLOTS = 64;

    size_t home(uint64_t pos) const noexcept { return (pos * 0x9E3779B97F4A7C15ull) >> shift_; }
    size_t next(size_t at) const noexcept { return (at + 1) & (slots_.size() - 1); }

    void put(uint64_t pos, CacheEntry* entry) noexcept
    {
        size_t at = home(pos);
        while (slots_[at].entry) {
            at = next(at);
        }
        slots_[at] = Slot{pos, entry};
    }

    void rehash(size_t slots)
    {
        std::vector<Slot> old = std::exchange(slots_, std::vector<Slot>(slots));
        shift_ = 64 - std::countr_zero(slots);
        for (const Slot& slot: old) {
            if (slot.entry) {
                put(slot.pos, slot.entry);
            }
        }
    }

public:
    PositionMap() { rehash(MIN_SLOTS); }

    size_t size() const noexcept { return size_; }

    // Null: no entry at `pos`.
    CacheEntry* find(uint64_t pos) const noexcept
    {
        for (size_t at = home(pos); slots_[at].entry; at = next(at)) {
            if (slots_[at].pos == pos) {
                return slots_[at].entry;
            }
        }
        return nullptr;
    }

    // `pos` has no entry.
    void insert(uint64_t pos, CacheEntry* entry)
    {
        if ((size_ + 1) * 2 > slots_.size()) {
            rehash(slots_.size() * 2);
        }
        put(pos, entry);
        size_++;
    }

    void erase(uint64_t pos) noexcept
    {
        size_t at = home(pos);
        while (slots_[at].entry && slots_[at].pos != pos) {
            at = next(at);
        }
        if (!slots_[at].entry) {
            return;
        }
        // The entries after it that a probe would no longer reach move back.
        const size_t mask = slots_.size() - 1;
        for (size_t from = next(at); slots_[from].entry; from = next(from)) {
            if (((from - home(slots_[from].pos)) & mask) >= ((from - at) & mask)) {
                slots_[at] = slots_[from];
                at = from;
            }
        }
        slots_[at] = Slot{};
        size_--;
    }
};

}

// A pin on a resident block: move-only; the last pin's release makes the
// block evictable.
class CachePin {
public:
    CachePin() = default;
    CachePin(CachePin&& other) noexcept:
        cache_(std::exchange(other.cache_, nullptr)), entry_(std::exchange(other.entry_, nullptr))
    {}
    CachePin& operator=(CachePin&& other) noexcept {
        if (this != &other) {
            reset();
            cache_ = std::exchange(other.cache_, nullptr);
            entry_ = std::exchange(other.entry_, nullptr);
        }
        return *this;
    }
    CachePin(const CachePin&) = delete("a pin is moved; clone() takes another one");
    CachePin& operator=(const CachePin&) = delete("a pin is moved; clone() takes another one");
    ~CachePin() noexcept { reset(); }

    explicit operator bool() const noexcept { return entry_ != nullptr; }

    uint8_t* data() const noexcept { return entry_->bytes.data(); }
    size_t size() const noexcept { return entry_->bytes.size(); }
    uint64_t pos() const noexcept { return entry_->pos; }
    std::span<uint8_t> span() const noexcept { return {data(), size()}; }
    bool dirty() const noexcept;

    // The block is sealed by the cache's sealer, as `kind`, before each of
    // its writes (docs/merkle-design.md S2).
    void set_seal_kind(uint8_t kind) const noexcept { entry_->seal_kind = kind; }
    uint8_t seal_kind() const noexcept { return entry_->seal_kind; }
    // The store sealed the block's bytes (M1) and changes them no more
    // without marking it dirty: its writes skip the sealer.
    void mark_sealed() const noexcept { entry_->sealed = true; }
    // Whoever holds the block marks it dirty with each change, and does not
    // wait between the two: a write while it is held can make it clean
    // (BC20). Without this it stays dirty.
    void set_marks_changes() const noexcept { entry_->marks_changes = true; }
    // The block was checked against a parent's reference (E1).
    bool attested() const noexcept { return entry_->attested; }
    void mark_attested() const noexcept { entry_->attested = true; }
    // As mark_sealed(), and the references of its parents get this seal from
    // the same commit: there is nothing left to check it against.
    void mark_sealed_and_attested() const noexcept { entry_->sealed = entry_->attested = true; }

    // Another pin on the same block.
    CachePin clone() const noexcept;
    void reset() noexcept;

private:
    friend class BlockCache;
    CachePin(BlockCache* cache, detail::CacheEntry* entry) noexcept: cache_(cache), entry_(entry) {}

    BlockCache* cache_{};
    detail::CacheEntry* entry_{};
};

struct BlockCacheStats {
    uint64_t hits{};
    uint64_t misses{};          // loads from the device
    uint64_t creates{};
    uint64_t evictions{};
    uint64_t write_backs{};     // dirty blocks written by eviction
    uint64_t write_back_batches{}; // the plugs of those writes (W3)
    uint64_t flushed{};         // dirty blocks written by flush()
    uint64_t background{};      // dirty blocks written by the controller
    uint64_t throttled{};       // create() calls that waited past dirty_limit
    uint64_t prefetches{};      // prefetch() loads started
    uint64_t prefetch_hits{};   // get()s of a prefetched block
    uint64_t sealed{};          // seals made before writes (S2)
    uint64_t domain_hits{};     // misses served by the domain's cache (P3.3)
    uint64_t rereads{};         // loads that failed their validation and were read once more
};

class BlockCache {
public:
    // Called on every load, before the block is visible; an error fails the
    // get() (and the block is not cached).
    using Validator = std::function<Expected<void>(uint64_t pos, std::span<const uint8_t> bytes)>;

    // Called before every write of a block whose seal kind is not 0 (S2):
    // writes the block's seal into its bytes. Never fails.
    using Sealer = std::function<void(uint8_t kind, std::span<uint8_t> bytes)>;

    // bound: bytes (0: keep nothing unpinned, the zero-bound oracle).
    BlockCache(BlockDevice& device, size_t bound, Validator validator = {}, size_t max_block_size = 1 << 20);
    // Over a driver of the caller's (an asynchronous one: S5's ring driver,
    // a test's simulation).
    BlockCache(IoDriver& driver, size_t bound, Validator validator = {}, size_t max_block_size = 1 << 20);
    ~BlockCache() noexcept;

    BlockCache(const BlockCache&) = delete("a cache is owned by its store");
    BlockCache& operator=(const BlockCache&) = delete("a cache is owned by its store");

    // The queue the cache's reads and writes go through (docs/io-stack-design.md):
    // loads one request each, flush() and write-backs plugged and merged.
    IoQueue& queue() noexcept { return queue_; }

    // The block of `size` bytes at `pos`, pinned; loaded and validated on a
    // miss (by the cache's validator, then by this call's). A block that fails
    // it is read once more: the device has the last word. A resident block
    // at `pos` of another size is a programming error.
    Expected<CachePin> get(uint64_t pos, size_t size, const Validator& validator = {});

    // A new block at `pos`: zeroed (unless `zero` is false: the caller writes
    // every byte, a copy), dirty, pinned; the resident blocks it overlaps
    // leave the cache (detached when pinned).
    Expected<CachePin> create(uint64_t pos, size_t size, bool zero = true);

    // The device's bytes of [pos, pos + out.size()) with the resident blocks'
    // bytes over them: what a reader of the store sees. Aligned as read().
    Expected<void> read_through(uint64_t pos, std::span<uint8_t> out);

    // Marks a pinned block dirty (a block that was clean and is changed).
    void mark_dirty(const CachePin& pin) noexcept;

    // A freed block: its bytes are forgotten, never written back. A pinned
    // one stays readable to its holders, clean; one being loaded is its
    // loader's only (readahead's: nobody's).
    void discard(uint64_t pos) noexcept;

    // A block a prepared commit frees (R6, docs/raw-device-design.md):
    // flush() does not write it while held. Its commit discards it; a
    // rollback releases it, dirty as it was.
    void hold(uint64_t pos, bool held) noexcept;

    // Starts loading the block of `size` bytes at `pos` without waiting
    // (READAHEAD class); false when it overlaps a resident block (or one
    // prefetched before: a damaged node can name overlapping children) or
    // the cache is too small for readahead (a bound under 64 such blocks).
    // Never fails: a failure is the get()'s, later.
    bool prefetch(uint64_t pos, size_t size) noexcept;

    // The prefetches made while a batch lives go to the queue together, in
    // one plug, when it ends: adjacent blocks are read by one transfer (a
    // walk's next leaves, allocated in order, are). A batch inside another
    // adds to the outer one. A batch is its fiber's: another fiber's
    // prefetches meanwhile are submitted at once.
    class PrefetchBatch {
    public:
        explicit PrefetchBatch(BlockCache& cache) noexcept;
        ~PrefetchBatch() noexcept;
        PrefetchBatch(const PrefetchBatch&) = delete("a batch belongs to the walk that prefetches");
        PrefetchBatch& operator=(const PrefetchBatch&) = delete("a batch belongs to the walk that prefetches");
    private:
        BlockCache& cache_;
        IoQueue::Plug plug_;
        bool outer_;
    };

    // Writes every dirty block, in position order; they become clean (but
    // see BC20, above).
    // `then`: a PREFLUSH write entered after them, only if all were written
    // (IoQueue::start_chain(), or one wait more). Its status is its own, by
    // its `done`; it never ran when this fails.
    Expected<void> flush(IoRequest* then = nullptr);

    // Writes every dirty block and `header`, a plain write, in any order;
    // one FLUSH follows when all these writes have ended. `header` may have
    // landed when this fails, and when its own status does: whoever reads it
    // checks the blocks. `barrier_failed` of it: the FLUSH did.
    Expected<void> flush_with(IoRequest& header);

    // Waits until no write is in flight (TR: a discard submitted while a
    // write-back of a block of its range flies could be overtaken by it).
    void wait_writes();
    size_t writes_in_flight() const noexcept { return writing_; }

    // Evicts until within the bound (or nothing more is evictable).
    Expected<void> shrink();

    // Every block dropped without writing (pinned ones detached). For a store
    // that closes without a consistency point (its dirty blocks are not needed).
    // Waits first for the calls other fibers are inside (a get() waiting for
    // its load): the destructor's too, so a store closed under a reader frees
    // nothing that reader resumes into (ER4).
    void clear() noexcept;

    void set_sealer(Sealer sealer) { sealer_ = std::move(sealer); }

    void set_bound(size_t bound) noexcept { bound_ = bound; }
    size_t bound() const noexcept { return bound_; }
    size_t resident_bytes() const noexcept { return resident_; }

    // The write-back controller's thresholds, in bytes; 0 (the default): off.
    // On the SWMR store's commits it costs more than it saves (S6: the
    // consistency point's sorted, merged writes beat its scattered ones).
    void set_dirty_thresholds(size_t background, size_t limit) noexcept;
    // The second level (a read context's: its blocks are never dirty); null:
    // none. The domain's cache outlives this one.
    void set_domain(DomainCache* domain) noexcept { domain_ = domain; }
    size_t dirty_background() const noexcept { return dirty_background_; }
    size_t dirty_limit() const noexcept { return dirty_limit_; }

    // Blocks not yet written (dirty or being written), and their bytes.
    size_t dirty_count() const noexcept { return dirty_count_; }
    size_t dirty_bytes() const noexcept { return dirty_bytes_; }
    // The controller's writes in flight.
    size_t background_in_flight() const noexcept { return bg_in_flight_; }
    // prefetch() loads in flight.
    size_t prefetches_in_flight() const noexcept { return pf_in_flight_; }
    // Reads that went to the device: misses and gets of prefetched blocks.
    // A walk reads ahead while this grows (a warm walk does not).
    uint64_t cold_reads() const noexcept { return misses_ + prefetch_hits_; }
    bool resident(uint64_t pos) const;

    // The bytes of the block at `pos`, null unless a get() of `size` bytes
    // would return them as they are: resident, loaded, validated and checked
    // against a reference. Not pinned: they stay until the next call that
    // may load or create a block (get(), create(), prefetch(), shrink()) or
    // suspend. `dirty`: a block its holder changes in place.
    struct Resident {
        uint8_t* bytes{};
        bool dirty{};
    };
    Resident peek(uint64_t pos, size_t size) noexcept
    {
        detail::CacheEntry* e = peek_entry(pos, size);
        return e ? Resident{e->bytes.data(), e->state == detail::CacheEntry::DIRTY} : Resident{};
    }
    // The same, pinned; an empty pin for null.
    CachePin peek_pin(uint64_t pos, size_t size) noexcept
    {
        detail::CacheEntry* e = peek_entry(pos, size);
        if (!e) {
            return {};
        }
        e->pins++;
        return CachePin(this, e);
    }
    BlockCacheStats stats() const noexcept;

    // Of the get() that has just failed: its block was discarded meanwhile,
    // and other bytes may be there by now. Nothing is wrong with the device.
    bool failed_discarded() const noexcept { return failed_discarded_; }

private:
    friend class CachePin;

    detail::CacheEntry* peek_entry(uint64_t pos, size_t size) noexcept
    {
        detail::CacheEntry* e = map_.find(pos);
        if (!e || e->bytes.size() != size || e->prefetched || e->state == detail::CacheEntry::LOADING ||
            e->state == detail::CacheEntry::FAILED || !(e->attested || e->state == detail::CacheEntry::DIRTY)) {
            return nullptr;
        }
        e->referenced = true;
        return e;
    }

    struct BackgroundWrite;
    struct PrefetchRead;

    void insert(detail::CacheEntry* entry) noexcept;
    // S2: the entry's seal, before its bytes go to a write.
    void seal_for_write(detail::CacheEntry* entry) noexcept;
    void list_dirty(detail::CacheEntry* entry) noexcept;
    void unlist_dirty(detail::CacheEntry* entry) noexcept;
    // Marks a resident entry dirty (redirtied when WRITING).
    void set_dirty(detail::CacheEntry* entry) noexcept;
    // A write of the entry ended: DIRTY when redirtied or failed, CLEAN
    // otherwise; its waiters are woken. Pinned by the writer, unpinned here.
    void end_write(detail::CacheEntry* entry, bool written) noexcept;
    // The controller: starts writes past dirty_background (no wait).
    void start_background() noexcept;
    void background_done(BackgroundWrite* write, Expected<void>&& status) noexcept;
    void collect_background() noexcept;
    void prefetch_done(PrefetchRead* read, Expected<void>&& status) noexcept;
    // Until the controller's writes and the prefetches in flight have ended.
    void wait_background();
    // flush(), or flush_with() (`together`).
    Expected<void> write_dirty(IoRequest* then, bool together);
    Expected<void> throttle();
    void erase(detail::CacheEntry* entry) noexcept;
    // A LOADING entry out of the map: its loader and its waiters hold it.
    void detach_loading(detail::CacheEntry* entry) noexcept;
    // Erases an entry: returned to delete when unpinned, detached (and null
    // returned) otherwise.
    detail::CacheEntry* remove(detail::CacheEntry* entry) noexcept;
    // Removes the resident block at `pos` if it overlaps [from, to); waits
    // out a write-back first.
    // True when it waited (other fibers may have run).
    bool remove_overlapping(uint64_t pos, uint64_t from, uint64_t to) noexcept;
    // Needs nothing of the cache: a detached entry outlives it.
    static void unpin(detail::CacheEntry* entry) noexcept;
    Expected<void> after_grow();
    // One eviction: a clean block is dropped, a dirty one is set WRITING,
    // pinned and added to `writes` (write_back() finishes it); false:
    // nothing evictable.
    bool evict_one(std::vector<detail::CacheEntry*>& writes);
    // Writes the blocks evict_one() chose, in one plug, and drops the ones
    // nobody pinned meanwhile.
    Expected<void> write_back(std::vector<detail::CacheEntry*>& writes);

    // Dirty blocks an eviction writes in one plug, at most.
    static constexpr size_t WRITE_BACK_BATCH = 256;

    IoQueue queue_;
    Validator validator_;
    DomainCache* domain_{};
    uint64_t domain_hits_{};
    uint64_t rereads_{};
    bool failed_discarded_{};
    Sealer sealer_;
    size_t max_block_size_;

    // The calls that may suspend (get, create, read_through, flush, shrink)
    // in progress.
    size_t users_{};
    struct Use {
        BlockCache& cache;
        explicit Use(BlockCache& c) noexcept: cache(c) { cache.users_++; }
        ~Use() noexcept { cache.users_--; }
        Use(const Use&) = delete("one use per call");
    };

    // Some resident block overlaps [pos, pos + size).
    bool overlaps_resident(uint64_t pos, size_t size) const noexcept;
    size_t bound_;
    size_t resident_{0};
    detail::PositionMap map_;
    std::vector<detail::CacheEntry*> ring_;
    size_t hand_{};

    // Entries that left the cache, their buffers with them, for the next
    // ones of the size: a commit makes as many blocks as it frees.
    static constexpr size_t MAX_SPARE = 32;
    static constexpr size_t MAX_SPARE_SIZE = 64 * 1024;
    std::array<std::vector<detail::CacheEntry*>, 17> spare_;
    detail::CacheEntry* new_entry(uint64_t pos, size_t size);
    // Of an entry nobody pins, out of the map.
    void free_entry(detail::CacheEntry* entry) noexcept;

    // How many resident blocks there are of each size, by its log2. A search
    // for a larger block over a position is one lookup a size; it leaves out
    // the sizes with no block. [0] counts the blocks that do not start at a
    // multiple of their size (IDs of a damaged store): while there is one,
    // no size is left out.
    std::array<size_t, 64> resident_sizes_{};
    static size_t size_slot(const detail::CacheEntry* entry) noexcept;
    bool may_hold_size(size_t size) const noexcept;

    size_t dirty_background_{};
    size_t dirty_limit_{};
    detail::CacheEntry* dirty_head_{};

    // flush()'s lists, their capacity kept from one to the next.
    struct FlushItem {
        IoRequest request;
        detail::CacheEntry* entry;
        Expected<void> status;
    };
    std::vector<detail::CacheEntry*> flush_dirty_;
    std::vector<FlushItem> flush_items_;
    std::vector<IoRequest*> flush_requests_;
    detail::CacheEntry* dirty_tail_{};
    size_t dirty_count_{};
    size_t dirty_bytes_{};
    size_t writing_{};               // entries WRITING
    fibers::wait_list writes_done_;  // writing_ came to 0
    size_t bg_bytes_{};         // dirty bytes the controller is writing
    size_t bg_in_flight_{};
    std::vector<BackgroundWrite*> bg_done_;
    size_t pf_in_flight_{};
    IoQueue::Plug* pf_plug_{};
    fibers::FiberId pf_owner_{};     // the fiber whose batch pf_plug_ is
    std::vector<PrefetchRead*> pf_done_;

    uint64_t hits_{0}, misses_{0}, creates_{0}, evictions_{0}, write_backs_{0}, write_back_batches_{0}, flushed_{0};
    uint64_t background_{0}, throttled_{0}, prefetches_{0}, prefetch_hits_{0};
    uint64_t sealed_{0};
};

}
