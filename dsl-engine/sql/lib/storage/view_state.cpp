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

// What the incremental views' keeper has in the store (docs/sql-datalog-views-design.md, 17), and
// the marks of tables, which say whether it is still true.

#include "internal.hpp"

namespace memoria::sql {

using namespace storage_impl;

bool Storage::keeps_view_state() const noexcept { return !impl_->sh->path.empty(); }

Expected<void> Storage::view_state(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn)
{
    LOGOS_TRY(auto* const c, impl_->view_state(false));
    if (!c) return {};
    Expected<void> status{};
    std::vector<uint8_t> buf;
    LOGOS_TRY_VOID(catch_as_error([&]{
        for (auto cur = ctr::lower_bound(*c, from); cur && int64_t(cur.key()) < to; cur.advance()) {
            auto more = fn(int64_t(cur.key()), Impl::run_bytes(cur, buf));
            if (!more) status = std::unexpected(std::move(more.error()));
            if (!more || !*more) return;
        }
    }));
    return status;
}

Expected<void> Storage::put_view_state(int64_t number, std::span<const uint8_t> value)
{
    LOGOS_TRY(auto* const c, impl_->view_state(true));
    return catch_as_error([&]{ Impl::clustered_put(*c, number, value); });
}

Expected<void> Storage::drop_view_state(int64_t from, int64_t to)
{
    LOGOS_TRY(auto* const c, impl_->view_state(false));
    if (!c) return {};
    return catch_as_error([&]{ (void)c->remove_all(from, to); });
}

Expected<void> Storage::drop_view_state()
{
    LOGOS_TRY(auto* const c, impl_->view_state(false));
    if (!c) return {};
    impl_->clustereds.erase(ViewStateCtr);
    return catch_as_error([&]{ (void)impl_->wsnp()->drop_ctr(ctr_id(ViewStateCtr)); });
}

Expected<std::optional<Hash128>> Storage::rows_mark(uint64_t table)
{
    const auto t = catalog().table_of_rid(table);
    if (!t || t->part_spec) return std::nullopt;
    const auto of = [&](auto* c) {
        return catch_as_error([&]() -> std::optional<Hash128> {
            // Two containers have no block in common, so its number adds nothing.
            return c->root_block()->version_mark();
        });
    };
    if (t->cluster >= 0) {
        LOGOS_TRY(auto* const c, impl_->clustered(t->ctr));
        return of(c);
    }
    LOGOS_TRY(auto* const h, impl_->heap(t->ctr));
    return of(h);
}

}
