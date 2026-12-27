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

#include <memoria/machine/stored_machine.hpp>

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/memoria.hpp>
#include <memoria/memoria_app_init.hpp>

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <vector>

namespace memoria::machine {

namespace {

using Values = Multimap<BigInt, UTinyInt>;
using Ctr = ICtrApi<Values, CoreApiProfile>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID values_id()
{
    CtrID id(1, 0x4d41, 0x4d41, 1);
    id.set_type(CtrID::Type::TYPE1);
    return id;
}

// The container as a shelf, for as long as a snapshot or a transaction is.
class CtrShelf final: public circuit::Shelf {
public:
    explicit CtrShelf(Ctr& ctr): ctr_(ctr), written_(&ctr) {}
    explicit CtrShelf(const Ctr& ctr): ctr_(ctr) {}

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        Expected<void> st{};
        std::vector<uint8_t> buf;
        LOGOS_TRY_VOID(catch_as_error([&] {
            for (auto cur = ctr::lower_bound(ctr_, from); cur && int64_t(cur.key()) < to; cur.advance()) {
                auto more = fn(int64_t(cur.key()), bytes_at(cur, buf));
                if (!more) {
                    st = std::unexpected(std::move(more.error()));
                }
                if (!more || !*more) {
                    return;
                }
            }
        }));
        return st;
    }
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override
    {
        return catch_as_error([&] { written_->upsert(number, Span<const uint8_t>(value.data(), value.size())); });
    }
    Expected<void> drop(int64_t from, int64_t to) override
    {
        return catch_as_error([&] { (void)written_->remove_all(from, to); });
    }

private:
    // In the leaf, or gathered into `buf` when the value goes on past it.
    template <typename Cur>
    static std::span<const uint8_t> bytes_at(const Cur& cur, std::vector<uint8_t>& buf)
    {
        const auto& f = *cur.frame();
        const size_t i = cur.index_in_chunk();
        if (i + 1 < f.stream(0).size) {
            const auto [a, b] = f.template run_at<1>(i);
            const auto st = f.template column_at<1>().storage();
            return {reinterpret_cast<const uint8_t*>(st.data()) + a, size_t(b - a)};
        }
        buf.clear();
        for (const auto& col: cur.run().spans()) {
            const auto st = col.storage();
            buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(st.data()), reinterpret_cast<const uint8_t*>(st.data()) + st.size());
        }
        return buf;
    }

    const Ctr& ctr_;
    Ctr* written_{};                    // none: an open only reads
};

}

struct StoredMachine::Impl {
    SharedPtr<IOLTPStore<CoreApiProfile>> store;
    std::unique_ptr<circuit::Machine> machine;
    circuit::MachineState state{};
    bool is_new{};

    // The last commit, from the first that reads it till the next one is made.
    struct Last {
        decltype(std::declval<IOLTPStore<CoreApiProfile>&>().open()) snapshot;
        decltype(find<Values>(std::declval<const decltype(snapshot)&>(), CtrID())) ctr;
        CtrShelf shelf;

        explicit Last(IOLTPStore<CoreApiProfile>& store): snapshot(store.open()), ctr(find<Values>(snapshot, values_id())), shelf(*ctr) {}
    };
    std::unique_ptr<Last> last;
    Expected<circuit::Shelf*> between()
    {
        if (!last) {
            LOGOS_TRY(last, catch_as_error([&] { return std::make_unique<Last>(*store); }));
        }
        return &last->shelf;
    }

    ~Impl() noexcept
    {
        last.reset();
        if (store) {
            (void)catch_as_error([&] { store->close(); });
        }
    }
};

StoredMachine::StoredMachine(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
StoredMachine::~StoredMachine() noexcept = default;

Expected<std::unique_ptr<StoredMachine>> StoredMachine::open(const std::string& path, const Settings& settings) { return open(path, settings, nullptr); }

Expected<std::unique_ptr<StoredMachine>> StoredMachine::open(const std::string& path, const Settings& settings, std::shared_ptr<const circuit::MachineType> type)
{
    static std::once_flag init;
    std::call_once(init, [] { InitMemoriaExplicit(); });

    auto impl = std::make_unique<Impl>();
    impl->machine = type ? std::make_unique<circuit::Machine>(std::move(type)) : std::make_unique<circuit::Machine>();
    impl->state = circuit::MachineState(settings.state);
    std::error_code ec;
    const bool there = std::filesystem::exists(path, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
    }
    if (there) {
        LOGOS_TRY(const bool ours, catch_as_error([&] { return is_oltp_store(U8String(path)); }));
        if (!ours) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not a store of a machine", path);
        }
    }
    LOGOS_TRY_VOID(catch_as_error([&] {
        impl->store = there ? open_oltp_store(U8String(path), SWMRParams().cache_size(settings.cache_mb << 20))
                            : create_oltp_store(U8String(path), SWMRParams(4).cache_size(settings.cache_mb << 20));
        impl->store->set_async(false);
    }));
    // One without containers is a file whose maker stopped before the first commit.
    LOGOS_TRY(const auto names, catch_as_error([&] { return impl->store->open()->container_names(); }));
    const auto id = values_id();
    if (std::ranges::find(names, id) == names.end()) {
        if (!names.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with something else in it, not a machine's", path);
        }
        LOGOS_TRY_VOID(impl->store->write([&](auto& txn) {
            txn.set_consistency_point(ConsistencyPoint::YES);
            memoria::create<Values>(txn, Values(), id);
        }));
    }
    LOGOS_TRY(circuit::Shelf* const shelf, impl->between());
    auto was = impl->state.open(*shelf, *impl->machine, [of = impl.get()] { return of->between(); });
    if (!was) {
        return make_error(error_code(was.error()), "{}: {}", path, was.error().message());
    }
    impl->is_new = !*was;
    return std::unique_ptr<StoredMachine>(new StoredMachine(std::move(impl)));
}

Expected<std::shared_ptr<const circuit::MachineType>> StoredMachine::type(const std::string& path, const Settings& settings)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return make_error(ErrorCode::NOT_FOUND, "{}: there is no such file, and a type is read of one", path);
    }
    LOGOS_TRY(const auto stored, open(path, settings));
    if (stored->is_new()) {
        return make_error(ErrorCode::NOT_FOUND, "{} has no machine, and a type is made of one", path);
    }
    auto type = circuit::MachineType::make(std::move(stored->impl_->machine));
    if (!type) {
        return make_error(error_code(type.error()), "{}: {}", path, type.error().message());
    }
    return type;
}

circuit::Machine& StoredMachine::machine() noexcept { return *impl_->machine; }
bool StoredMachine::is_new() const noexcept { return impl_->is_new; }
const circuit::MachineState::Stats& StoredMachine::stats() const noexcept { return impl_->state.stats(); }

Expected<void> StoredMachine::commit()
{
    if (!impl_->state.unsaved(*impl_->machine)) {
        return {};
    }
    auto st = impl_->store->write([&](auto& txn) -> Expected<void> {
        txn.set_consistency_point(ConsistencyPoint::YES);
        const auto ctr = find<Values>(txn, values_id());
        CtrShelf shelf(*ctr);
        return impl_->state.write(shelf, *impl_->machine);
    });
    impl_->state.done(*impl_->machine, bool(st));
    impl_->last.reset();
    return st;
}

}
