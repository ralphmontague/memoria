
// Copyright 2020-2025 Victor Smirnov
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

#include <memoria/store/swmr/common/swmr_store_counters.hpp>
#include <memoria/store/swmr/common/writer_state.hpp>
#include <memoria/store/device/execution_id.hpp>
#include <memoria/store/internal/writer.hpp>
#include <memoria/store/swmr/common/swmr_store_smart_ptr.hpp>
#include <memoria/store/swmr/common/swmr_store_readonly_snapshot_base.hpp>
#include <memoria/store/swmr/common/swmr_store_writable_snapshot_base.hpp>

#include <memoria/store/swmr/common/swmr_store_history_view.hpp>
#include <memoria/store/swmr/common/swmr_store_history_tree.hpp>

#include <memoria/store/swmr/common/lite_allocation_map.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>

#include <memoria/core/tools/span.hpp>
#include <memoria/core/memory/ptr_cast.hpp>

#include <logos/writ/stringify.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <mutex>
#include <deque>
#include <map>
#include <bit>
#include <unordered_set>
#include <functional>

namespace memoria {

namespace detail {

struct FileLockHandler {
    virtual ~FileLockHandler() noexcept;
    virtual void unlock() = 0;

    // An exclusive lock for a writer, opening the file O_RDWR.
    static std::unique_ptr<FileLockHandler> lock_file(const char* name, bool create);

    // A shared lock for an inspector, opening the file O_RDONLY. It
    // conflicts with a writer's exclusive lock and not with other inspectors.
    static std::unique_ptr<FileLockHandler> lock_file_shared(const char* name);
};

}

template <typename Profile>
class SWMRStoreBase: public ISWMRStore<ApiProfile<Profile>>, public ReferenceCounterDelegate<Profile> {

protected:
    using Base = ISWMRStore<ApiProfile<Profile>>;

    using typename Base::ReadOnlySnapshotPtr;
    using typename Base::WritableSnapshotPtr;
    using typename Base::SnapshotID;
    using typename Base::SequenceID;

    using ApiProfileT = ApiProfile<Profile>;

    using WritableSnapshotT = SWMRStoreWritableSnapshotBase<Profile>;

    using SWMRReadOnlySnapshotPtr     = SnpSharedPtr<SWMRStoreReadOnlySnapshotBase<Profile>>;
    using SWMRWritableSnapshotPtr     = SnpSharedPtr<WritableSnapshotT>;
    using SWMRWritableSnapshotWeakPtr = SnpWeakPtr<SWMRStoreWritableSnapshotBase<Profile>>;

    using SnapshotDescriptorT = SnapshotDescriptor<Profile>;
    using CDescrPtr = typename SnapshotDescriptorT::SharedPtrT;

    using BlockID = ProfileBlockID<Profile>;
    using CtrID = ProfileCtrID<Profile>;

    using SuperblockT = SWMRSuperblock<Profile>;
    using CounterBlockT = SWMRCounterBlock<Profile>;

    using CounterStorageT = CounterStorage<Profile>;
    using RemovingBlockConsumerFn = std::function<void (const BlockID&, const AllocationMetadata<ApiProfileT>&)>;

    using AllocationMetadataT = AllocationMetadata<ApiProfileT>;

public:
    static constexpr size_t  BASIC_BLOCK_SIZE = 4096;

protected:
    static constexpr size_t  HEADER_SIZE = BASIC_BLOCK_SIZE * 2;
    static constexpr int32_t ALLOCATION_MAP_LEVELS    = ICtrApi<AllocationMap, ApiProfileT>::LEVELS;
    static constexpr int32_t ALLOCATION_MAP_SIZE_STEP = ICtrApi<AllocationMap, ApiProfileT>::ALLOCATION_SIZE * BASIC_BLOCK_SIZE;

    // A counter block is 64 KiB, an allocation unit of level 4 (format 3; a
    // top-level unit, 1 MiB, before): two areas of them (A10) fit a store of
    // 2 MiB, and one holds the counters of ~6 MiB of a store.
    static constexpr int32_t COUNTER_BLOCK_LEVEL = 4;
    static constexpr size_t  COUNTER_BLOCK_SIZE  = BASIC_BLOCK_SIZE << COUNTER_BLOCK_LEVEL;
    static constexpr size_t  MB = 1024*1024;

    static_assert(sizeof(SWMRSuperblock<Profile>) <= 4096, "Check superblock size!");

    AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> allocation_pool_{SuperblockT::alc_pool_data_capacity()};

    mutable fibers::recursive_mutex history_mutex_;
    mutable fibers::recursive_mutex writer_mutex_;

    using LockGuard     = std::lock_guard<fibers::recursive_mutex>;

    HistoryTree<Profile> history_tree_;

    std::unordered_set<SnapshotID> removing_persistent_snapshots_;

    template <typename> friend class SWMRStoreReadonlySnapshotBase;
    template <typename> friend class SWMRStoreWritableSnapshotBase;
    template <typename> friend class SWMRStoreSnapshotBase;

    SWMRBlockCounters<Profile> block_counters_;

    // Inspection open (SWMRParams::inspect()): nothing may write to the
    // store's device; it is opened read-only.
    bool read_only_{false};
    // An OLTP store's read context's (SWMRParams::read_context()).
    bool read_context_{false};
    // It shows blocks that fail their validation. A read context is a reader as any: its load fails.
    bool inspects() const noexcept { return read_only_ && !validating_open_ && !read_context_; }
    uint64_t context_head_pos_{};       // set_context_head(); 0: the header's

    // CL2 (docs/msqld-cluster-design.md): the open drops the last
    // consistency point (SWMRParams::rollback_last_consistency_point()), and
    // the decision on a head a two-phase prepare left
    // (SWMRParams::resolve_in_doubt()).
    bool open_rollback_last_cp_{false};
    SWMRParams::InDoubtResolver in_doubt_resolver_;

public:
    // A read context's open (before do_open_store()): the snapshot of the
    // published point it starts at. The header slots give the store's own
    // parameters only: the writer may be at a later point, and one of a
    // single flush has its header on the device before its blocks.
    void set_context_head(uint64_t superblock_pos) noexcept {
        context_head_pos_ = superblock_pos;
    }

    // CL2: the options of an open (before do_open_store()).
    void set_open_options(const SWMRParams& params)
    {
        open_rollback_last_cp_ = params.is_rollback_last_consistency_point();
        in_doubt_resolver_ = params.in_doubt_resolver();
    }
protected:

    // P3.1 (docs/msqld-parallelism-design.md): the read contexts of other
    // threads; made at the first ask (reader_hub()). The writer publishes
    // its consistency points there and keeps their announcements.
    std::shared_ptr<OLTPReaderHub> reader_hub_;
    // The open's own walks (history, BlockMap, counters) validate what they
    // load even in an inspection (ST5 is about what is inspected after it):
    // a damaged node crashed the open.
    bool validating_open_{false};
    // An inspection's blocks that failed their load validation, by file
    // position: given only to InspectRawReads (ST5).
    std::unordered_map<uint64_t, std::string> inspected_corrupt_;
    // B14: a consistency point loaded at an open (or made by the init) has
    // no start time; its timeout counts from the store's open.
    int64_t opened_at_{getTimeInMillis()};

    // The header superblock was not clean when the store was opened.
    bool needs_recovery_{false};

    // In an inspection open block counters are loaded only from a clean
    // store; a writable open always has them.
    bool has_block_counters_{true};

    uint64_t cp_allocation_threshold_{100 * 1024 * 1024 / 4096};
    uint64_t cp_snapshots_threshold_{10000};
    uint64_t cp_timeout_{1000}; // 1 second

    logos::writ::WritCtr store_params_;
    std::vector<uint8_t> header_metadata_;      // set_header_metadata()

    bool active_writer_{false};
    // The fiber the active writer's mutations are allowed from: the one
    // that began it, or the last that prepared, committed or rolled it back
    // (docs/write-transactions.md, W3).
    store::ExecutionId writer_owner_{};

    // W1 (docs/merkle-design.md 2.5): the open writer that records the seals
    // of its blocks the cache writes; null when none records.
    WritableSnapshotT* seal_recorder_{};
    // The commits' M1 and M2 counts, since the open (SWMRCacheStats).
    uint64_t m1_sealed_total_{};
    uint64_t m2_rereads_total_{};

public:
    void set_seal_recorder(WritableSnapshotT* writer) noexcept { seal_recorder_ = writer; }
    void clear_seal_recorder(WritableSnapshotT* writer) noexcept {
        if (seal_recorder_ == writer) {
            seal_recorder_ = nullptr;
        }
    }
    void note_sealing(uint64_t m1_sealed, uint64_t m2_rereads) noexcept {
        m1_sealed_total_ += m1_sealed;
        m2_rereads_total_ += m2_rereads;
    }
protected:

    std::unique_ptr<LiteAllocationMap<ApiProfileT>> allocations_;

    // See ISWMRStore::set_pool_refill_limit().
    uint64_t pool_refill_limit_{Base::NO_POOL_REFILL_LIMIT};

    // Discards of free space (docs/raw-device-design.md, R3): the policy, the
    // blocks freed since the last pass, and the runs the last pass found free
    // (sorted [begin, end) in 4 KiB blocks): they are discarded already.
    SWMRTrimPolicy trim_{};
    uint64_t freed_since_trim_{};
    std::vector<std::pair<uint64_t, uint64_t>> trimmed_;

    // QUEUE reclamation (docs/oltp-store-design.md, P3): the eviction queue is
    // in each snapshot (docs/oltp-eviction-queue-design.md), not here.
    SWMRReclamation reclamation_{SWMRReclamation::COUNTERS};

    // O7 (docs/oltp-store-design.md): a snapshot older than the last young
    // entry released is no longer readable, whether the writer that released
    // it committed or not: it may have reused the blocks (E9 of
    // docs/oltp-eviction-queue-design.md). While a writer releases,
    // young_releasing_through_ is the head. Under the history mutex.
    SequenceID young_released_through_{};
    SequenceID young_releasing_through_{};
    // O7: the blocks committed since the last consistency point, by raw
    // allocation metadata. Empty after an open: every block is old then.
    ska::flat_hash_set<uint64_t> born_since_cp_;

    // QUEUE: of these the ones the head reaches, with their seals, and not
    // the snapshots' superblocks (docs/oltp-single-flush-design.md, SF3).
    SWMRNewBlocks new_since_cp_{};
    // An open found a header slot of an older format: the first consistency
    // point after it writes the other slot in the current one.
    bool older_slots_{false};
    // SWMRParams::single_flush().
    bool single_flush_{false};
    // The last consistency point an open left, and why; empty: none.
    U8String dropped_point_;
    // The point an open that says so is at; 0: none was left.
    uint64_t left_at_point_{};

    // docs/confirmed-points-design.md: asked for (SWMRParams::confirmed_apart()),
    // and on, from the end of the open or the creation.
    bool confirmed_apart_{false};
    bool confirming_{false};
    // docs/shown-commits-design.md: SWMRParams::shown_apart(). The commit
    // that read contexts open: in use, as the confirmed one, which is it or
    // a later one. Under the history mutex.
    bool shown_apart_{false};
    CDescrPtr shown_;
    // The last confirmed commit, and those after it, oldest first. Each is
    // in use (SnapshotDescriptor::ref()): what it reaches is kept, since it
    // may be the one to go back to. Under the history mutex.
    CDescrPtr confirmed_;
    std::deque<CDescrPtr> unconfirmed_;
    // The highest number of a commit that was taken back: none after it has
    // that one or a lower one.
    SequenceID dropped_through_{};

    // CC1 (docs/msqld-concurrency-design.md): a writer between the start
    // of its prepare and its commit or rollback, and a flush_head()
    // running. Neither starts while the other runs: both write consistency
    // points, and a writer's prepare reads the last one.
    bool writer_preparing_{false};
    bool head_flushing_{false};
    fibers::mutex cp_wait_mutex_;
    fibers::condition_variable cp_wait_cv_;

    // ConsistencyPoint::AUTO makes every commit a consistency point
    // (IOLTPStore::set_async(false)).
    bool sync_commits_{false};

    // The bound of the store's growth in bytes, 0 for none
    // (docs/swmr-file-growth-design.md, G2).
    uint64_t max_file_size_{};

public:
    uint64_t max_file_size() const noexcept {
        return max_file_size_;
    }

    void set_max_file_size(uint64_t bytes) noexcept {
        max_file_size_ = bytes;
    }

    // The size the device can grow to at most (BlockDevice::max_size()).
    virtual uint64_t device_max_size() const noexcept {
        return ~uint64_t{0};
    }

    // The file grows to `new_size` bytes (a no-op if it is that large). A
    // store whose device can't grow fails.
    virtual Expected<void> grow_file(uint64_t new_size) {
        return make_error(ErrorCode::UNSUPPORTED, "This store can't grow to {} bytes", new_size);
    }

    SWMRReclamation reclamation() const noexcept {
        return reclamation_;
    }

    bool is_queue_mode() const noexcept {
        return reclamation_ == SWMRReclamation::QUEUE;
    }

    // Before the store is initialized: the mode of a store being created.
    void set_reclamation(SWMRReclamation mode) noexcept {
        reclamation_ = mode;
        has_block_counters_ = mode == SWMRReclamation::COUNTERS;
    }

    bool sync_commits() const noexcept {
        return sync_commits_;
    }

    void set_sync_commits(bool value) noexcept {
        sync_commits_ = value;
    }

    // E5 (docs/oltp-eviction-queue-design.md): how many blocks of the queue's
    // vector a commit that queues `queued` releases at most: a long reader's
    // end leaves hundreds of thousands. Four times its own at least, so the
    // queue drains. No bound when the store can't grow by what would wait:
    // that must not become OUT_OF_SPACE.
    static constexpr uint64_t RELEASE_PORTION = 4096;

    uint64_t release_limit(const SWMREvictionTail& tail, uint64_t queued)
    {
        const uint64_t limit = std::max<uint64_t>(RELEASE_PORTION, queued * 4);
        if (tail.stored() <= limit) {
            return ~uint64_t{0};
        }
        uint64_t bound = device_max_size();
        if (max_file_size_ > 0) {
            bound = std::min(bound, max_file_size_);
        }
        if (bound != ~uint64_t{0})
        {
            const uint64_t size = buffer_size();
            if (bound < size || (bound - size) / BASIC_BLOCK_SIZE < tail.stored_l0()) {
                return ~uint64_t{0};
            }
        }
        return limit;
    }

    // What the queue's entries wait for (E3): the head, the consistency
    // points and the snapshots readers have, of this process and of the read
    // contexts (P3.1).
    struct LiveSnapshots {
        SequenceID oldest;
        SequenceID head;
        std::vector<SequenceID> in_use;

        bool releases_old(SequenceID sequence) const noexcept {
            return sequence <= oldest;
        }
        // Young entries are reached by the snapshots in (after, sequence).
        bool releases_young(SequenceID after, SequenceID sequence) const noexcept
        {
            return sequence <= head && std::none_of(in_use.begin(), in_use.end(), [&](SequenceID seq) {
                return seq > after && seq < sequence;
            });
        }
    };

    // `young`: the queue has young entries. Until young_released_through()
    // no snapshot before the head is opened by its ID: a reader that came
    // after this look is not in it (an open checks again once it is a use).
    LiveSnapshots begin_release(bool young)
    {
        LiveSnapshots live;
        {
            LockGuard lock(history_mutex_);
            if (young) {
                young_releasing_through_ = history_tree_.head_sequence();
            }
            live.oldest = history_tree_.oldest_live_sequence();
            live.head = history_tree_.head_sequence();
            history_tree_.for_each_in_use([&](SequenceID seq) { live.in_use.push_back(seq); });
        }
        if (reader_hub_) {
            live.oldest = std::min<SequenceID>(live.oldest, reader_hub_->oldest_announced());
            // A consistency point reaches no young entry, a commit that was
            // shown before a point had it may. The one that is shown now is
            // in use above. A context that announces one after this look sees
            // that another is shown, and takes that.
            if (shown_apart_ && young) {
                reader_hub_->for_each_announced([&](uint64_t seq) { live.in_use.push_back(seq); });
            }
        }
        return live;
    }

    // A prepare has released young entries through commit `sequence` (0:
    // none). A rollback does not take it back.
    void young_released_through(SequenceID sequence)
    {
        LockGuard lock(history_mutex_);
        young_released_through_ = std::max(young_released_through_, sequence);
        young_releasing_through_ = 0;
    }

    bool born_since_cp(const AllocationMetadataT& alc) const {
        return born_since_cp_.count(alc.raw_data()) > 0;
    }

    // P3.1: the store's side of its read contexts, made at the first ask
    // with the last consistency point as the published head. The writer's
    // thread.
    std::shared_ptr<OLTPReaderHub> reader_hub(std::string path)
    {
        check_if_open();
        if (MMA_UNLIKELY(read_only_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Read contexts are of a writable store"));
        }
        if (!reader_hub_) {
            LockGuard lock(history_mutex_);
            // The point before the last is confirmed when the last is not.
            auto cp = shown_ ? shown_ :
                      point_confirmed() ? history_tree_.consistency_point1() : history_tree_.consistency_point2();
            reader_hub_ = std::make_shared<OLTPReaderHub>(std::move(path), OLTPReaderHub::Head{
                cp->sequence_id(), cp->superblock_ptr(), buffer_size()
            }, damage_);
            // A store of branches: the heads durable now (at or before the
            // consistency point).
            if (!is_queue_mode()) {
                reader_hub_->publish(OLTPReaderHub::Head{cp->sequence_id(), cp->superblock_ptr(), buffer_size()},
                                     published_branch_heads(cp->sequence_id()));
            }
        }
        return reader_hub_;
    }

    // The branches' heads at or before `through` (a consistency point's
    // sequence): what a store of branches publishes. Under the history mutex.
    std::vector<std::pair<std::string, OLTPReaderHub::Head>> published_branch_heads(uint64_t through)
    {
        std::vector<std::pair<std::string, OLTPReaderHub::Head>> heads;
        history_tree_.for_each_branch_head([&](const U8String& name, const CDescrPtr& d) {
            if (d && uint64_t(d->sequence_id()) <= through) {
                heads.emplace_back(name.to_std_string(), OLTPReaderHub::Head{uint64_t(d->sequence_id()), d->superblock_ptr(), buffer_size()});
            }
        });
        return heads;
    }

    // A read context's store (an inspection open of a QUEUE store): the
    // consistency point at `superblock_pos` becomes its head, as a commit
    // attaches one. The heads before it go when no snapshot holds them.
    void follow_consistency_point(uint64_t superblock_pos, uint64_t file_size)
    {
        check_if_open();
        if (MMA_UNLIKELY(!read_only_ || !read_context_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Only a read context's store follows consistency points"));
        }
        follow_file_size(file_size);
        LockGuard lock(history_mutex_);
        auto head = history_tree_.head();
        if (head && head->superblock_ptr() == superblock_pos) {
            return;
        }
        auto sb = get_superblock(superblock_pos);
        // A store of branches' context goes between the branches' heads: one
        // it followed before is in its history still (or gone, if evicted).
        if (auto known = history_tree_.get(sb->snapshot_id())) {
            history_tree_.make_head(known);
            history_tree_.prepare_eviction([](const auto&) {});
            cleanup_eviction_queue();
            return;
        }
        auto descr = history_tree_.new_snapshot_descriptor(superblock_pos, sb.get(), "main");
        descr->set_parent(head.get());
        history_tree_.prepare_eviction([](const auto&) {});
        cleanup_eviction_queue();
        history_tree_.attach_snapshot(descr, true);
        history_tree_.forget_consistency_point2();
    }

    // A read context's store whose file named another consistency point
    // than the published one: the history starts again at `superblock_pos`
    // (HistoryTree::restart_at). Before any snapshot is opened.
    void restart_at_consistency_point(uint64_t superblock_pos, uint64_t file_size)
    {
        check_if_open();
        if (MMA_UNLIKELY(!read_only_ || !read_context_)) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "Only a read context's store follows consistency points"));
        }
        follow_file_size(file_size);
        LockGuard lock(history_mutex_);
        auto sb = get_superblock(superblock_pos);
        auto descr = history_tree_.new_snapshot_descriptor(superblock_pos, sb.get(), "main");
        history_tree_.restart_at(descr);
    }

    // The sequences of the snapshots in use (a read context's announcement).
    std::vector<uint64_t> in_use_sequences() const
    {
        LockGuard lock(history_mutex_);
        std::vector<uint64_t> r;
        history_tree_.for_each_in_use([&](SequenceID seq) { r.push_back(seq); });
        return r;
    }

    // The least sequence of a snapshot in use; OLTPReaderHub::NONE if none.
    uint64_t oldest_in_use() const
    {
        LockGuard lock(history_mutex_);
        uint64_t oldest = OLTPReaderHub::NONE;
        history_tree_.for_each_in_use([&](SequenceID seq) { oldest = std::min<uint64_t>(oldest, seq); });
        return oldest;
    }

    uint64_t head_sequence_id() const
    {
        LockGuard lock(history_mutex_);
        return history_tree_.head_sequence();
    }

    // A read context's device grows with its writer's (P3.1).
    virtual void follow_file_size(uint64_t) {}

    // The head's snapshot, with the store's internals.
    SWMRReadOnlySnapshotPtr open_head_snapshot()
    {
        check_if_open();
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
        }
        return do_open_readonly(head);
    }

    // The blocks waiting in the eviction queue.
    uint64_t eviction_queue_blocks()
    {
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
        }
        return head ? get_superblock(head->superblock_ptr())->evc_queue_size() : 0;
    }

    using Base::flush;

    void set_trim(const SWMRTrimPolicy& policy) override {
        LockGuard lock(writer_mutex_);
        trim_ = policy;
    }

    uint64_t trim(uint64_t min_run) override
    {
        check_if_open();
        throw_if_read_only();
        LockGuard lock(writer_mutex_);
        if (MMA_UNLIKELY(active_writer_)) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "trim() runs between transactions: a writer snapshot is active; commit or roll it back first"
            ));
        }
        // The space free in memory may be reached by the consistency point
        // on disk (refuse_writers()): nothing is discarded.
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }
        return value_or_throw(trim_pass(min_run ? min_run : trim_.min_run));
    }

    // Whether the policy discards: AUTO asks the device.
    bool trim_enabled() const {
        return trim_.mode == SWMRTrimMode::ON || (trim_.mode == SWMRTrimMode::AUTO && trims_by_default());
    }

    // Blocks free in the map now, or born in the writer and removed by it:
    // nothing reaches them, and their cached bytes are dropped, never written
    // back (docs/raw-device-design.md, R6). The store reuses them at once, so
    // this is no stronger than a reuse.
    virtual void forget_blocks(Span<const AllocationMetadataT>) {}
    virtual void hold_blocks(Span<const AllocationMetadataT>, bool) {}

    // AUTO's answer: a raw partition trims, a file does not (R3).
    virtual bool trims_by_default() const { return false; }

    // Discards the runs ([begin, end) in 4 KiB blocks) and waits for them
    // all (D4). The default device can't tell its medium: nothing.
    virtual Expected<void> discard_runs(Span<const std::pair<uint64_t, uint64_t>>) { return {}; }

    // A pass over the head's free runs of at least `min_run` bytes, the ones
    // the last pass found not discarded again (D1-D4). The bytes discarded.
    // The pass reads the head's allocation map: a read error is its result
    // too, not an exception (a commit runs it after the snapshot is
    // attached, where nothing may throw).
    Expected<uint64_t> trim_pass(uint64_t min_run)
    {
        auto run = catch_as_error([&] { return trim_pass_unchecked(min_run); });
        if (!run) {
            return std::unexpected(std::move(run.error()));
        }
        return std::move(*run);
    }

    Expected<uint64_t> trim_pass_unchecked(uint64_t min_run)
    {
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
        }
        if (!head) {
            return uint64_t{};
        }
        const uint64_t min_blocks = std::max<uint64_t>(1, div_up(min_run, BASIC_BLOCK_SIZE));

        // Free in the head's map, or held by the pool (set in the map, but
        // reached by nothing and written before it is read): D1.
        auto runs = do_open_readonly(head)->free_runs(1);
        allocation_pool_.for_each([&](const AllocationMetadataT& alc) {
            runs.emplace_back(alc.position(), alc.limit());
        });
        std::sort(runs.begin(), runs.end());
        {
            std::vector<std::pair<uint64_t, uint64_t>> merged;
            for (const auto& r: runs) {
                if (!merged.empty() && merged.back().second >= r.first) {
                    merged.back().second = std::max(merged.back().second, r.second);
                }
                else {
                    merged.push_back(r);
                }
            }
            std::erase_if(merged, [&](const auto& r) { return r.second - r.first < min_blocks; });
            runs = std::move(merged);
        }


        // What the last pass did not discard: each run less the last runs
        // (both sorted and disjoint).
        std::vector<std::pair<uint64_t, uint64_t>> todo;
        uint64_t bytes{};
        auto t = trimmed_.begin();
        for (const auto& run: runs)
        {
            uint64_t from = run.first;
            while (t != trimmed_.end() && t->second <= from) {
                ++t;
            }
            for (auto u = t; u != trimmed_.end() && u->first < run.second; ++u) {
                if (u->first > from) {
                    todo.emplace_back(from, u->first);
                }
                from = std::max(from, u->second);
            }
            if (from < run.second) {
                todo.emplace_back(from, run.second);
            }
        }
        for (const auto& r: todo) {
            bytes += (r.second - r.first) * BASIC_BLOCK_SIZE;
        }
        freed_since_trim_ = 0;
        if (!todo.empty()) {
            LOGOS_TRY_VOID(discard_runs(Span<const std::pair<uint64_t, uint64_t>>(todo.data(), todo.size())));
        }
        trimmed_ = std::move(runs);
        return bytes;
    }

    void set_pool_refill_limit(uint64_t extra_blocks) override {
        LockGuard lock(writer_mutex_);
        pool_refill_limit_ = extra_blocks;
    }

    uint64_t pool_refill_limit() const {
        return pool_refill_limit_;
    }

    SWMRStoreBase() {
        store_params_ = writ_ok(logos::writ::WritCtr::make(), "store parameters");

        // ER3: a history entry's position (in 4K blocks) is past the header
        // slots and inside the store (0 or 1 loaded a header slot as a
        // snapshot's superblock; one past the file was the device's
        // INVALID_ARGUMENT, a huge one wrapped).
        history_tree_.set_superblock_fn([&](uint64_t file_pos){
            if (MMA_UNLIKELY(file_pos < HEADER_SIZE / BASIC_BLOCK_SIZE ||
                             file_pos >= this->buffer_size() / BASIC_BLOCK_SIZE)) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "A history entry's superblock is at {} (4K blocks): outside of the store of {} bytes",
                    file_pos, this->buffer_size()));
            }
            return this->get_superblock(file_pos * BASIC_BLOCK_SIZE);
        });
        history_tree_.set_mutex(&history_mutex_);
    }

    void set_store_params(logos::writ::WritCtr&& doc)
    {
        store_params_ = std::move(doc);
        header_metadata_.clear();
    }

    // The store's parameters into a header slot's superblock: their image is
    // made once (it was 5% of a durable commit of one row).
    void set_header_metadata(SuperblockT* header)
    {
        if (header_metadata_.empty()) {
            header->set_metadata_doc(store_params_);
            const auto image = header->metadata();
            header_metadata_.assign(image.begin(), image.end());
        }
        else {
            std::memcpy(header->metadata().data(), header_metadata_.data(), header_metadata_.size());
        }
    }

    // A writer's record of the blocks it allocates (born_), kept between
    // writers: its capacity, not a heap allocation per writer.
    ArenaBuffer<AllocationMetadataT> spare_born_;
    ArenaBuffer<AllocationMetadataT> take_born_buffer() noexcept {
        return std::move(spare_born_);
    }
    void return_born_buffer(ArenaBuffer<AllocationMetadataT>&& buffer) noexcept {
        buffer.clear();
        spare_born_ = std::move(buffer);
    }

    // A writer's state of its blocks, for the next writer.
    using WriterStateT = WriterState<
        BlockID, AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS>, CtrID, AllocationMetadataT,
        PinnedShared<typename ProfileStoreType<Profile>::Shared>, CtrInstancePool<Profile>
    >;
    SpareWriterState<WriterStateT> spare_writer_state_;
    // QUEUE: the cost of one leaf of the allocation map of commit `sequence`,
    // 0 if not known (docs/allocation-pool.md, L): read through the map's
    // root, which a commit may otherwise not need. The writer's.
    uint64_t map_leaf_cost(SequenceID sequence) const noexcept {
        return map_leaf_cost_sequence_ == sequence ? map_leaf_cost_ : 0;
    }
    void set_map_leaf_cost(SequenceID sequence, uint64_t cost) noexcept {
        map_leaf_cost_sequence_ = sequence;
        map_leaf_cost_ = cost;
    }
    SequenceID map_leaf_cost_sequence_{};
    uint64_t map_leaf_cost_{};

    SpareWriterState<WriterStateT>& spare_writer_state() noexcept { return spare_writer_state_; }

    auto& allocation_pool()  {
        return allocation_pool_;
    }

    auto& history_tree()  {
        return history_tree_;
    }

    auto& history_mutex()  {
        return history_mutex_;
    }

    uint64_t cp_allocation_threshold() const override {
        LockGuard lock(history_mutex_);
        return cp_allocation_threshold_;
    }

    uint64_t cp_snapshot_threshold() const override {
        LockGuard lock(history_mutex_);
        return cp_snapshots_threshold_;
    }

    uint64_t set_cp_allocation_threshold(uint64_t value) override {
        LockGuard lock(history_mutex_);
        auto tmp = cp_allocation_threshold_;
        cp_allocation_threshold_ = value;
        return tmp;
    }

    uint64_t set_cp_snapshot_threshold(uint64_t value) override {
        LockGuard lock(history_mutex_);
        auto tmp = cp_snapshots_threshold_;
        cp_snapshots_threshold_ = value;
        return tmp;
    }

    int64_t cp_timeout() const override {
        LockGuard lock(history_mutex_);
        return cp_timeout_;
    }

    int64_t set_cp_timeout(int64_t value) override
    {
        LockGuard lock(history_mutex_);
        auto tmp = cp_timeout_;
        cp_timeout_ = value;
        return tmp;
    }

    virtual void close() override = 0;

    virtual void flush_data(bool async = false) = 0;
    virtual void flush_header(bool async = false) = 0;

    virtual void check_if_open() = 0;

    virtual SWMRReadOnlySnapshotPtr do_open_readonly(CDescrPtr snapshot_descr) = 0;
    virtual SWMRWritableSnapshotPtr do_create_writable(
            CDescrPtr consistency_point,
            CDescrPtr head,
            CDescrPtr parent,
            CDescrPtr snapshot_descr
    ) = 0;

    virtual SWMRWritableSnapshotPtr do_open_writable(
            CDescrPtr snapshot_descr,
            RemovingBlockConsumerFn fn, bool force = false) = 0;

    virtual SWMRWritableSnapshotPtr do_create_writable_for_init(CDescrPtr snapshot_descr) = 0;
    virtual SharedPtr<SWMRStoreBase<Profile>> self_ptr()  = 0;
    virtual void store_superblock(SuperblockT* superblock, uint64_t sb_slot) = 0;

    // Every dirty block written and durable, then `header` (a private copy,
    // copy_superblock()) written to the slot and durable. When it throws, the
    // header may have landed only if every block did. With a header whose
    // list is UNFLUSHED all are written in any order, then durable, and the
    // header may have landed without the blocks: the list tells.
    virtual void store_consistency_point(SuperblockT* header, uint64_t sb_slot) = 0;

    // A rollback after prepare() wrote a consistency point's header: the
    // slot is made unusable (and flushed) before anything can reuse the
    // rolled-back snapshot's blocks, so a crash opens the store at the
    // consistency point before it, which the allocator still protects.
    virtual void invalidate_header_slot(uint64_t sb_slot) = 0;
    virtual SharedSBPtr<SuperblockT> get_superblock(uint64_t file_pos) = 0;
    // What is wrong with a block of a header's list, read from the device
    // past the cache, or empty (docs/oltp-single-flush-design.md, 3). The
    // device's error, thrown, if it can't be read.
    virtual U8String listed_block_problem(const SWMRNewBlocks::Entry& entry, bool is_superblock) = 0;
    // What the device has taken is durable when this returns.
    virtual void flush_device() = 0;
    // On the device when it returns, and not flushed there: a crash may lose them.
    virtual void write_dirty_blocks() = 0;
    // A private copy of a superblock: a header slot's bytes to be (A5).
    virtual SharedSBPtr<SuperblockT> copy_superblock(const SuperblockT* superblock) = 0;
    virtual SharedSBPtr<CounterBlockT> get_counter_block(uint64_t file_pos) = 0;
    // A counter block about to be written whole: not read first.
    virtual SharedSBPtr<CounterBlockT> new_counter_block(uint64_t file_pos) = 0;
    virtual uint64_t buffer_size() = 0;

    virtual void do_flush() = 0;

    virtual ReadOnlySnapshotPtr flush(FlushType ft) override
    {
        LockGuard lock(writer_mutex_);
        check_if_open();
        throw_if_read_only();

        bool clean;
        {
            LockGuard rlock(history_mutex_);
            clean = history_tree_.is_clean();
        }

        if (!clean)
        {
            auto ii = create_system_snapshot();
            ::memoria::store::internal::commit(ii, ConsistencyPoint::YES);
            return DynamicPointerCast<ISWMRStoreReadOnlySnapshot<ApiProfileT>>(ii);
        }
        else {
            return ReadOnlySnapshotPtr{};
        }
    }

    U8String dropped_point() const override {
        return dropped_point_;
    }

    // CC1 (docs/msqld-concurrency-design.md): the last commit made durable
    // without the writer's lock, an open writer staying open. It writes
    // what a consistency point at that commit would have: the dirty blocks
    // and a barrier, the head's superblock with the next consistency point
    // sequence and the eviction queue's committed entries, into the next
    // header slot. False: the head is a consistency point already. Waits
    // while a writer prepares (to its commit or rollback). QUEUE only: in
    // COUNTERS mode the frees deferred to a consistency point are done by
    // a commit that makes one.
    bool flush_head()
    {
        check_if_open();
        throw_if_read_only();
        if (MMA_UNLIKELY(!is_queue_mode())) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "flush_head() is of a store with QUEUE reclamation; flush() makes a consistency point here"));
        }
        auto head_is_cp = [&] {
            LockGuard lock(history_mutex_);
            auto head = history_tree_.head();
            return !head || head == history_tree_.consistency_point1();
        };
        if (head_is_cp()) {
            return false;
        }
        {
            std::unique_lock lk(cp_wait_mutex_);
            cp_wait_cv_.wait(lk, [&]{ return !writer_preparing_ && !head_flushing_; });
            head_flushing_ = true;
        }
        struct Done {
            SWMRStoreBase& s;
            ~Done() {
                {
                    std::lock_guard lk(s.cp_wait_mutex_);
                    s.head_flushing_ = false;
                }
                s.cp_wait_cv_.notify_all();
            }
        } done{*this};

        CDescrPtr head, cp1;
        {
            LockGuard lock(history_mutex_);
            head = history_tree_.head();
            cp1 = history_tree_.consistency_point1();
        }
        if (!head || head == cp1) {
            return false;
        }
        check_point_confirmed();
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }

        try {
            auto sb = get_superblock(head->superblock_ptr());
            SequenceID seq = sb->consistency_point_sequence_id();
            if (cp1) {
                auto cp_sb = get_superblock(cp1->superblock_ptr());
                seq = std::max(seq, cp_sb->consistency_point_sequence_id());
            }
            sb->set_consistency_point_sequence_id(seq + 1);
            head->refresh_descriptor(sb.get());

            const uint64_t sb_slot = sb->consistency_point_sequence_id() % 2;
            sb->set_clean_status();
            sb->build_superblock_description();
            sb.flush();

            auto sb0 = copy_superblock(sb.get());
            set_header_metadata(sb0.get());
            SWMRNewBlocks blocks = new_since_cp_;
            list_new_blocks(sb0.get(), sb.get(), blocks, single_flush_);
            store_consistency_point(sb0.get(), sb_slot);
            upgrade_other_slot(sb_slot);
        }
        catch (const std::exception& ex) {
            // The header may or may not have landed: the blocks the
            // writers would reuse now may be the ones it reaches.
            refuse_writers(fmt::format("a consistency point of the head failed ({}); open the store again", ex.what()));
            throw;
        }

        // The blocks committed up to the head are durable: none is young.
        born_since_cp_.clear();
        new_since_cp_.clear();
        {
            LockGuard lock(history_mutex_);
            history_tree_.make_consistency_point(head);
            publish_point();
        }
        return true;
    }

    // Whether the last consistency point has confirmed commits only
    // (docs/confirmed-points-design.md, 2): another one may be made, and
    // the read contexts may open it.
    bool point_confirmed() const
    {
        if (MMA_LIKELY(!confirming_)) {
            return true;
        }
        LockGuard lock(history_mutex_);
        return history_tree_.consistency_point1()->sequence_id() <= confirmed_->sequence_id();
    }

    void check_point_confirmed() const
    {
        if (MMA_UNLIKELY(!point_confirmed())) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "No consistency point can be made: the last one has commits that are not confirmed"));
        }
    }

    // QUEUE: the last consistency point to the read contexts, if it is
    // confirmed; show() does it in a store with shown_apart(). Under the
    // history mutex.
    void publish_point()
    {
        if (reader_hub_ && !shown_apart_ && point_confirmed()) {
            auto cp = history_tree_.consistency_point1();
            reader_hub_->publish(OLTPReaderHub::Head{cp->sequence_id(), cp->superblock_ptr(), buffer_size()});
        }
    }

    // From here on commits wait for confirm(). The point before the last is
    // the confirmed commit; without one, as in a new store, the last is
    // (docs/confirmed-points-design.md, 5).
    void begin_confirming()
    {
        if (!confirmed_apart_ || read_only_) {
            return;
        }
        LockGuard lock(history_mutex_);
        confirming_ = true;
        confirmed_ = history_tree_.head();
        if (const CDescrPtr before = history_tree_.consistency_point2()) {
            hold_unconfirmed(confirmed_);
            confirmed_ = before;
        }
        confirmed_->ref();
        if (shown_apart_) {
            shown_ = confirmed_;
            shown_->ref();
        }
    }

    void hold_unconfirmed(const CDescrPtr& commit)
    {
        commit->ref();
        unconfirmed_.push_back(commit);
    }

    Expected<void> check_confirming()
    {
        LOGOS_TRY_VOID(catch_as_error([&]{ check_if_open(); }));
        if (!confirming_) {
            return make_error(ErrorCode::UNSUPPORTED,
                "The store's commits are confirmed as they are made: open it with SWMRParams::confirmed_apart()");
        }
        return {};
    }

    Expected<void> confirm(const SnapshotID& commit)
    {
        LOGOS_TRY_VOID(check_confirming());
        LockGuard lock(history_mutex_);
        if (confirmed_->snapshot_id() == commit) {
            return {};
        }
        auto ii = std::find_if(unconfirmed_.begin(), unconfirmed_.end(), [&](const CDescrPtr& d) {
            return d->snapshot_id() == commit;
        });
        if (ii == unconfirmed_.end()) {
            return make_error(ErrorCode::CONFLICT,
                "Commit {} does not wait to be confirmed: a later one is, or it was taken back", commit);
        }
        // Their count goes first: what lets a descriptor go looks at it.
        confirmed_->unref();
        for (auto jj = unconfirmed_.begin(); jj != ii; ++jj) {
            (*jj)->unref();
        }
        confirmed_ = *ii;
        unconfirmed_.erase(unconfirmed_.begin(), ii + 1);
        publish_point();
        return {};
    }

    uint64_t unconfirmed() const
    {
        LockGuard lock(history_mutex_);
        return unconfirmed_.size();
    }

    Expected<ReadOnlySnapshotPtr> open_confirmed()
    {
        LOGOS_TRY_VOID(check_confirming());
        return catch_as_error([&]() -> ReadOnlySnapshotPtr { return open_copied_snapshot(); });
    }

    Expected<ReadOnlySnapshotPtr> open_point()
    {
        LOGOS_TRY_VOID(check_confirming());
        return catch_as_error([&]() -> ReadOnlySnapshotPtr {
            const CDescrPtr point = [&] {
                LockGuard lock(history_mutex_);
                return history_tree_.consistency_point1();
            }();
            return do_open_readonly(point);
        });
    }

    uint64_t blocks_since_point() const noexcept { return born_since_cp_.size(); }

    // docs/shown-commits-design.md, 2.
    Expected<ReadOnlySnapshotPtr> show()
    {
        LOGOS_TRY_VOID(check_confirming());
        if (!shown_apart_) {
            return make_error(ErrorCode::UNSUPPORTED,
                "The store's commits are shown by its consistency points: open it with SWMRParams::shown_apart()");
        }
        return catch_as_error([&]() -> ReadOnlySnapshotPtr { return do_show(); });
    }

    // What copy_to() copies: the last confirmed commit, which both points of
    // the copy have.
    CDescrPtr copied_commit() const
    {
        LockGuard lock(history_mutex_);
        return confirming_ ? confirmed_ : history_tree_.head();
    }

    SWMRReadOnlySnapshotPtr open_copied_snapshot()
    {
        check_if_open();
        return do_open_readonly(copied_commit());
    }

    // docs/confirmed-points-design.md, 4.
    Expected<bool> go_back()
    {
        LOGOS_TRY_VOID(check_confirming());
        return catch_as_error([&]() -> bool { return do_go_back(); });
    }

    // A new commit's number: the one after its parent's, and after those
    // that were taken back.
    SequenceID next_sequence(SequenceID after_parent) const noexcept {
        return std::max<SequenceID>(after_parent, dropped_through_ + 1);
    }

private:
    ReadOnlySnapshotPtr do_show()
    {
        CDescrPtr commit;
        {
            LockGuard lock(history_mutex_);
            commit = confirmed_;
            commit->ref();
        }
        struct Used {
            SWMRStoreBase& s;
            const CDescrPtr& commit;
            ~Used() {
                LockGuard lock(s.history_mutex_);
                commit->unref();
            }
        } used{*this, commit};
        auto snapshot = do_open_readonly(commit);
        const auto is_newer = [&] { return commit->sequence_id() > shown_->sequence_id(); };
        {
            LockGuard lock(history_mutex_);
            if (!is_newer()) {
                return snapshot;
            }
        }

        // The writer goes on meanwhile: what it frees is not of this commit.
        // So does a flush_head(), whose flush is not waited for. It may
        // change this commit's superblock while it is written here, and
        // writes it again: a context reads it until it is whole
        // (read_superblock_again()).
        write_dirty_blocks();

        LockGuard lock(history_mutex_);
        if (is_newer())
        {
            // The new one is named before the old one is let go: a context
            // that announced the old one too late finds that out.
            if (reader_hub_) {
                reader_hub_->publish(OLTPReaderHub::Head{commit->sequence_id(), commit->superblock_ptr(), buffer_size()});
            }
            commit->ref();
            shown_->unref();
            shown_ = commit;
        }
        return snapshot;
    }

    bool do_go_back()
    {
        // As a writer: none begins meanwhile, and no flush_head() runs.
        writer_mutex_.lock();
        check_no_writers();
        struct Unlock {
            SWMRStoreBase& s;
            ~Unlock() { s.unlock_writer(); }
        } unlock{*this};
        begin_preparing();
        struct EndPreparing {
            SWMRStoreBase& s;
            ~EndPreparing() { s.end_preparing(); }
        } end{*this};

        std::deque<CDescrPtr> dropped;
        bool drops_point = false;
        uint64_t point_slot = 0;
        while (true)
        {
            const CDescrPtr to = copied_commit();
            // What can fail and changes nothing.
            auto sb = get_superblock(to->superblock_ptr());
            if (MMA_UNLIKELY(sb->snapshot_id() != to->snapshot_id())) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "The confirmed commit is snapshot {}, and block {} has the superblock of snapshot {}",
                    to->snapshot_id(), to->superblock_ptr() / BASIC_BLOCK_SIZE, sb->snapshot_id()));
            }
            check_loaded_evictions(sb.get());
            decltype(allocation_pool_) pool{SuperblockT::alc_pool_data_capacity()};
            pool.load(sb->allocation_pool_data(), HEADER_SIZE / BASIC_BLOCK_SIZE, sb->file_size() / BASIC_BLOCK_SIZE);

            // From here nothing suspends until the store is at `to`.
            LockGuard lock(history_mutex_);
            if (unconfirmed_.empty()) {
                return false;
            }
            if (confirmed_ != to) {
                continue;       // confirm() came during the read
            }
            for (const CDescrPtr& d: unconfirmed_) {
                if (MMA_UNLIKELY(d->uses() > 1)) {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "Commit {} can't be taken back: somebody reads it", d->snapshot_id()));
                }
            }
            // If it is dropped there is one before it: section 2.
            const CDescrPtr point = history_tree_.consistency_point1();
            drops_point = point->sequence_id() > to->sequence_id();
            point_slot = point->consistency_point_sequence_id() % 2;

            dropped.swap(unconfirmed_);
            dropped_through_ = std::max(dropped_through_, dropped.back()->sequence_id());
            history_tree_.go_back(to, dropped);
            allocation_pool_ = pool;
            // Which blocks `to` has that the last point has not is known
            // where it is that point only: else the next one takes two
            // flushes. born_since_cp_ stays: what of it `to` does not reach
            // is free there.
            if (history_tree_.is_clean()) {
                new_since_cp_.clear();
            }
            else {
                new_since_cp_.lose();
            }
            break;
        }

        // The blocks of the dropped commits may stay in the cache: a new one
        // takes the place of what is there (BlockCache::create()).
        if (drops_point)
        {
            try {
                invalidate_header_slot(point_slot);
            }
            catch (const std::exception& ex) {
                refuse_writers(fmt::format(
                    "the header of a point that was taken back could not be invalidated ({}); open the store again",
                    ex.what()));
                throw;
            }
        }
        return true;
    }

public:

    // CC1: a writer's prepare waits for a flush_head() running and holds
    // the next one off until its commit or rollback.
    void begin_preparing()
    {
        std::unique_lock lk(cp_wait_mutex_);
        cp_wait_cv_.wait(lk, [&]{ return !head_flushing_; });
        writer_preparing_ = true;
    }

    void end_preparing() noexcept
    {
        {
            std::lock_guard lk(cp_wait_mutex_);
            writer_preparing_ = false;
        }
        cp_wait_cv_.notify_all();
    }

    // The sequence of the last consistency point: a writer's prepare
    // starts its superblock's from it.
    SequenceID last_cp_sequence()
    {
        CDescrPtr cp1;
        {
            LockGuard lock(history_mutex_);
            cp1 = history_tree_.consistency_point1();
        }
        return cp1 ? cp1->consistency_point_sequence_id() : 0;
    }

    CDescrPtr last_consistency_point()
    {
        LockGuard lock(history_mutex_);
        return history_tree_.consistency_point1();
    }

    virtual Optional<std::vector<SnapshotID>> snapshots(U8StringView branch) override
    {
        using ResultT = Optional<std::vector<SnapshotID>>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto head_opt = history_tree_.get_branch_head(branch);
        if (head_opt)
        {
            std::vector<SnapshotID> snapshots;

            CDescrPtr node = head_opt.get();
            while (node) {
                snapshots.push_back(node->snapshot_id());
                node = node->parent();
            }

            return ResultT{snapshots};
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<SnapshotID> parent(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<SnapshotID>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            if (descr->parent()) {
                return ResultT{descr->parent()->snapshot_id()};
            }
            else {
                return ResultT{};
            }
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<bool> is_transient(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<bool>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            return ResultT{descr->is_transient()};
        }
        else {
            return ResultT{};
        }
    }

    virtual Optional<bool> is_system_snapshot(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<bool>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            CDescrPtr descr = descr_opt.get();
            return ResultT{descr->is_system_snapshot()};
        }
        else {
            return ResultT{};
        }
    }


    virtual Optional<std::vector<SnapshotID>> children(const SnapshotID& snapshot_id) override
    {
        using ResultT = Optional<std::vector<SnapshotID>>;

        check_if_open();
        LockGuard lock(history_mutex_);

        auto descr_opt = history_tree_.get(snapshot_id);
        if (descr_opt)
        {
            std::vector<SnapshotID> snapshots;

            for (auto chl: descr_opt.get()->children()) {
                snapshots.push_back(chl->snapshot_id());
            }

            return ResultT{snapshots};
        }
        else {
            return ResultT{};
        }
    }

    virtual ReadOnlySnapshotPtr open(const SnapshotID& snapshot_id, bool open_transient_snapshots) override
    {
        check_if_open();
        if (!open_transient_snapshots) {
            return open_persistent(snapshot_id);
        }
        else
        {
            // ST6: no writer's mutex (it is held from begin() to the commit:
            // a reader fiber waited for the whole transaction). The checks
            // run before the open and again after it, as the open may
            // suspend on I/O while a writer prepares; once open, the reader
            // is a use the writer sees.
            auto snapshot = [&]{
                LockGuard rlock(history_mutex_);
                return history_tree_.get(snapshot_id);
            }();

            if (!snapshot) {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Can't find snapshot {}", snapshot_id));
            }

            check_transient_readable(snapshot.get(), snapshot_id);
            auto ro = open_readonly(snapshot.get());
            check_transient_readable(snapshot.get(), snapshot_id);
            return ro;
        }
    }

    void check_transient_readable(const SnapshotDescriptorT* snapshot, const SnapshotID& snapshot_id)
    {
        if (is_queue_mode())
        {
            LockGuard rlock(history_mutex_);
            if (snapshot->sequence_id() < history_tree_.oldest_live_sequence() ||
                snapshot->sequence_id() < young_released_through_ ||
                snapshot->sequence_id() < young_releasing_through_) {
                throw_error(make_error(ErrorCode::CONFLICT, 
                    "Snapshot {} is no longer readable: the OLTP store frees what only older snapshots reach",
                    snapshot_id
                ));
            }
        }

        // Evicted by a prepared writer: its blocks are free already (the
        // commit removes it from the history).
        if (snapshot->is_evicting()) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "Snapshot {} is being evicted by the writer's commit", snapshot_id));
        }
    }



    ReadOnlySnapshotPtr open_persistent(const SnapshotID& snapshot_id)
    {
        auto snapshot = [&]{
            LockGuard lock(history_mutex_);
            return history_tree_.get(snapshot_id);
        }();

        if (snapshot)
        {
            if (!snapshot.get()->is_transient()) {
                return open_readonly(snapshot.get());
            }
            else {
                throw_error(make_error(ErrorCode::CONFLICT, "Requested snapshot {} is not persistent", snapshot_id));
            }
        }
        else {
            throw_error(make_error(ErrorCode::NOT_FOUND, "Can't find snapshot {}", snapshot_id));
        }
    }



    virtual ReadOnlySnapshotPtr open() override {
        return open("main");
    }


    virtual ReadOnlySnapshotPtr open(U8StringView branch) override
    {
        check_if_open();

        auto descr = get_branch_head_read_sync(branch);

        if (descr) {
            return do_open_readonly(descr.get());
        }
        else {
            throw_error(make_error(ErrorCode::NOT_FOUND, "Branch '{}' is not found", branch));
        }
    }

    virtual std::vector<U8String> branches() override
    {
        check_if_open();
        LockGuard lock(history_mutex_);
        return history_tree_.branch_names();
    }

    virtual int64_t count_volatile_snapshots() override {
        LockGuard lock(history_mutex_);
        return history_tree_.count_volatile_snapshots();
    }

    // The writers (docs/write-transactions.md: write()'s, through
    // WriterAccess; this class's own begin() and branch_from() for the
    // store's code).
    WritableSnapshotPtr begin_writer() override { return begin(); }
    WritableSnapshotPtr begin_writer(U8StringView branch) override { return begin(branch); }
    WritableSnapshotPtr branch_from_writer(U8StringView source, U8StringView branch_name) override {
        return branch_from(source, branch_name);
    }
    WritableSnapshotPtr branch_from_writer(const SnapshotID& snapshot_id, U8StringView branch_name) override {
        return branch_from(snapshot_id, branch_name);
    }

    WritableSnapshotPtr begin() {
        return begin("main");
    }


    // Continues the branch from its head. A branch that does not exist yet
    // starts from main's head.
    WritableSnapshotPtr begin(U8StringView branch)
    {
        check_if_open();

        if (MMA_UNLIKELY(is_queue_mode() && branch != U8StringView("main"))) {
            throw_error(make_error(ErrorCode::UNSUPPORTED,
                "An OLTP store (QUEUE reclamation) has one branch, 'main': can't begin '{}'", branch));
        }

        return branch_from_impl(branch, branch, true);
    }

    CDescrPtr create_snapshot_descriptor(U8StringView branch_name)
    {
        auto snapshot_descriptor = history_tree_.new_snapshot_descriptor(branch_name);

        snapshot_descriptor->set_start_time(getTimeInMillis());

        {
            LockGuard lock(history_mutex_);
            snapshot_descriptor->set_allocated_basic_blocks_threshold(cp_allocation_threshold_);
            snapshot_descriptor->set_snapshots_threshold(cp_snapshots_threshold_);
            snapshot_descriptor->set_cp_timeout(cp_timeout_);
        }

        return snapshot_descriptor;
    }

    // A writer of branch_name from `from`: a branch that exists continues
    // from its head only (another start would give it two heads), and an
    // OLTP store has one branch.
    // A snapshot's superblock holds its branch's name in its metadata
    // (SWMRSuperblock::METADATA_SIZE, 1536 bytes, with the rest).
    static constexpr size_t MAX_BRANCH_NAME_BYTES = 1024;

    void check_branch_start(U8StringView branch_name, const CDescrPtr& from)
    {
        if (MMA_UNLIKELY(branch_name.size() > MAX_BRANCH_NAME_BYTES || branch_name.size() == 0)) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "branch_from: a branch name is 1 to {} bytes; this one has {}",
                MAX_BRANCH_NAME_BYTES, branch_name.size()));
        }
        CDescrPtr head;
        {
            LockGuard lock(history_mutex_);
            if (auto h = history_tree_.get_branch_head(branch_name)) {
                head = h.get();
            }
        }
        if (MMA_UNLIKELY(is_queue_mode() && !(head && head == from))) {
            throw_error(make_error(ErrorCode::UNSUPPORTED, "This store (QUEUE reclamation) has one branch, 'main'"));
        }
        if (MMA_UNLIKELY(head && head != from)) {
            throw_error(make_error(ErrorCode::CONFLICT,
                "branch_from: branch '{}' exists; begin('{}') continues it", branch_name, branch_name));
        }
    }

    void check_no_writers()
    {
        if (MMA_UNLIKELY(active_writer_)) {
            writer_mutex_.unlock();
            if (writer_owner_ == store::ExecutionId::current()) {
                // W4: a write() inside a write() of the same store.
                throw_error(make_error(ErrorCode::CONFLICT, "A write transaction of this store is already running on this fiber"));
            }
            throw_error(make_error(ErrorCode::CONFLICT, "Another writer snapshot is still active. Commit/rollback it first."));
        }
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            writer_mutex_.unlock();
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }
        active_writer_ = 1;
        writer_owner_ = store::ExecutionId::current();
    }


    // A writer made without the lock (the store's creation, its own
    // maintenance writers) has no owner to check.
    bool is_writer_owner() const noexcept {
        return !active_writer_ || writer_owner_ == store::ExecutionId::current();
    }

    // A rolled-back consistency point's header could not be invalidated: on
    // disk it may be the last one, and a commit now would reuse the blocks
    // it reaches. No writer runs until the store is opened again (an open
    // finds the consistency points as they are); readers go on.
    void refuse_writers(std::string reason) noexcept {
        if (writer_refusal_.empty()) {      // the first says what happened
            writer_refusal_ = std::move(reason);
        }
    }

    std::string writers_refused() const override { return writer_refusal_; }

    // What the store and its read contexts found bad on the disk.
    std::shared_ptr<store::BlockDamage> damage_ = std::make_shared<store::BlockDamage>();

    [[gnu::cold]] void note_damage(const Error& why, uint64_t pos, uint64_t size) noexcept
    {
        const bool unread = has_error_code(why, ErrorCode::IO);
        if (!unread && !has_error_code(why, ErrorCode::CORRUPT_DATA)) return;
        try {
            damage_->note({.why = memoria::to_string(why), .pos = pos, .size = size, .unread = unread});
        }
        catch (...) {}          // no memory: the next one
    }

    // Of a writer that is open already: refused as a new one is.
    void check_writers_taken()
    {
        if (MMA_UNLIKELY(!writer_refusal_.empty())) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store takes no writers: {}", writer_refusal_));
        }
    }

    // Releases the writer lock taken by check_no_writers(). A writable
    // snapshot releases it when it is committed, rolled back or destroyed,
    // and the creation paths release it when creating the snapshot fails,
    // so a second release is a no-op.
    std::string writer_refusal_;

    void unlock_writer()
    {
        if (active_writer_) {
            active_writer_ = 0;
            writer_owner_ = store::ExecutionId{};
            writer_mutex_.adopt();
            writer_mutex_.unlock();
        }
    }

    // ST1: the writer lock is the writer snapshot's, not the fiber's that
    // began it: prepare(), commit() and rollback() on another fiber (a
    // writer handed over, or dropped there) take it over first (an unlock
    // by a context that did not own it panicked).
    void adopt_writer() noexcept
    {
        if (active_writer_) {
            writer_owner_ = store::ExecutionId::current();
            writer_mutex_.adopt();
        }
    }

    WritableSnapshotPtr branch_from(U8StringView source, U8StringView branch_name) {
        return branch_from_impl(source, branch_name, false);
    }

    // or_main: begin(branch): the branch continued, or started from main's
    // head when it has none. Decided under the writer's mutex (decided
    // before, another fiber's writer that made or removed the branch
    // meanwhile failed it with CONFLICT or NOT_FOUND).
    WritableSnapshotPtr branch_from_impl(U8StringView source, U8StringView branch_name, bool or_main)
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();

        check_no_writers();

        try {
            auto descr = get_branch_head_read_sync(source);
            if (!descr && or_main) {
                descr = get_branch_head_read_sync("main");
            }
            if (descr)
            {
                check_branch_start(branch_name, descr);
                CDescrPtr snapshot_descriptor = create_snapshot_descriptor(branch_name);

                SWMRWritableSnapshotPtr ptr = do_create_writable(
                            history_tree_.consistency_point1(),
                            history_tree_.head(),
                            descr,
                            std::move(snapshot_descriptor)
                );



                ptr->finish_snapshot_opening();
                return ptr;
            }
            else {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Requested branch '{}' does not exist", source));
            }
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }

    WritableSnapshotPtr branch_from(const SnapshotID& snapshot_id, U8StringView branch_name)
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();
        check_no_writers();

        try {
            auto descr = [&]{
                LockGuard lock(history_mutex_);
                return history_tree_.get(snapshot_id);
            }();

            if (descr)
            {
                check_branch_start(branch_name, descr.get());
                if (!descr.get()->is_transient())
                {
                    CDescrPtr snapshot_descriptor = create_snapshot_descriptor(branch_name);

                    SWMRWritableSnapshotPtr ptr = do_create_writable(
                                history_tree_.consistency_point1(),
                                history_tree_.head(),
                                descr,
                                std::move(snapshot_descriptor)
                    );
                    ptr->finish_snapshot_opening();
                    return ptr;
                }
                else {
                    throw_error(make_error(ErrorCode::CONFLICT, "Requested snapshot '{}' is not persistent", snapshot_id));
                }
            }
            else {
                throw_error(make_error(ErrorCode::NOT_FOUND, "Requested snapshot '{}' does not exist", snapshot_id));
            }
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }


    // FIXME: needed only for flush
    WritableSnapshotPtr create_system_snapshot()
    {
        check_if_open();
        throw_if_read_only();

        writer_mutex_.lock();

        check_no_writers();

        try {
            LockGuard lock(history_mutex_);

            U8String last_branch = history_tree_.head()->branch();
            CDescrPtr snapshot_descriptor = create_snapshot_descriptor(last_branch);
            snapshot_descriptor->set_system_snapshot(true);

            SWMRWritableSnapshotPtr ptr = do_create_writable(
                        history_tree_.consistency_point1(),
                        history_tree_.head(),
                        history_tree_.head(),
                        std::move(snapshot_descriptor)
            );

            ptr->finish_snapshot_opening();
            return ptr;
        }
        catch (...) {
            unlock_writer();
            throw;
        }
    }



    // `blocks`, the new ones up to the head, made those up to `snapshot`. The
    // young it queued are the head's blocks born after the last point (O7):
    // no other block of the list can go.
    static void follow_new_blocks(SWMRNewBlocks& blocks, WritableSnapshotT* snapshot)
    {
        if (blocks.entries().size() > 0) {
            for (auto* young: {&snapshot->evc_young_queued(), &snapshot->evc_young_spilled()}) {
                for (const auto& alc: young->span()) {
                    blocks.remove(alc.raw_data());
                }
            }
        }
        blocks.add(snapshot->new_blocks());
    }

    static uint64_t superblock_allocation(const SuperblockT* sb) noexcept
    {
        return AllocationMetadataT::from_ln(
            sb->superblock_file_pos() / BASIC_BLOCK_SIZE, 1,
            std::countr_zero(sb->superblock_size() / BASIC_BLOCK_SIZE)
        ).raw_data();
    }

    // The list of a consistency point's new blocks into its header: `blocks`
    // and the snapshot's superblock `sb`, which changes no more. The check
    // word is the one the cache will write it with. `one_flush`: the header
    // goes with the blocks, if they are all listed.
    static void list_new_blocks(SuperblockT* header, const SuperblockT* sb, SWMRNewBlocks& blocks, bool one_flush)
    {
        const std::span<const uint8_t> bytes(ptr_cast<const uint8_t>(sb), SuperblockT::SLOT_SIZE);
        blocks.add(superblock_allocation(sb), SuperblockT::slot_hash(bytes));
        header->set_new_blocks(blocks, one_flush ? SWMRNewBlocks::Kind::UNFLUSHED : SWMRNewBlocks::Kind::FLUSHED);
    }

    // After the first consistency point in the current format the other slot,
    // one before it, is written in it too: a build that reads the older
    // format only would take that slot for the store's last point. Torn, it
    // leaves the point just made, so that one is final: committed, or the
    // head's. A prepared one may be rolled back to the slot rewritten here.
    void upgrade_other_slot(uint64_t sb_slot)
    {
        // Not where commits are confirmed later: torn, it would leave the
        // point just made alone, and that one is not confirmed. The next
        // point takes the slot (docs/confirmed-points-design.md, 5).
        if (MMA_LIKELY(!older_slots_) || confirming_) {
            return;
        }
        const uint64_t other = 1 - sb_slot;
        auto sb = get_superblock(other * BASIC_BLOCK_SIZE);
        if (header_slot_problem(sb.get(), "").is_empty() && sb->is_older_version()) {
            sb->upgrade_version();
            store_superblock(sb.get(), other);
        }
        older_slots_ = false;
    }

    virtual void do_prepare(
            CDescrPtr snapshot_descriptor,
            ConsistencyPoint cp,
            bool do_consistency_point,
            SharedSBPtr<SuperblockT> sb,
            WritableSnapshotT* snapshot
    )
    {
        if (do_consistency_point)
        {
            sb->inc_consistency_point_sequence_id();
            snapshot_descriptor->refresh_descriptor(sb.get());

            if (is_queue_mode())
            {
                // No counters: the trees and the superblock are all a restart
                // needs.
                sb->set_clean_status();
            }
            else if (cp == ConsistencyPoint::FULL)
            {
                // The snapshot's own counter changes are applied to the
                // store's counters only by do_commit(), and a rollback after
                // prepare() must not see them. The counters stored here are
                // the ones of this snapshot, so they include its changes.
                SWMRBlockCounters<Profile> counters = block_counters_;
                for (const auto& entry: snapshot->counters()) {
                    counters.apply(entry.first, entry.second.value);
                }

                store_counters(sb.get(), counters, sb->consistency_point_sequence_id() % 2);
                sb->set_clean_status();
            }

            sb->build_superblock_description();

            // The slot gets the snapshot's superblock with the store's
            // metadata: one write.
            auto sb_slot = sb->consistency_point_sequence_id() % 2;
            auto sb0 = copy_superblock(sb.get());

            set_header_metadata(sb0.get());
            if (is_queue_mode()) {
                SWMRNewBlocks blocks = new_since_cp_;
                follow_new_blocks(blocks, snapshot);
                list_new_blocks(sb0.get(), sb.get(), blocks, single_flush_ && cp != ConsistencyPoint::FULL);
            }
            store_consistency_point(sb0.get(), sb_slot);
        }
        // Without a consistency point the superblock has no description: it
        // is for a reader of the file, and was 5% of a commit of one row.
        // flush_head() makes it if the snapshot becomes durable.
    }

    // The runs the last trim pass discarded less what a commit wrote in
    // them: a run reused and freed again is discarded again (it was
    // skipped by every later pass). A run it touches is dropped whole.
    void untrim(Span<const AllocationMetadataT> written)
    {
        if (trimmed_.empty() || written.size() == 0) {
            return;
        }
        std::vector<std::pair<uint64_t, uint64_t>> spans;
        spans.reserve(written.size());
        for (const auto& alc: written) {
            spans.emplace_back(alc.position(), alc.limit());
        }
        std::sort(spans.begin(), spans.end());
        std::erase_if(trimmed_, [&](const auto& run) {
            auto it = std::lower_bound(spans.begin(), spans.end(), std::make_pair(run.first, uint64_t{0}));
            if (it != spans.end() && it->first < run.second) {
                return true;
            }
            return it != spans.begin() && std::prev(it)->second > run.first;
        });
    }

    virtual void do_commit(
        CDescrPtr snapshot_descriptor,
        bool do_consistency_point,
        WritableSnapshotT* snapshot
    )
    {
        untrim(snapshot->born().span());

        if (is_queue_mode())
        {
            // A consistency point's blocks are reached by its header: none
            // is young after it.
            if (do_consistency_point) {
                born_since_cp_.clear();
                new_since_cp_.clear();
            }
            else {
                follow_new_blocks(new_since_cp_, snapshot);
                for (const auto& alc: snapshot->born().span()) {
                    born_since_cp_.insert(alc.raw_data());
                }
                // The young it queued are gone from the head.
                for (auto* young: {&snapshot->evc_young_queued(), &snapshot->evc_young_spilled()}) {
                    for (const auto& alc: young->span()) {
                        born_since_cp_.erase(alc.raw_data());
                    }
                }
            }
        }
        else {
            for (const auto& entry: snapshot->counters()) {
                block_counters_.apply(entry.first, entry.second.value);
            }
        }

        {
            LockGuard lock(history_mutex_);

            // We need to cleanup eviction queue before attaching the new snapshot
            // to the history tree. Because attaching may add a new entry to
            // the queue.
            cleanup_eviction_queue();

            // QUEUE keeps CP2 as SWMR does (CL2): its blocks wait in the
            // eviction queue until a newer consistency point retires it.
            history_tree_.attach_snapshot(snapshot_descriptor, do_consistency_point);
            if (confirming_) {
                hold_unconfirmed(snapshot_descriptor);
            }
            // A consistency point is durable (do_prepare()): the read
            // contexts may open it (P3.1).
            if (do_consistency_point && reader_hub_) {
                if (is_queue_mode()) {
                    publish_point();
                }
                else {
                    const OLTPReaderHub::Head head{
                        snapshot_descriptor->sequence_id(), snapshot_descriptor->superblock_ptr(), buffer_size()
                    };
                    // Every branch's head (each durable: the point wrote them).
                    reader_hub_->publish(head, published_branch_heads(head.sequence));
                }
            }

            for (const auto& snapshot_id: snapshot->removing_snapshots())
            {
                auto descr = history_tree_.get(snapshot_id);
                if (descr) {
                    descr->set_transient(true);
                }
            }

            for (const auto& branch_name: snapshot->removing_branches()) {
                history_tree_.remove_branch(branch_name);
            }
        }

        if (do_consistency_point && MMA_UNLIKELY(older_slots_))
        {
            // The commit is done and durable. The slot is torn or an older
            // format's now: no commit may follow that an older build loses.
            try {
                upgrade_other_slot(snapshot_descriptor->consistency_point_sequence_id() % 2);
            }
            catch (const std::exception& ex) {
                refuse_writers(fmt::format(
                    "the older header could not be written in the current format ({}); open the store again", ex.what()));
            }
        }

        // A consistency point's header is durable (do_prepare()) and no
        // writer runs until unlock_writer(): a pass may discard (D1, D4). A
        // failed discard is a lost hint (D3).
        freed_since_trim_ += snapshot->freed_blocks();
        if (do_consistency_point && trim_enabled() &&
            freed_since_trim_ * BASIC_BLOCK_SIZE >= trim_.after)
        {
            (void)trim_pass(trim_.min_run);
        }

        unlock_writer();
    }

    virtual void do_rollback(CDescrPtr snapshot_descriptor)
    {
        // What the rolled-back prepare marked is not evicted or released.
        {
            LockGuard lock(history_mutex_);
            for (auto& descr: history_tree_.eviction_queue()) {
                descr.set_evicting(false);
            }
            // A prepare that failed in its release: how far it came is not
            // known, and it has reused nothing.
            young_releasing_through_ = 0;
        }
        unlock_writer();
    }


    SharedPtr<ISWMRStoreHistoryView<ApiProfileT>> history_view() override
    {
        check_if_open();

        LockGuard lock(history_mutex_);
        // The history of the head: every commit adds its snapshot to the
        // store-wide history it takes from the head (init_snapshot()). The
        // last consistency point's history lacks the snapshots committed
        // after it without one, and the branch heads may be among them.
        auto head = do_open_readonly(history_tree_.head());

        auto view = MakeShared<SWMRStoreHistoryViewImpl<Profile>>();

        head->for_each_history_entry_batch([&](auto snapshot, auto metas){
            view->load(snapshot, metas);
        });

        for (auto& name: history_tree_.branch_names())
        {
            CDescrPtr head = history_tree_.get_branch_head(name);
            view->load_branch(name, head->snapshot_id());
        }

        view->build_tree();

        return view;
    }

    ReadOnlySnapshotPtr open_readonly(CDescrPtr snapshot_descr) {
        return do_open_readonly(snapshot_descr);
    }


    virtual Optional<SequenceID> check(const CheckResultConsumerFn& consumer) override {
        check_if_open();
        return do_check(consumer, StoreCheckScopeFn<ApiProfileT>{});
    }

    Optional<SequenceID> check_scoped(const CheckResultConsumerFn& consumer, const StoreCheckScopeFn<ApiProfileT>& scope) override {
        check_if_open();
        return do_check(consumer, scope);
    }

    uint64_t basic_block_size() const override {
        return BASIC_BLOCK_SIZE;
    }

    U8String profile_name() const override {
        constexpr std::string_view name = profiles::profile_name<Profile>;
        return U8String(name.data(), name.size());
    }

    Optional<SWMRSuperblockInfo<ApiProfileT>> superblock_info(uint64_t file_pos) override
    {
        check_if_open();
        // Without an addition (file_pos + 4096 wrapped near 2^64).
        const uint64_t size = buffer_size();
        if (file_pos % BASIC_BLOCK_SIZE != 0 || file_pos > size || size - file_pos < BASIC_BLOCK_SIZE) {
            return Optional<SWMRSuperblockInfo<ApiProfileT>>{};
        }

        auto sb = get_superblock(file_pos);
        auto id_text = [](const BlockID& id) -> U8String {
            return id.is_set() ? id.as_any_id().to_u8() : U8String{};
        };

        SWMRSuperblockInfo<ApiProfileT> info;
        info.file_pos = file_pos;
        info.magic_ok = sb->match_magick();
        info.profile_ok = sb->match_profile_hash();
        info.snapshot_id = sb->snapshot_id();
        info.sequence_id = sb->sequence_id();
        info.cp_sequence_id = sb->consistency_point_sequence_id();
        info.clean = sb->is_clean();
        info.version = sb->version();
        info.profile_hash = sb->profile_hash();
        info.file_size = sb->file_size();
        info.superblock_size = sb->superblock_size();
        info.history_root = id_text(sb->history_root_id());
        info.directory_root = id_text(sb->directory_root_id());
        info.allocator_root = id_text(sb->allocator_root_id());
        info.blockmap_root = id_text(sb->blockmap_root_id());
        info.counters_pos = sb->global_block_counters_file_pos();
        info.counters_size = sb->global_block_counters_size();
        info.counters_blocks = sb->global_block_counters_blocks();
        info.reclamation = sb->is_queue_reclamation() ? "QUEUE" : "COUNTERS";
        info.eviction_queue_root = id_text(sb->evc_root_id());
        info.eviction_queue_size = sb->evc_queue_size();
        info.retired_counters_pos = sb->retired_run(0).pos;
        info.retired_counters_blocks = sb->retired_run(0).blocks;
        info.retired_counters_cp = sb->retired_run(0).cp;
        info.retired_counters2_pos = sb->retired_run(1).pos;
        info.retired_counters2_blocks = sb->retired_run(1).blocks;
        info.retired_counters2_cp = sb->retired_run(1).cp;

        SharedSBPtr<SuperblockT> described = sb;
        if (info.magic_ok && !sb->magic_buffer()[0]) {
            described = copy_superblock(sb.get());
            described->build_superblock_description();
        }
        const char* desc = described->magic_buffer();
        size_t desc_len = 0;
        while (desc_len < SuperblockT::magic_buffer_size() && desc[desc_len]) {
            desc_len++;
        }
        info.description = U8String(std::string(desc, desc_len));

        if (info.magic_ok) {
            try {
                auto text = logos::writ::try_stringify(sb->metadata_doc());
                if (text) {
                    info.metadata = U8String(*text);
                }
                else {
                    info.metadata_error = U8String(text.error());
                }
            }
            catch (const std::exception& ex) {
                info.metadata_error = U8String(std::string(ex.what()));
            }
            catch (...) {
                info.metadata_error = "unreadable metadata";
            }
        }
        else {
            info.metadata_error = "not a superblock: magic numbers mismatch";
        }

        return info;
    }

    std::vector<SnapshotID> expired_snapshots(uint64_t before_us, size_t max) override
    {
        check_if_open();
        LockGuard lock(history_mutex_);
        // A branch's newest snapshot that is no system one (a flush's
        // consistency point over it is the head) is its last commit: kept
        // (G-R4: removed, the branch had no point left and was not listed).
        // A point a branch was made at is kept while the branch is (Neon's:
        // a parent's history at a child's branch point; G-R4: removed, its
        // children went to its parent and the branch's made_at was wrong).
        std::unordered_map<U8String, const SnapshotDescriptorT*> last;
        std::unordered_set<const SnapshotDescriptorT*> bases;
        history_tree_.for_each_snapshot([&](const CDescrPtr& d) {
            if (auto* p = d->parent(); p && p->branch() != d->branch()) bases.insert(p);
            if (d->is_system_snapshot()) return;
            auto& l = last[d->branch()];
            if (!l || l->sequence_id() < d->sequence_id()) l = d.get();
        });
        std::vector<std::pair<uint64_t, SnapshotID>> found;
        history_tree_.for_each_snapshot([&](const CDescrPtr& d) {
            if (!d->is_transient() && d->parent() && d->timestamp() < before_us && !history_tree_.is_branch_head(d.get())
                && !(last.contains(d->branch()) && last[d->branch()] == d.get()) && !bases.contains(d.get())) {
                found.emplace_back(d->timestamp(), d->snapshot_id());
            }
        });
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (found.size() > max) found.resize(max);
        std::vector<SnapshotID> r;
        r.reserve(found.size());
        for (auto& f: found) r.push_back(f.second);
        return r;
    }

    std::vector<SWMRSnapshotInfo<ApiProfileT>> history_info() override
    {
        check_if_open();
        LockGuard lock(history_mutex_);

        // The head's history container (as history_view() reads it): CP1's
        // lacked the snapshots committed after it, and its flags were stale.
        std::unordered_map<SnapshotID, SWMRSnapshotMetadata<ApiProfileT>> metas;
        if (auto head = history_tree_.head()) {
            auto snp = do_open_readonly(head);
            snp->for_each_history_entry([&](const SnapshotID& id, const SWMRSnapshotMetadata<ApiProfileT>& meta) {
                metas[id] = meta;
            });
        }

        std::vector<SWMRSnapshotInfo<ApiProfileT>> result;
        history_tree_.traverse_tree_preorder([&](CDescrPtr descr) {
            SWMRSnapshotInfo<ApiProfileT> info;
            info.snapshot_id = descr->snapshot_id();
            if (descr->parent()) {
                info.parent_id = descr->parent()->snapshot_id();
            }
            info.branch = descr->branch();
            info.sequence_id = descr->sequence_id();
            info.cp_sequence_id = descr->consistency_point_sequence_id();
            info.superblock_pos = descr->superblock_ptr();
            info.transient = descr->is_transient();
            info.system = descr->is_system_snapshot();

            auto ii = metas.find(info.snapshot_id);
            if (ii != metas.end()) {
                info.has_metadata = true;
                info.flags = ii->second.flags();
                info.timestamp = ii->second.timestamp();
                if (ii->second.has_ttl()) {
                    info.ttl = ii->second.ttl();
                }
            }

            result.push_back(std::move(info));
        });

        return result;
    }

    // The writer's walk over the snapshots its prepare() marked evicting.
    // They are collected under the history mutex and walked without it
    // (ST6: the walk reads blocks; a reader's open() or a descriptor's
    // release waited for it). An evicting descriptor stays in the queue
    // until this writer's commit or rollback, and readers refuse it.
    void for_all_evicting_snapshots(std::function<void (SnapshotDescriptorT*)> fn)
    {
        std::vector<SnapshotDescriptorT*> evicting;
        {
            LockGuard lock(history_mutex_);
            for (auto& descr: history_tree_.eviction_queue()) {
                if (descr.is_evicting()) {
                    evicting.push_back(&descr);
                }
            }
        }
        for (SnapshotDescriptorT* descr: evicting) {
            fn(descr);
        }
    }

    void register_allocation(const AllocationMetadataT& alc)
    {
        if (allocations_) {
            allocations_->append(alc);
        }
    }

protected:

    // The history's snapshots in sequence order, as descriptors: a walk
    // over them (check(), B20; the counters' rebuild) opens one snapshot at
    // a time (it opened them all at once: memory grew with the history, past
    // the cache bound, by the system containers' pinned roots).
    std::vector<CDescrPtr> ordered_snapshot_descriptors()
    {
        std::vector<CDescrPtr> descrs;

        // QUEUE: a snapshot older than the oldest live one may have blocks
        // freed and reused (it is evicted at the next commit). So may one
        // before the last young entry released, unless a reader or a
        // consistency point holds it.
        const SequenceID oldest = is_queue_mode() ? history_tree_.oldest_live_sequence() : 0;
        history_tree_.traverse_tree_preorder([&](CDescrPtr descr){
            const bool held = descr->sequence_id() >= young_released_through_ || descr->is_in_use() ||
                descr == history_tree_.consistency_point1() || descr == history_tree_.consistency_point2();
            if (descr->sequence_id() >= oldest && held) {
                descrs.push_back(descr);
            }
        });

        std::sort(descrs.begin(), descrs.end(), [&](const auto& one, const auto& two) -> bool {
            return one->sequence_id() < two->sequence_id();
        });

        return descrs;
    }

    Optional<SequenceID> do_check(const CheckResultConsumerFn& consumer, const StoreCheckScopeFn<ApiProfileT>& scope)
    {
        // FIXME:
        // Writer mutex is needed because we are touching counters here.
        // Need another lightweight method to check the data only without
        // taking writer lock

        LockGuard lock(writer_mutex_);

        try {
            allocations_ = make_lite_allocation_map();
        }
        catch (const std::exception& ex) {
            // The head's allocation map does not load (B20: a finding).
            consumer(CheckSeverity::ERROR, format_u8(
                "The store's allocation map does not load, nothing is checked: {}", ex.what()));
            return Optional<SequenceID>{};
        }
        // Reset however the check ends (an error out of it kept the map).
        struct ResetAllocations {
            SWMRStoreBase* store;
            ~ResetAllocations() noexcept {
                if (store->allocations_) {
                    try { store->allocations_->close(); } catch (...) {}
                    store->allocations_.reset();
                }
            }
        } reset_allocations{this};

        bool complete = true;
        auto snapshots = ordered_snapshot_descriptors();

        if (snapshots.size() > 0)
        {
            SnapshotCheckState<Profile> check_state;

            // B20: damage is a finding. A snapshot that does not open or
            // whose walk fails (a node that does not load) is reported, the
            // others are checked; the store-wide checks, which need every
            // snapshot's blocks, are then skipped (they would report the
            // unwalked blocks).
            for (auto& descr: snapshots)
            {
                try {
                    auto snapshot = do_open_readonly(descr);
                    snapshot->add_superblock(*allocations_.get());
                    if (scope) {
                        SnapshotID snapshot_id = snapshot->snapshot_id();
                        snapshot->check_scoped(consumer, [&](const Optional<CtrID>& ctr_id) {
                            scope(snapshot_id, ctr_id);
                        });
                    }
                    else {
                        snapshot->check(consumer);
                    }
                    snapshot->build_block_refcounters(check_state.counters);
                }
                catch (const std::exception& ex) {
                    complete = false;
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Snapshot {}: the check stopped: {}", descr->snapshot_id(), ex.what()));
                }
            }

            if (scope) {
                scope(Optional<SnapshotID>{}, Optional<CtrID>{});
            }

            if (!complete) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The block counters, dead IDs, the eviction queue and the allocations are not checked: "
                    "a snapshot could not be walked"));
                return snapshots.back()->sequence_id();
            }

            if (has_block_counters_) {
                check_refcounters(check_state.counters, consumer);
                check_dead_block_ids(consumer);
            }
            if (is_queue_mode()) {
                check_eviction_queue(consumer);
            }
            do_check_allocations(consumer);

            allocations_->close();
            allocations_.reset();
            return snapshots.back()->sequence_id();
        }
        else {
            allocations_->close();
            allocations_.reset();
            return Optional<SequenceID>{};
        }
    }

    // QUEUE (docs/oltp-store-design.md, P3): a block the head reaches has
    // one parent, and the eviction queue holds no block twice and none the
    // head reaches (it would be freed under the head).
    void check_eviction_queue(const CheckResultConsumerFn& consumer)
    {
        auto head = do_open_readonly(history_tree_.head());
        SWMRBlockCounters<Profile> counters;
        head->build_block_refcounters(counters);

        std::unordered_set<uint64_t> reached;
        counters.for_each([&](const BlockID& block_id, uint64_t refs) {
            if (refs != 1) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Block {} of the head has {} parents in an OLTP store", block_id, refs
                ));
            }
            reached.insert(head->resolve_block_allocation(block_id).raw_data());
        });
        {
            auto head_sb = get_superblock(history_tree_.head()->superblock_ptr());
            reached.insert(AllocationMetadataT::from_ln(
                head_sb->superblock_file_pos() / BASIC_BLOCK_SIZE, 1,
                std::countr_zero(head_sb->superblock_size() / BASIC_BLOCK_SIZE)
            ).raw_data());
        }

        // Old entries, and young ones.
        std::unordered_set<uint64_t> old;
        std::unordered_set<uint64_t> young;
        head->for_each_eviction([&](SequenceID sequence, SequenceID, bool is_young, uint64_t raw) {
            const auto alc = AllocationMetadataT::from_raw(raw);
            const bool twice = old.count(raw) || young.count(raw);
            (is_young ? young : old).insert(raw);
            if (twice) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Block at {} (level {}) is in the eviction queue twice", alc.position(), alc.level()
                ));
            }
            if (reached.count(raw)) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Block at {} (level {}) is in the eviction queue under {} and the head reaches it",
                    alc.position(), alc.level(), sequence
                ));
            }
        });

        // L5 (docs/oltp-eviction-queue-design.md): the pool gives its blocks
        // to the next writer. The allocation map does not tell them from the
        // others: it has all of these allocated.
        {
            AllocationPool<ApiProfileT, ALLOCATION_MAP_LEVELS> pool(SuperblockT::alc_pool_data_capacity());
            pool.load(get_superblock(history_tree_.head()->superblock_ptr())->allocation_pool_data());
            std::map<uint64_t, uint64_t> runs;
            pool.for_each([&](const AllocationMetadataT& alc) {
                const auto at = runs.emplace(alc.position(), alc.limit());
                const bool overlaps = !at.second ||
                    (at.first != runs.begin() && std::prev(at.first)->second > uint64_t(alc.position())) ||
                    (std::next(at.first) != runs.end() && std::next(at.first)->first < uint64_t(alc.limit()));
                if (overlaps) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is in the allocation pool twice", alc.position(), alc.level()
                    ));
                }
            });
            auto check_apart = [&](const std::unordered_set<uint64_t>& blocks, const char* where) {
                for (uint64_t raw: blocks) {
                    const auto alc = AllocationMetadataT::from_raw(raw);
                    auto run = runs.lower_bound(alc.limit());
                    if (run != runs.begin() && std::prev(run)->second > uint64_t(alc.position())) {
                        consumer(CheckSeverity::ERROR, format_u8(
                            "Block at {} (level {}) is in the allocation pool and {}", alc.position(), alc.level(), where
                        ));
                    }
                }
            };
            check_apart(reached, "the head reaches it");
            check_apart(old, "in the eviction queue");
            check_apart(young, "in the eviction queue");
        }

        check_new_blocks(consumer);

        // R-durable and O7 (docs/oltp-store-design.md): a block the last
        // consistency point reaches, which a crash reopens, is reached by
        // the head or waits in the queue of P3, never in the young entries:
        // those are released while the consistency point stands.
        // SC2 (docs/shown-commits-design.md): so does a block of the commit
        // that read contexts open, and the young entries may have it.
        if (shown_ && shown_ != history_tree_.head())
        {
            auto shown = do_open_readonly(shown_);
            SWMRBlockCounters<Profile> shown_counters;
            shown->build_block_refcounters(shown_counters);
            shown_counters.for_each([&](const BlockID& block_id, uint64_t) {
                const auto alc = shown->resolve_block_allocation(block_id);
                if (!reached.count(alc.raw_data()) && !old.count(alc.raw_data()) && !young.count(alc.raw_data())) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is reached by the commit that is shown, but neither the head "
                        "reaches it nor the eviction queue holds it", alc.position(), alc.level()
                    ));
                }
            });
        }

        auto cp_descr = history_tree_.consistency_point1();
        if (cp_descr && cp_descr != history_tree_.head())
        {
            auto check_cp_block = [&](const AllocationMetadataT& alc) {
                const uint64_t raw = alc.raw_data();
                if (young.count(raw)) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is reached by the last consistency point and is a young entry",
                        alc.position(), alc.level()
                    ));
                }
                else if (!reached.count(raw) && !old.count(raw)) {
                    consumer(CheckSeverity::ERROR, format_u8(
                        "Block at {} (level {}) is reached by the last consistency point, but neither the head "
                        "reaches it nor the eviction queue holds it", alc.position(), alc.level()
                    ));
                }
            };
            auto cp = do_open_readonly(cp_descr);
            SWMRBlockCounters<Profile> cp_counters;
            cp->build_block_refcounters(cp_counters);
            cp_counters.for_each([&](const BlockID& block_id, uint64_t) {
                check_cp_block(cp->resolve_block_allocation(block_id));
            });
        }
    }

    // SF3 (docs/oltp-single-flush-design.md): the last consistency point's
    // header lists the blocks this point reaches and the one before it does
    // not, each once, and they are what was written.
    void check_new_blocks(const CheckResultConsumerFn& consumer)
    {
        auto cp1 = history_tree_.consistency_point1();
        auto cp2 = history_tree_.consistency_point2();
        if (!cp1 || !cp2) {
            return;
        }
        const uint64_t sequence = cp1->consistency_point_sequence_id();
        auto header = get_superblock((sequence % 2) * BASIC_BLOCK_SIZE);
        const SWMRNewBlocks* blocks = header->new_blocks();
        if (!header_slot_problem(header.get(), "").is_empty() ||
            header->consistency_point_sequence_id() != sequence || !blocks) {
            return;
        }
        const auto problem = catch_as_error([&]{ return listed_blocks_problem(header.get()); });
        if (!problem || !problem->is_empty()) {
            consumer(CheckSeverity::ERROR, format_u8("Consistency point {}: {}", sequence,
                                                     problem ? *problem : U8String(memoria::to_string(problem.error()))));
            return;
        }

        auto reached = [&](const CDescrPtr& descr) {
            std::unordered_set<uint64_t> raws;
            auto snapshot = do_open_readonly(descr);
            SWMRBlockCounters<Profile> counters;
            snapshot->build_block_refcounters(counters);
            counters.for_each([&](const BlockID& block_id, uint64_t) {
                raws.insert(snapshot->resolve_block_allocation(block_id).raw_data());
            });
            raws.insert(superblock_allocation(get_superblock(descr->superblock_ptr()).get()));
            return raws;
        };
        const auto before = reached(cp2);
        auto expected = reached(cp1);
        std::erase_if(expected, [&](uint64_t raw) { return before.count(raw) > 0; });

        auto finding = [&](uint64_t raw, const char* what) {
            const auto alc = AllocationMetadataT::from_raw(raw);
            consumer(CheckSeverity::ERROR, format_u8(
                "Block at {} (level {}) {} of consistency point {}", alc.position(), alc.level(), what, sequence));
        };
        for (const auto& entry: blocks->entries()) {
            if (expected.erase(entry.block) == 0) {
                finding(entry.block, "is listed twice, or is no new one, in the header");
            }
        }
        for (uint64_t raw: expected) {
            finding(raw, "is new and not listed in the header");
        }
    }

    std::unique_ptr<LiteAllocationMap<ApiProfileT>> make_lite_allocation_map()
    {
        auto ptr = do_open_readonly(history_tree_.head());
        return std::make_unique<LiteAllocationMap<ApiProfileT>>(ptr->allocation_map_size());
    }

    void check_refcounters(const SWMRBlockCounters<Profile>& counters, const CheckResultConsumerFn& consumer)
    {
        block_counters_.diff(counters);

        if (counters.size() != block_counters_.size())
        {
            auto msg = format_u8(
                        "Check failure: mismatched number of counters. Expected: {}, actual: {}",
                        block_counters_.size(),
                        counters.size());

            return consumer(CheckSeverity::ERROR, msg);
        }

        counters.for_each([&](const BlockID& block_id, uint64_t counter) {
            auto res = block_counters_.get(block_id);

            if (res) {
                if (*res != counter) {
                    auto msg = format_u8(
                                "Counter values mismatch for the block ID {}. Expected: {}, actual: {}",
                                block_id,
                                *res,
                                counter);

                    return consumer(CheckSeverity::ERROR, msg);
                }
            }
            else {
                auto msg = format_u8(
                            "Actual counter for the block ID {} is not found in the store's block_counters structure.",
                            block_id
                );

                return consumer(CheckSeverity::ERROR, msg);
            }
        });
    }

    void do_check_allocations(const CheckResultConsumerFn& consumer)
    {
        auto ptr = do_open_readonly(history_tree_.head());

        // The store's size (docs/swmr-file-growth-design.md, G1, G5): the
        // head's map covers its file_size, which lies in the file.
        {
            auto sb = get_superblock(history_tree_.head()->superblock_ptr());
            const uint64_t map_bytes = static_cast<uint64_t>(ptr->allocation_map_size()) * BASIC_BLOCK_SIZE;
            if (map_bytes != sb->file_size()) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The allocation map covers {} bytes, the head's file_size is {}", map_bytes, sb->file_size()
                ));
            }
            if (sb->file_size() > buffer_size()) {
                consumer(CheckSeverity::ERROR, format_u8(
                    "The head's file_size {} is past the file's end {}", sb->file_size(), buffer_size()
                ));
            }
        }

        ptr->add_system_blocks(*allocations_.get());

        // The frees deferred to the next consistency point: no snapshot
        // uses these blocks, and the head's map keeps them allocated until
        // then (docs/allocation-pool.md, "Frees").
        for (const auto& alc: history_tree_.head()->postponed_deallocations().span()) {
            allocations_->append(alc);
        }

        // QUEUE: the blocks waiting in the eviction queue, the young too.
        if (is_queue_mode()) {
            ptr->for_each_eviction([&](SequenceID, SequenceID, bool, uint64_t raw) {
                allocations_->append(AllocationMetadataT::from_raw(raw));
            });
        }

        ptr->check_allocation_map(*allocations_.get(), consumer);
    }



    virtual void ref_block_legacy(const BlockID& block_id) override {
        block_counters_.inc(block_id);
    }

    virtual void unref_block_legacy(const BlockID& block_id, const std::function<void ()>& on_zero) override {
        auto zero = block_counters_.dec(block_id);
        if (zero) {
            return on_zero();
        }
    }

    virtual Optional<int64_t> count_refs(const BlockID& block_id) override {
        return block_counters_.get(block_id);
    }


    void cleanup_eviction_queue() {
        history_tree_.cleanup_eviction_queue();
    }

    static bool is_my_block(const uint8_t* mem_block) {
        const SuperblockT* sb0 = ptr_cast<SuperblockT>(mem_block);
        return sb0->match_magick() && sb0->match_profile_hash();
    }

    void throw_if_read_only() {
        if (read_only_) {
            throw_error(make_error(ErrorCode::CONFLICT, "The store is in the read-only mode"));
        }
    }

    bool needs_recovery() const override {
        return needs_recovery_;
    }

    bool has_block_counters() const override {
        return has_block_counters_;
    }

    uint64_t count_refs(const AnyID& block_id) override
    {
        LockGuard lock(writer_mutex_);

        if (!has_block_counters_) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Block counters are not available: the store needs recovery and was opened for inspection"
            ));
        }

        BlockID id = cast_to<BlockID>(block_id);
        auto val = block_counters_.get(id);

        if (val) {
            return val.value();
        }
        else {
            return 0;
        }
    }

    InspectCursorPtr<SWMRBlockCounter> inspect_block_counters() override
    {
        check_if_open();
        if (!has_block_counters_) {
            throw_error(make_error(ErrorCode::CONFLICT, 
                "Block counters are not available: the store needs recovery and was opened for inspection"
            ));
        }

        // A copy (M-R17: the cursor's iterators into the live map dangled
        // after close() cleared it, or a commit rehashed it).
        std::vector<SWMRBlockCounter> counters;
        counters.reserve(block_counters_.size());
        for (const auto& [id, counter]: block_counters_) {
            counters.push_back(SWMRBlockCounter{
                .block_id = id.as_any_id().to_u8(),
                .refcount = static_cast<uint64_t>(counter.value)
            });
        }

        class Cursor final: public IInspectCursor<SWMRBlockCounter> {
            std::vector<SWMRBlockCounter> counters_;
            size_t pos_{};
        public:
            explicit Cursor(std::vector<SWMRBlockCounter> counters):
                counters_(std::move(counters))
            {}

            bool next(SWMRBlockCounter& out) override {
                if (pos_ == counters_.size()) {
                    return false;
                }
                out = std::move(counters_[pos_++]);
                return true;
            }
        };

        return std::make_unique<Cursor>(std::move(counters));
    }

    void traverse(SWMRStoreGraphVisitor<ApiProfileT>& visitor) override
    {
        LockGuard lock(history_mutex_);

        using VisitedBlocks = std::unordered_set<BlockID>;
        using CtrType = typename SWMRStoreGraphVisitor<ApiProfileT>::CtrType;

        VisitedBlocks visited_blocks;

        visitor.start_graph();

        std::unordered_set<BlockID> visited_nodes;

        history_tree_.traverse_tree_preorder([&](CDescrPtr snapshot_descr){
            visitor.start_snapshot(snapshot_descr->snapshot_id(), snapshot_descr->sequence_id());

            auto snapshot = do_open_readonly(snapshot_descr);
            auto sb = get_superblock(snapshot_descr->superblock_ptr());

            if (sb->blockmap_root_id().is_set()) {
                snapshot->traverse_ctr_cow_tree(sb->blockmap_root_id(), visited_blocks, visitor, CtrType::BLOCKMAP);
            }

            snapshot->traverse_ctr_cow_tree(sb->allocator_root_id(), visited_blocks, visitor, CtrType::ALLOCATOR);
            snapshot->traverse_ctr_cow_tree(sb->history_root_id(), visited_blocks, visitor, CtrType::HISTORY);
            if (sb->evc_root_id().is_set()) {
                snapshot->traverse_ctr_cow_tree(sb->evc_root_id(), visited_blocks, visitor, CtrType::EVICTION_QUEUE);
            }
            snapshot->traverse_cow_containers(visited_blocks, visitor);

            visitor.end_snapshot();
        });

        visitor.end_graph();
    }


    uint64_t count_blocks(const BlockID& block_id)
    {
        auto ii = block_counters_.get(block_id);
        return ii ? *ii : 0ull;
    }


    // What the history container has to change: nothing in a QUEUE store,
    // which has none.
    std::vector<typename HistoryTree<Profile>::UpdateOp> prepare_eviction()
    {
        using UpdateOp = typename HistoryTree<Profile>::UpdateOp;

        LockGuard lock(history_mutex_);
        std::vector<UpdateOp> data;

        // A store of branches with read contexts: what they announced or
        // may open stays (RC-L1, docs/sql-branches-design.md 5.0).
        std::vector<uint64_t> keep;
        const bool keeping = reader_hub_ && !is_queue_mode();
        if (keeping) {
            keep = reader_hub_->protected_sequences();
        }
        const bool with_history = !is_queue_mode();
        history_tree_.prepare_eviction([&](const UpdateOp& op){
            if (with_history) {
                data.push_back(op);
            }
        }, keeping ? &keep : nullptr);

        return data;
    }


protected:
    // The block counters live in two areas back to back, one per header slot
    // (format 3, docs/swmr-aio-design.md A10). A CLEAN header vouches for its
    // slot's area, and a consistency point (or close()) writes only the area
    // of the slot its header goes to: the area the other slot's header
    // vouches for stays as it was, whatever a crash tears.
    static uint64_t counters_area_pos(const SuperblockT* superblock, uint64_t sb_slot)
    {
        uint64_t area_blocks = superblock->global_block_counters_blocks() / 2;
        return superblock->global_block_counters_file_pos() + sb_slot * area_blocks * BASIC_BLOCK_SIZE;
    }

    void store_counters(SuperblockT* superblock, const SWMRBlockCounters<Profile>& block_counters, uint64_t sb_slot)
    {
        uint64_t counters_block_pos = counters_area_pos(superblock, sb_slot);
        uint64_t counter_block_size = COUNTER_BLOCK_SIZE;
        // The slot's area ends here: past it is the other slot's area (HS9),
        // or past the run. The sizing keeps the counters inside; a store
        // that breaks it fails the commit rather than tear the other area.
        const uint64_t area_end = counters_block_pos +
            superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;

        SharedSBPtr<CounterBlockT> last;
        for (auto cntr_ii = block_counters.begin(); cntr_ii != block_counters.end();)
        {
            if (MMA_UNLIKELY(counters_block_pos + counter_block_size > area_end)) {
                throw_error(make_error(ErrorCode::INTERNAL,
                    "The block counters ({}) do not fit their area of {} bytes",
                    block_counters.size(), superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE));
            }
            if (last) {
                last->set_next_block_pos(counters_block_pos);
                last.flush();
            }

            auto blk = new_counter_block(counters_block_pos);
            blk->init(counter_block_size, superblock->consistency_point_sequence_id());

            while (blk->available() && cntr_ii != block_counters.end())
            {
                blk->add_counter(CounterStorageT{
                    cntr_ii->first,
                    cntr_ii->second.value
                });

                ++cntr_ii;
            }

            counters_block_pos += counter_block_size;
            last = blk;
        }

        if (last) {
            last.flush();
        }

        superblock->set_global_block_counters_size(block_counters.size());
    }



    // QUEUE: the eviction queue of a snapshot opened from the device. L5
    // (docs/oltp-eviction-queue-design.md): an impossible one is refused here;
    // the vector is checked against it when it is read.
    void check_loaded_evictions(const SuperblockT* superblock)
    {
        const auto& tail = superblock->evc_tail();
        std::string problem = tail.problem(superblock->sequence_id());
        if (problem.empty() && tail.stored() > 0 && superblock->evc_root_id().is_null()) {
            problem = "no root of its vector";
        }
        if (problem.empty() && tail.total() != superblock->evc_queue_size()) {
            problem = fmt::format("{} blocks, the superblock says {}", tail.total(), superblock->evc_queue_size());
        }
        if (MMA_UNLIKELY(!problem.empty())) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "The eviction queue of snapshot {}: {}", superblock->snapshot_id(), problem));
        }
    }

    virtual void prepare_to_close()
    {
        if (read_only_) {
            return;
        }

        // Writers refused (refuse_writers()): nothing more is written; the
        // store reopens at what is on disk, as after a crash. So does one
        // whose last point is not confirmed.
        if (!this->active_writer_ && writer_refusal_.empty() && point_confirmed())
        {
            // The store is left clean (its counters stored) by a consistency
            // point of its own, FULL, in the other header slot: a crash that
            // tears its header leaves the last one. (It rewrote the last
            // consistency point's header in place, and a torn write lost
            // that consistency point's commits.)
            bool clean_history;
            {
                LockGuard rlock(history_mutex_);
                clean_history = history_tree_.is_clean();
            }
            // SF6 (docs/oltp-single-flush-design.md): FULL is two flushes, so
            // the next open takes damage for damage, not for a point that
            // never ended.
            bool clean_header = true, unflushed = false;
            if (CDescrPtr cp = history_tree_.consistency_point1()) {
                auto sb_slot = cp->consistency_point_sequence_id() % 2;
                auto header = get_superblock(sb_slot * BASIC_BLOCK_SIZE);
                clean_header = header->is_clean();
                unflushed = header->is_unflushed();
            }
            // SF5: with nothing committed since, the other slot stays as it
            // is, and the next open says once more that a point was left.
            if (clean_history && dropped_point_stays()) {
                clean_header = true;
                unflushed = false;
            }
            if (!clean_history || !clean_header || unflushed) {
                try {
                    auto snp = create_system_snapshot();
                    ::memoria::store::internal::commit(snp, ConsistencyPoint::FULL);
                }
                catch (const ErrorException& ex) {
                    // A full store whose commits are all durable closes at
                    // its last point as it is.
                    if (!(clean_history && clean_header && has_error_code(ex.error(), ErrorCode::OUT_OF_SPACE))) {
                        throw;
                    }
                }
            }
            block_counters_.clear();
        }
    }


    // An open left the last point, or could not read a slot, and no point was
    // made since: the next one takes that slot.
    bool dropped_point_stays()
    {
        if (!left_at_point_) return false;
        const CDescrPtr cp = history_tree_.consistency_point1();
        return cp && cp->consistency_point_sequence_id() == left_at_point_;
    }

    // Why a header slot can't be used, or empty when it can: its magic,
    // profile hash, format version and check word.
    static U8String header_slot_problem(const SuperblockT* sb, const char* which)
    {
        if (!sb->match_magick()) {
            return format_u8("{} SWMR store header magick number mismatch: {}, expected {};  {}, expected {}",
                             which, sb->magick1(), SuperblockT::MAGICK1, sb->magick2(), SuperblockT::MAGICK2);
        }
        if (!sb->match_profile_hash()) {
            return format_u8("{} SWMR store header profile hash mismatch: {}, expected {}",
                             which, sb->profile_hash(), SuperblockT::PROFILE_HASH);
        }
        if (!sb->match_version() && !sb->torn_version()) {
            return format_u8("{} SWMR store header has format version {}, this build reads version {} only "
                             "(no migration: recreate the store)", which, sb->version(), SuperblockT::version_of(sb->reclamation()));
        }
        if (sb->torn_version() || !SuperblockT::sealed(Span<const uint8_t>(ptr_cast<const uint8_t>(sb), SuperblockT::SLOT_SIZE))) {
            return format_u8("{} SWMR store header fails its check word (a torn write)", which);
        }
        return U8String{};
    }

    // What is wrong with the blocks a header lists, or empty.
    U8String listed_blocks_problem(const SuperblockT* header)
    {
        const SWMRNewBlocks* blocks = header->new_blocks();
        if (!blocks) {
            return {};
        }
        // The file grew for it, and its new size was lost with the crash.
        if (header->file_size() > buffer_size()) {
            return format_u8("it records {} bytes of the store's {}", header->file_size(), buffer_size());
        }
        if (MMA_UNLIKELY(!blocks->valid())) {
            return format_u8("its header's list of new blocks is not one");
        }
        const uint64_t superblock = superblock_allocation(header);
        for (const auto& entry: blocks->entries()) {
            if (auto problem = listed_block_problem(entry, entry.block == superblock); !problem.is_empty()) {
                return problem;
            }
        }
        return {};
    }

    // SF1 (docs/oltp-single-flush-design.md): a point that one flush followed
    // is taken only whole. Else the open goes back to the one before, which
    // was durable before the first write of this one. Its slot is unusable,
    // durably, before a write can make the point look whole again (SF4).
    void leave_unfinished_point(SharedSBPtr<SuperblockT>& sb0, SharedSBPtr<SuperblockT>& sb1, bool& one_slot)
    {
        const bool newer0 = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id();
        SharedSBPtr<SuperblockT>& newer = newer0 ? sb0 : sb1;
        SharedSBPtr<SuperblockT>& older = newer0 ? sb1 : sb0;

        const SWMRNewBlocks* blocks = newer->new_blocks();
        if (!blocks || (blocks->valid() && blocks->kind() != SWMRNewBlocks::Kind::UNFLUSHED)) {
            return;
        }
        const bool writes = !read_only_;
        // A device that fails to read says nothing about the point: to leave
        // it would lose a commit for an error that may be gone the next time.
        auto listed = catch_as_error([&]{ return listed_blocks_problem(newer.get()); });
        if (MMA_UNLIKELY(!listed))
        {
            if (open_rollback_last_cp_ && writes) {
                return;     // it is dropped below, as asked, whatever it has
            }
            throw_error(with_context(std::move(listed.error()),
                "Whether the last consistency point {} is whole can't be told, and nothing has been changed "
                "(SWMRParams::rollback_last_consistency_point() opens the store at the one before it)",
                newer->consistency_point_sequence_id()));
        }
        if (const U8String& problem = *listed; !problem.is_empty())
        {
            dropped_point_ = format_u8("consistency point {} is not whole: {}",
                                       newer->consistency_point_sequence_id(), problem);
            if (one_slot || !older->snapshot_id().is_set()) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "The store's {}, and there is no point before it", dropped_point_));
            }
            if (writes) {
                invalidate_header_slot(newer->consistency_point_sequence_id() % 2);
            }
            newer = older;
            one_slot = true;
        }
    }

    virtual void do_open_store()
    {
        opened_at_ = getTimeInMillis();
        validating_open_ = true;
        struct EndValidation {
            bool& flag;
            ~EndValidation() noexcept { flag = false; }
        } end_validation{validating_open_};

        SharedSBPtr<SuperblockT> sb0 = get_superblock(0);
        SharedSBPtr<SuperblockT> sb1 = get_superblock(BASIC_BLOCK_SIZE);

        // A slot that fails (a write torn by a crash) leaves the other one:
        // the last consistency point but one, or the last.
        U8String problem0 = header_slot_problem(sb0.get(), "First");
        U8String problem1 = header_slot_problem(sb1.get(), "Second");
        if (!problem0.is_empty() && !problem1.is_empty()) {
            // B2: neither slot opens (damaged, or not a store of this kind).
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "{}; {}", problem0, problem1));
        }
        else if (!problem0.is_empty()) {
            sb0 = sb1;
        }
        else if (!problem1.is_empty()) {
            sb1 = sb0;
        }
        bool one_slot = !problem0.is_empty() || !problem1.is_empty();

        // A read context begins at a published point, which is whole; the
        // slots may name one being written (set_context_head()).
        if (!read_context_) {
            if (one_slot && sb0->is_queue_reclamation()) {
                // The slot of a point that never ended, most often; or an
                // open before this one left it (leave_unfinished_point()),
                // or it was damaged. The slot does not say which.
                dropped_point_ = format_u8("the last consistency point may be gone: {}",
                                           problem0.is_empty() ? problem1 : problem0);
            }
            leave_unfinished_point(sb0, sb1, one_slot);
            if (!dropped_point_.is_empty()) {
                left_at_point_ = std::max(sb0->consistency_point_sequence_id(), sb1->consistency_point_sequence_id());
            }
        }
        // SF4: a process that died may have left the point, or its header
        // alone, in the disk's cache. What this open shows is durable.
        if (!read_only_ && sb0->is_queue_reclamation()) {
            flush_device();
        }
        if (confirmed_apart_ && !sb0->is_queue_reclamation()) {
            refuse_confirmed_apart();
        }
        check_shown_apart();
        older_slots_ = sb0->is_older_version() || sb1->is_older_version();

        // CL2 (docs/msqld-cluster-design.md): the last consistency point
        // dropped, by the open's option or by the decision on a head a
        // two-phase prepare left in doubt. The older slot's point is
        // protected (format 11: SWMR's history keeps CP2, QUEUE's eviction
        // queue releases nothing it reaches), so the store opens there as
        // if the newer header had never been written.
        {
            const bool newer0 = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id();
            SharedSBPtr<SuperblockT>& newer = newer0 ? sb0 : sb1;
            SharedSBPtr<SuperblockT>& older = newer0 ? sb1 : sb0;
            const bool has_older = !one_slot && older->snapshot_id().is_set();
            bool drop = false;
            if (!read_context_ && newer->snapshot_id().is_set() && newer->prepared_mark().is_set()) {
                if (read_only_) {
                    // An inspection presumes the abort: it reads what is surely committed.
                    if (!has_older) {
                        throw_error(make_error(ErrorCode::CONFLICT,
                            "The store's last consistency point is in doubt (a two-phase prepare, transaction {}) "
                            "and there is no consistency point before it to read", newer->prepared_mark()));
                    }
                    drop = true;
                }
                else if (in_doubt_resolver_) {
                    drop = !in_doubt_resolver_(newer->prepared_mark());
                }
                else {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "The store's last consistency point is in doubt (a two-phase prepare, transaction {}): "
                        "open it with SWMRParams::resolve_in_doubt()", newer->prepared_mark()));
                }
            }
            if (open_rollback_last_cp_ && !read_only_) {
                drop = true;
            }
            if (drop) {
                if (!has_older) {
                    throw_error(make_error(ErrorCode::CONFLICT,
                        "The store has no consistency point before its last one to roll back to"));
                }
                if (!read_only_) {
                    invalidate_header_slot(newer0 ? 0 : 1);
                }
                newer = older;
                one_slot = true;
            }
        }

        if (sb0->snapshot_id().is_null() && sb1->snapshot_id().is_null())
        {
            if (read_only_) {
                MEMORIA_MAKE_GENERIC_ERROR(
                    "The SWMR store was only partially initialized and has no snapshots to inspect"
                ).do_throw();
            }

            // the file was only partially initialized, continue
            // the process with full initialization.
            set_reclamation(sb0->reclamation());
            return init_store();
        }

        // LY5 before any snapshot superblock is read: the header records the
        // consistency point's file size (a cut below a superblock failed
        // with the device's read error). A read context that begins at a published
        // point does not need it: the writer may have made the file longer and a
        // point in it since the context looked how long the file is.
        if (!context_head_pos_) {
            const auto& header = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id() ? sb0 : sb1;
            if (header->file_size() > buffer_size()) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "The store's file is {} bytes, shorter than the {} bytes its last consistency point records: "
                    "the file has been truncated or copied in part",
                    buffer_size(), header->file_size()));
            }
        }

        // A header slot is a copy of its point's superblock. A lost write
        // leaves another snapshot's superblock at that position, whose tree
        // passes every check: the store opened as that snapshot (as M-R12 in
        // the history), or had two descriptors of it. The last point is
        // damaged then; the one before it is left out. A read context's
        // slots may name a point being written.
        const auto has_its_superblock = [&](const SharedSBPtr<SuperblockT>& header) {
            return get_superblock(header->superblock_file_pos())->snapshot_id() == header->snapshot_id();
        };
        if (!read_context_) {
            const bool newer0 = sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id();
            const auto& newer = newer0 ? sb0 : sb1;
            const auto& older = newer0 ? sb1 : sb0;
            if (MMA_UNLIKELY(!has_its_superblock(newer))) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "the last consistency point is snapshot {}, and block {} has the superblock of snapshot {}",
                    newer->snapshot_id(), newer->superblock_file_pos() / BASIC_BLOCK_SIZE,
                    get_superblock(newer->superblock_file_pos())->snapshot_id()));
            }
            if (MMA_UNLIKELY(older->snapshot_id().is_set() && !has_its_superblock(older)))
            {
                // Alone, the last point would pass for confirmed
                // (docs/confirmed-points-design.md, 5).
                if (confirmed_apart_ && !read_only_) {
                    throw_error(make_error(ErrorCode::CORRUPT_DATA,
                        "the consistency point before the last is snapshot {}, and block {} has the superblock of "
                        "snapshot {}: whether the last one was confirmed is not known",
                        older->snapshot_id(), older->superblock_file_pos() / BASIC_BLOCK_SIZE,
                        get_superblock(older->superblock_file_pos())->snapshot_id()));
                }
                one_slot = true;
            }
        }

        CDescrPtr consistency_point1_ptr;
        CDescrPtr consistency_point2_ptr;
        SharedSBPtr<SuperblockT> main_sb;
        const auto point_position = [&](const SharedSBPtr<SuperblockT>& header) {
            return context_head_pos_ ? context_head_pos_ : header->superblock_file_pos();
        };

        if (sb0->consistency_point_sequence_id() > sb1->consistency_point_sequence_id())
        {
            main_sb = sb0;

            consistency_point1_ptr = history_tree_.new_snapshot_descriptor(
                        point_position(sb0),
                        get_superblock(point_position(sb0)).get(),
                        ""
            );

            set_store_params(sb0->metadata_doc());

            // QUEUE keeps CP2 as well (CL2: format 11 protects it); a read
            // context its consistency point only.
            // A copy_to() copy's other slot is a stand-in of the same
            // snapshot: one descriptor of a snapshot (two leaked one).
            if (!one_slot && sb1->snapshot_id().is_set() && sb1->snapshot_id() != sb0->snapshot_id() &&
                !(main_sb->is_queue_reclamation() && read_context_))
            {
                consistency_point2_ptr = history_tree_.new_snapshot_descriptor(
                            sb1->superblock_file_pos(),
                            get_superblock(sb1->superblock_file_pos()).get(),
                            ""
                );
            }
        }
        else {
            main_sb = sb1;

            consistency_point1_ptr = history_tree_.new_snapshot_descriptor(
                        point_position(sb1),
                        get_superblock(point_position(sb1)).get(),
                        ""
            );

            set_store_params(sb1->metadata_doc());

            // QUEUE keeps CP2 as well (CL2: format 11 protects it); a read
            // context its consistency point only.
            if (!one_slot && sb0->snapshot_id().is_set() && sb0->snapshot_id() != sb1->snapshot_id() &&
                !(main_sb->is_queue_reclamation() && read_context_))
            {
                consistency_point2_ptr = history_tree_.new_snapshot_descriptor(
                            sb0->superblock_file_pos(),
                            get_superblock(sb0->superblock_file_pos()).get(),
                            ""
                );
            }
        }

        auto cp1_sb = get_superblock(consistency_point1_ptr->superblock_ptr());

        // The consistency point's blocks lie below its file_size: a file
        // cut shorter (copied in part, truncated) has lost some of them, and
        // a growth would fill them with zeros (G1, G5).
        if (cp1_sb->file_size() > buffer_size()) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "The store's file is {} bytes, shorter than the {} bytes its last consistency point records: "
                "the file has been truncated or copied in part",
                buffer_size(), cp1_sb->file_size()));
        }

        // A read context of a store of branches (docs/sql-branches-design.md
        // 5.0): as QUEUE's, the consistency point only; it follows the heads
        // the writer publishes and reads no counters (their area is the
        // writer's, rewritten at its points).
        if (read_context_ && !main_sb->is_queue_reclamation())
        {
            set_reclamation(SWMRReclamation::COUNTERS);
            has_block_counters_ = false;
            consistency_point1_ptr->set_branch("main");   // the context's own chain: it opens heads by position
            history_tree_.load_consistency_point(consistency_point1_ptr.get());
            needs_recovery_ = false;
            return;
        }

        if (main_sb->is_queue_reclamation())
        {
            // No history container and no counters: the consistency point,
            // the queue it left and the pool.
            set_reclamation(SWMRReclamation::QUEUE);
            consistency_point1_ptr->set_branch("main");
            if (consistency_point2_ptr) consistency_point2_ptr->set_branch("main");
            history_tree_.load_consistency_point(consistency_point1_ptr.get(), consistency_point2_ptr.get());
            // The queue is the writer's: a read context's store frees nothing.
            if (!read_context_) {
                check_loaded_evictions(cp1_sb.get());
            }
            needs_recovery_ = false;

            if (!read_only_) {
                allocation_pool_.load(
                    cp1_sb->allocation_pool_data(),
                    HEADER_SIZE / BASIC_BLOCK_SIZE,
                    cp1_sb->file_size() / BASIC_BLOCK_SIZE
                );
            }
            begin_confirming();
            return;
        }

        // Read snapshot history and
        // preload all transient snapshots into the
        // eviction queue
        auto ptr = do_open_readonly(consistency_point1_ptr.get());

        using MetaT = std::pair<SnapshotID, SWMRSnapshotMetadata<ApiProfile<Profile>>>;
        std::vector<MetaT> metas;

        ptr->for_each_history_entry([&](const auto& snapshot_id, const auto& snapshot_meta) {
            metas.push_back(MetaT(snapshot_id, snapshot_meta));
        });

        history_tree_.load(metas, consistency_point1_ptr.get(), consistency_point2_ptr.get());

        needs_recovery_ = !main_sb->is_clean();

        if (read_only_)
        {
            // The allocation pool is needed only for writing. Rebuilding the
            // counters of an unclean store would walk every snapshot; an
            // inspector that wants them can compute them itself.
            has_block_counters_ = !needs_recovery_;
            if (has_block_counters_) {
                read_block_counters(main_sb);
                // check() compares them with the BlockMap (B6).
                dead_block_ids_ = find_dead_block_ids();
            }
        }
        else {
            // Loaded data: a corrupted pool fails the open (CORRUPT_DATA).
            allocation_pool_.load(
                cp1_sb->allocation_pool_data(),
                HEADER_SIZE / BASIC_BLOCK_SIZE,
                cp1_sb->file_size() / BASIC_BLOCK_SIZE
            );

            if (main_sb->is_clean()) {
                read_block_counters(main_sb);
            }
            else {
                rebuild_block_counters();
            }
            dead_block_ids_ = find_dead_block_ids();
            dead_block_ids_added_last_ = 0;
        }
    }

public:
    // Cow (docs/cow-block-ids.md, B6): the IDs the head's BlockMap maps and
    // no live block has. In memory only: an open finds them again.
    const std::vector<BlockID>& dead_block_ids() const noexcept {
        return dead_block_ids_;
    }

    // How many the last commit added (B9: a sweep removes at least twice as many).
    size_t dead_block_ids_added_last() const noexcept {
        return dead_block_ids_added_last_;
    }

    // A commit: how many of the smallest dead IDs it removed, and the ones
    // its frees added. The list stays sorted (B9).
    void commit_dead_block_ids(size_t swept, std::vector<BlockID>&& freed)
    {
        dead_block_ids_.erase(dead_block_ids_.begin(), dead_block_ids_.begin() + static_cast<ptrdiff_t>(swept));
        std::sort(freed.begin(), freed.end());
        const auto mid = static_cast<ptrdiff_t>(dead_block_ids_.size());
        dead_block_ids_.insert(dead_block_ids_.end(), freed.begin(), freed.end());
        std::inplace_merge(dead_block_ids_.begin(), dead_block_ids_.begin() + mid, dead_block_ids_.end());
        dead_block_ids_added_last_ = freed.size();
    }

protected:
    // Sorted (B9).
    std::vector<BlockID> dead_block_ids_;
    size_t dead_block_ids_added_last_{};

    std::vector<BlockID> find_dead_block_ids()
    {
        std::vector<BlockID> dead;
        if (history_tree_.head()) {
            auto head = do_open_readonly(history_tree_.head());
            head->for_each_mapped_block_id([&](const BlockID& id) {
                if (!block_counters_.get(id)) {
                    dead.push_back(id);
                }
            });
        }
        std::sort(dead.begin(), dead.end());
        return dead;
    }

    // B6: the BlockMap maps the live blocks and the dead IDs the store keeps.
    void check_dead_block_ids(const CheckResultConsumerFn& consumer)
    {
        auto found = find_dead_block_ids();
        auto kept = dead_block_ids_;
        std::sort(found.begin(), found.end());
        std::sort(kept.begin(), kept.end());
        if (found != kept) {
            std::vector<BlockID> lost, extra;
            std::set_difference(found.begin(), found.end(), kept.begin(), kept.end(), std::back_inserter(lost));
            std::set_difference(kept.begin(), kept.end(), found.begin(), found.end(), std::back_inserter(extra));
            consumer(CheckSeverity::ERROR, format_u8(
                "The BlockMap has {} IDs of no live block the store does not know as dead, "
                "and the store keeps {} dead IDs the BlockMap does not have",
                lost.size(), extra.size()
            ));
        }
    }


    // Loaded data: a chain of counter blocks stays in its
    // slot's area, block-aligned, each block visited once at most, and holds
    // what its capacity allows (a damaged next position panicked on
    // alignment, looped, or read past the block).
    void check_chain_block(const SuperblockT* superblock, uint64_t slot, uint64_t pos, uint64_t visited,
                           uint64_t size, uint64_t capacity, const char* what)
    {
        // The area is in 4K blocks; a chain block is COUNTER_BLOCK_SIZE.
        const uint64_t area = counters_area_pos(superblock, slot);
        const uint64_t area_bytes = superblock->global_block_counters_blocks() / 2 * BASIC_BLOCK_SIZE;
        const uint64_t area_blocks = area_bytes / COUNTER_BLOCK_SIZE;
        if (pos < area || (pos - area) % COUNTER_BLOCK_SIZE != 0 || pos - area + COUNTER_BLOCK_SIZE > area_bytes ||
                pos + COUNTER_BLOCK_SIZE > buffer_size()) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} is outside of its area [{}, {} blocks)", what, pos, area, area_blocks));
        }
        if (visited >= area_blocks) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "{} blocks form a chain longer than their area", what));
        }
        if (size == 0 || size > capacity) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} has {} entries of {}", what, pos, size, capacity));
        }
    }

    // CR2: a chain is written forward through its area: a next block at or
    // before the current one is damage (a chain looping back to itself read
    // a block twice, and the count still matched).
    // A chain block of another consistency point (format 9; review M-R12):
    // its write was lost, the area kept an older one.
    static void check_chain_cp(const SuperblockT* header, uint64_t pos, uint64_t cp, const char* what)
    {
        if (MMA_UNLIKELY(cp != header->consistency_point_sequence_id())) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} is of consistency point {}, its header's is {}: a lost write",
                what, pos, cp, header->consistency_point_sequence_id()));
        }
    }

    static void check_chain_forward(uint64_t pos, uint64_t next, bool more, const char* what)
    {
        if (more && next <= pos) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "{} block at {} names {} as the next: a chain goes forward", what, pos, next));
        }
    }

    void read_block_counters(SharedSBPtr<SuperblockT> head_sb)
    {
        // The header of consistency point N is in slot N % 2.
        const uint64_t slot = head_sb->consistency_point_sequence_id() % 2;
        auto ctr_file_pos = counters_area_pos(head_sb.get(), slot);
        auto size = head_sb->global_block_counters_size();

        for (uint64_t cnt = 0, visited = 0; cnt < size; visited++)
        {
            check_chain_block(head_sb.get(), slot, ctr_file_pos, visited, 1, 1, "A counters");
            auto blk = get_counter_block(ctr_file_pos);
            check_chain_block(head_sb.get(), slot, ctr_file_pos, visited, blk->size(),
                              std::min<uint64_t>(blk->capacity(), CounterBlockT::capacity_for(COUNTER_BLOCK_SIZE)), "A counters");
            check_chain_cp(head_sb.get(), ctr_file_pos, blk->cp(), "A counters");
            if (blk->size() > size - cnt) {
                throw_error(make_error(ErrorCode::CORRUPT_DATA,
                    "A counters block at {} has {} counters, {} are left of {}", ctr_file_pos, blk->size(), size - cnt, size));
            }

            for (const auto& ctr_storage: blk->counters()) {
                block_counters_.set(ctr_storage.block_id, ctr_storage.counter);
            }

            cnt += blk->size();
            check_chain_forward(ctr_file_pos, blk->next_block_pos(), cnt < size, "A counters");
            ctr_file_pos = blk->next_block_pos();
        }
    }

    void rebuild_block_counters()
    {
        for (auto& descr: ordered_snapshot_descriptors()) {
            do_open_readonly(descr)->build_block_refcounters(block_counters_);
        }
    }



    [[noreturn]] void refuse_confirmed_apart()
    {
        throw_error(make_error(ErrorCode::UNSUPPORTED,
            "Commits can be confirmed later in an OLTP store only (SWMRParams::confirmed_apart())"));
    }

    void check_shown_apart() const
    {
        if (shown_apart_ && !confirmed_apart_) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "SWMRParams::shown_apart() is of a store whose commits are confirmed later: it needs confirmed_apart()"));
        }
    }

    void init_store()
    {
        if (confirmed_apart_ && !is_queue_mode()) {
            refuse_confirmed_apart();
        }
        check_shown_apart();
        // HS6, E23: an old store's slots are zeroed, durable, before either
        // new one is written: a create that crashed after its first slot
        // write opened the old store from the other slot (over a device
        // whose blocks the create may have discarded).
        invalidate_header_slot(0);
        invalidate_header_slot(1);

        auto sb0 = get_superblock(0);
        auto sb1 = get_superblock(BASIC_BLOCK_SIZE);

        sb0->init(0, buffer_size(), SnapshotID{}, BASIC_BLOCK_SIZE, 0, 0, store_params_);
        sb0->set_reclamation(reclamation_);
        sb0->build_superblock_description();

        sb1->init(BASIC_BLOCK_SIZE, buffer_size(), SnapshotID{}, BASIC_BLOCK_SIZE, 1, 1, store_params_);
        sb1->set_reclamation(reclamation_);
        sb1->build_superblock_description();

        // The slots are copies (block_swmr_store_base.hpp), written here
        // (FUA writes).
        store_superblock(sb0.get(), 0);
        store_superblock(sb1.get(), 1);

        auto snapshot_descriptor_ptr = history_tree_.new_snapshot_descriptor("main");

        writer_mutex_.lock();
        check_no_writers();

        auto ptr = do_create_writable_for_init(snapshot_descriptor_ptr);
        ptr->finish_store_initialization();
        begin_confirming();
    }

private:
    CDescrPtr get_branch_head_read_sync(U8StringView name) const  {
        LockGuard lock(history_mutex_);
        return history_tree_.get_branch_head(name);
    }

    std::vector<CDescrPtr> get_last_snapshot_for_rollback_sync() const
    {
        LockGuard lock(history_mutex_);
        return history_tree_.get_rollback_span();
    }

    template <typename T1, typename T2>
    constexpr static T2 DivUp(T1 v, T2 d) {
        return v / d + (v % d > 0);
    }
};

}
