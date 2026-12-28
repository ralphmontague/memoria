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

#include <memoria/store/device/shared_device.hpp>

#include <memoria/core/tools/block_hash.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace memoria::store {

namespace {

struct Header {
    static constexpr char MAGIC[8] = {'M', 'M', 'A', 'P', 'A', 'R', 'T', 'S'};
    char magic[8];
    uint64_t version;
    uint64_t parts;
    uint64_t chunk;
    uint64_t check;                 // of what is before it

    uint64_t computed() const noexcept
    {
        return block_hash({reinterpret_cast<const uint8_t*>(this), offsetof(Header, check)}).lo;
    }
};

}

struct SharedDevice::Impl {
    using Clock = std::chrono::steady_clock;
    // Blocks of one commit follow each other within some 30 us. A part that has not written for this long has other work.
    static constexpr std::chrono::microseconds SILENT{150};

    BlockDevicePtr base;
    uint64_t parts{}, chunk{};

    std::mutex grows;               // one allocate() of the base at a time

    std::mutex lock;
    std::condition_variable ended;
    uint64_t begun{}, done{};       // flushes, by number; under the lock, as all below
    bool under_way{};
    std::optional<Error> failed;
    std::condition_variable written;
    uint64_t writers{};             // parts that wrote since their last barrier
    Clock::duration takes{};        // a flush, about

    std::atomic<Clock::rep> last_write{};
    std::atomic<uint64_t> asked{}, made{}, held{};

    uint64_t row() const noexcept { return parts * chunk; }

    static std::unexpected<Error> again(const Error& e) { return make_error(error_code(e), "{}", e.message()); }

    void begin_writing()
    {
        const std::lock_guard guard(lock);
        writers++;
    }
    // Under the lock.
    void end_writing()
    {
        if (--writers == 0) {
            written.notify_all();
        }
    }

    // A disk holds up the writes that come during a flush. So the flush waits for the parts that are in the middle of their writes, which then share it
    // too: at most as long as a flush takes, and not for a part that wrote and does something else now (SD7).
    void wait_for_writers(std::unique_lock<std::mutex>& guard)
    {
        if (writers == 0 || takes == Clock::duration::zero()) {
            return;
        }
        const auto most = Clock::now() + takes;
        bool waited = false;
        while (writers > 0) {
            const auto till = std::min(most, Clock::time_point(Clock::duration(last_write.load(std::memory_order_relaxed))) + SILENT);
            if (till <= Clock::now()) {
                break;
            }
            waited = true;
            written.wait_until(guard, till);
        }
        held.fetch_add(waited, std::memory_order_relaxed);
    }

    // A flush that begins after the call has ended (SD3). `wrote`: the caller is one of `writers`, and has written all it wanted to.
    Expected<void> flush(bool wrote = false)
    {
        asked.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock guard(lock);
        if (wrote) {
            end_writing();
        }
        const uint64_t need = begun + 1;        // the one under way may have begun before the caller's writes ended
        while (!failed && done < need) {
            if (under_way) {
                ended.wait(guard);
                continue;
            }
            under_way = true;
            wait_for_writers(guard);            // who asks meanwhile is served by this one
            const uint64_t mine = ++begun;
            guard.unlock();
            const auto t0 = Clock::now();
            auto st = base->barrier();
            const auto took = Clock::now() - t0;
            made.fetch_add(1, std::memory_order_relaxed);
            guard.lock();
            takes = takes == Clock::duration::zero() ? took : (takes * 7 + took) / 8;
            under_way = false;
            if (st) {
                done = mine;
            }
            else {
                failed.emplace(std::move(st.error()));      // for good (SD5)
            }
            ended.notify_all();
        }
        return failed ? Expected<void>(again(*failed)) : Expected<void>();
    }
};

class SharedDevice::Part final: public BlockDevice {
    std::shared_ptr<SharedDevice> owner_;
    Impl& of_;
    uint64_t index_, size_;

    // The bytes of the part from `pos` on, piece by piece: where they are in the base, and how many of `length` lie together.
    template <typename Fn>
    Expected<void> pieces(uint64_t pos, uint64_t length, Fn&& fn) const
    {
        while (length > 0) {
            const uint64_t in = pos % of_.chunk;
            const uint64_t n = std::min(length, of_.chunk - in);
            LOGOS_TRY_VOID(fn(FIRST + pos / of_.chunk * of_.row() + index_ * of_.chunk + in, n));
            pos += n;
            length -= n;
        }
        return {};
    }

    Expected<void> check(uint64_t pos, uint64_t length, const char* what) const
    {
        if (pos > size_ || length > size_ - pos) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: {} of {} bytes at {} is past the size {}", describe(), what, length, pos, size_);
        }
        return {};
    }

    template <typename Seg, typename Fn>
    Expected<void> transfer(uint64_t pos, std::span<const Seg> segments, const char* what, Fn&& fn) const
    {
        uint64_t total = 0;
        for (const Seg& s: segments) {
            total += s.size();
        }
        LOGOS_TRY_VOID(check(pos, total, what));
        if (pos % of_.chunk + total <= of_.chunk) {
            return pieces(pos, total, [&](uint64_t at, uint64_t) { return fn(at, segments); });
        }
        std::vector<Seg> some;
        size_t first = 0, from = 0;             // the segment to go on with, and where in it
        return pieces(pos, total, [&](uint64_t at, uint64_t n) {
            some.clear();
            while (n > 0) {
                const size_t take = std::min<uint64_t>(n, segments[first].size() - from);
                if (take) {
                    some.push_back(segments[first].subspan(from, take));
                }
                n -= take;
                from += take;
                if (from == segments[first].size()) {
                    first++;
                    from = 0;
                }
            }
            return fn(at, std::span<const Seg>(some));
        });
    }

public:
    Part(std::shared_ptr<SharedDevice> owner, uint64_t index, uint64_t size) noexcept:
        owner_(std::move(owner)), of_(*owner_->impl_), index_(index), size_(size)
    {}
    ~Part() noexcept override
    {
        if (writing_) {
            const std::lock_guard guard(of_.lock);
            of_.end_writing();
        }
    }

    size_t alignment() const noexcept override { return of_.base->alignment(); }
    uint64_t size() const noexcept override { return size_; }
    std::string describe() const override { return std::format("part {} of {}", index_, of_.base->describe()); }

    // How far the base may reach, in whole rows.
    uint64_t max_size() const noexcept override
    {
        const uint64_t most = of_.base->max_size();
        return most == ~uint64_t{0} ? most : most < FIRST ? 0 : (most - FIRST) / of_.row() * of_.chunk;
    }

    DeviceLimits limits() const noexcept override
    {
        auto l = of_.base->limits();
        l.native_fua = false;                   // a write and a barrier: a flush of its own would be shared with nobody
        return l;
    }

    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override
    {
        return readv(pos, std::span<const std::span<uint8_t>>(&out, 1));
    }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override
    {
        return writev(pos, std::span<const std::span<const uint8_t>>(&in, 1), false);
    }
    Expected<void> readv(uint64_t pos, std::span<const std::span<uint8_t>> segments) override
    {
        return transfer(pos, segments, "a read", [&](uint64_t at, std::span<const std::span<uint8_t>> s) { return of_.base->readv(at, s); });
    }
    Expected<void> writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua) override
    {
        if (!writing_) {
            writing_ = true;
            of_.begin_writing();
        }
        const auto now = [&] { of_.last_write.store(Impl::Clock::now().time_since_epoch().count(), std::memory_order_relaxed); };
        now();
        auto st = transfer(pos, segments, "a write", [&](uint64_t at, std::span<const std::span<const uint8_t>> s) { return of_.base->writev(at, s, false); });
        now();
        LOGOS_TRY_VOID(std::move(st));
        return fua ? barrier() : Expected<void>();
    }
    Expected<void> barrier() override { return of_.flush(std::exchange(writing_, false)); }

    Expected<void> grow(uint64_t new_size) override
    {
        if (new_size % alignment()) {
            panic("{}: size {} must be a multiple of {}", describe(), new_size, alignment());
        }
        if (new_size > max_size()) {
            return make_error(ErrorCode::OUT_OF_SPACE, "{}: it can have {} bytes, not {}", describe(), max_size(), new_size);
        }
        // From the beginning: after an open size() is what may be there, holes with it, and the space must be there before it is written.
        const std::lock_guard guard(of_.grows);
        LOGOS_TRY_VOID(pieces(allocated_, new_size > allocated_ ? new_size - allocated_ : 0, [&](uint64_t at, uint64_t n) { return of_.base->allocate(at, n); }));
        allocated_ = std::max(allocated_, new_size);
        size_ = std::max(size_, new_size);
        return {};
    }

    Expected<void> discard(uint64_t pos, uint64_t length) override
    {
        LOGOS_TRY_VOID(check(pos, length, "a discard"));
        return pieces(pos, length, [&](uint64_t at, uint64_t n) { return of_.base->discard(at, n); });
    }

private:
    uint64_t allocated_{};                      // up to here this device has asked for space
    bool writing_{};                            // it wrote since its last barrier
};

SharedDevice::SharedDevice(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
SharedDevice::~SharedDevice() noexcept = default;

Expected<std::shared_ptr<SharedDevice>> SharedDevice::make(BlockDevicePtr base, uint64_t parts, uint64_t chunk)
{
    const size_t unit = base->alignment();
    if (parts == 0 || parts > MAX_PARTS || chunk == 0 || chunk % unit) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}: {} parts in chunks of {} bytes: there are 1 to {} parts, and a chunk is a multiple of {}",
                          base->describe(), parts, chunk, MAX_PARTS, unit);
    }
    auto impl = std::make_unique<Impl>();
    impl->base = std::move(base);
    impl->parts = parts;
    impl->chunk = chunk;
    // What was there is no device from now on, before anything of it is written over.
    LOGOS_TRY_VOID(impl->base->allocate(0, FIRST));
    const AlignedBuffer zeros(unit, unit);
    LOGOS_TRY_VOID(impl->base->write(0, zeros.span()));
    LOGOS_TRY_VOID(impl->base->barrier());
    return std::shared_ptr<SharedDevice>(new SharedDevice(std::move(impl)));
}

Expected<void> SharedDevice::seal()
{
    // The parts first: a header says that all of them are there.
    LOGOS_TRY_VOID(impl_->flush());
    Header h{};
    std::memcpy(h.magic, Header::MAGIC, sizeof(h.magic));
    h.version = 1;
    h.parts = impl_->parts;
    h.chunk = impl_->chunk;
    h.check = h.computed();
    AlignedBuffer block(impl_->base->alignment(), impl_->base->alignment());
    std::memcpy(block.data(), &h, sizeof(h));
    LOGOS_TRY_VOID(impl_->base->write(0, block.span()));
    return impl_->flush();
}

Expected<std::shared_ptr<SharedDevice>> SharedDevice::open(BlockDevicePtr base)
{
    const auto none = [&] { return make_error(ErrorCode::NOT_FOUND, "{} has no stores, or their making was cut", base->describe()); };
    if (base->size() < FIRST) {
        return none();
    }
    AlignedBuffer block(base->alignment(), base->alignment());
    LOGOS_TRY_VOID(base->read(0, block.span()));
    if (std::ranges::all_of(block.span(), [](uint8_t b) { return b == 0; })) {
        return none();
    }
    Header h;
    std::memcpy(&h, block.data(), sizeof(h));
    if (std::memcmp(h.magic, Header::MAGIC, sizeof(h.magic)) != 0) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} is no device of many stores", base->describe());
    }
    if (h.check != h.computed()) {
        return make_error(ErrorCode::CORRUPT_DATA, "{}: its header is damaged", base->describe());
    }
    if (h.version != 1) {
        return make_error(ErrorCode::UNSUPPORTED, "{}: its version is {}, and 1 is known", base->describe(), h.version);
    }
    auto impl = std::make_unique<Impl>();
    impl->base = std::move(base);
    impl->parts = h.parts;
    impl->chunk = h.chunk;
    return std::shared_ptr<SharedDevice>(new SharedDevice(std::move(impl)));
}

uint64_t SharedDevice::parts() const noexcept { return impl_->parts; }

SharedDevice::Stats SharedDevice::stats() const noexcept
{
    return {impl_->asked.load(std::memory_order_relaxed), impl_->made.load(std::memory_order_relaxed), impl_->held.load(std::memory_order_relaxed)};
}

Expected<BlockDevicePtr> SharedDevice::make_part(uint64_t index, uint64_t size)
{
    if (index >= impl_->parts) {
        panic("{}: part {} of {}", impl_->base->describe(), index, impl_->parts);
    }
    auto part = std::make_unique<Part>(shared_from_this(), index, 0);
    LOGOS_TRY_VOID(part->grow(size));
    return part;
}

BlockDevicePtr SharedDevice::part(uint64_t index)
{
    if (index >= impl_->parts) {
        panic("{}: part {} of {}", impl_->base->describe(), index, impl_->parts);
    }
    const uint64_t all = impl_->base->size() - FIRST, rows = all / impl_->row(), rest = all % impl_->row(), before = index * impl_->chunk;
    const uint64_t size = rows * impl_->chunk + std::min(impl_->chunk, rest > before ? rest - before : 0);
    return std::make_unique<Part>(shared_from_this(), index, size);
}

}
