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

#include "kept.hpp"

#include <algorithm>

namespace memoria::sql {

Expected<uint64_t> KeptRows::spill_row(RowRef r)
{
    bytes_.clear();
    codec_.encode(r, bytes_);
    return spill_->append(bytes_);
}

Expected<void> KeptRows::append(RowRef r, Ctx& ctx)
{
    if (spill_) {
        LOGOS_TRY_VOID(spill_row(r));
        return {};
    }
    LOGOS_TRY_VOID(rows_.append(r));
    if (ctx.work_mem <= 0 || !ctx.st || ++since_check_ < 256) return {};
    since_check_ = 0;
    if (int64_t(rows_.bytes()) <= ctx.work_mem) return {};
    LOGOS_TRY(spill_, SpillFile::create(ctx.st));
    Row v(rows_.arity());
    for (size_t i = 0; i < rows_.size(); i++) {
        rows_.decode(i, v);
        LOGOS_TRY_VOID(spill_row(v));
    }
    rows_.clear();
    return {};
}

Expected<bool> KeptRows::each(Ctx& ctx, const Each& f)
{
    Row out(codec_.layout().arity());
    if (!spill_) {
        for (size_t i = 0; i < rows_.size(); i++) {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            rows_.decode(i, out);
            LOGOS_TRY(const bool more, f(i, out));
            if (!more) return false;
        }
        return true;
    }
    SpillReader rd(*spill_, 0, spill_->size());
    std::string_view b;
    for (uint64_t at = 0;;) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        LOGOS_TRY(const bool there, rd.next(b));
        if (!there) return true;
        codec_.decode(b, out);
        LOGOS_TRY(const bool more, f(at, out));
        if (!more) return false;
        at += (4 + b.size() + 7) / 8 * 8;           // as SpillFile::append pads it
    }
}

Expected<bool> KeptRows::give_at(std::span<const std::pair<uint64_t, uint64_t>> at, Ctx& ctx, const Sink& sink)
{
    Row out(codec_.layout().arity());
    for (const auto& [hash, place]: at) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        std::optional<SpillReader> rd;              // its bytes live while the row is given
        if (spill_) {
            std::string_view b;
            rd.emplace(*spill_, place, spill_->size());
            LOGOS_TRY(const bool there, rd->next(b));
            if (!there) return make_error(ErrorCode::CORRUPT_DATA, "a spill lacks a row that was kept in it");
            codec_.decode(b, out);
        }
        else rows_.decode(size_t(place), out);
        LOGOS_TRY(const bool more, give(sink, out, ctx));
        if (!more) return false;
    }
    return true;
}

namespace {

// The rows of `p`'s input: the input's own when it keeps them for others too.
Expected<void> keep(const Plan& p, KeptRead& k, Ctx& ctx)
{
    if (k.rows) return {};
    const Plan& in = *p.inputs[0];
    if (in.kind == PK::kept && in.all) {
        auto& has = ctx.kept[&in];
        if (!has) has = std::make_shared<KeptRead>();
        const auto h = has;
        LOGOS_TRY_VOID(keep(in, *h, ctx));
        k.rows = h->rows;
        return {};
    }
    auto rows = std::make_shared<KeptRows>(p.types);
    LOGOS_TRY_VOID(run(in, ctx, [&](RowRef r) -> Expected<bool> {
        LOGOS_TRY_VOID(rows->append(r, ctx));
        return true;
    }));
    k.rows = std::move(rows);
    return {};
}

// 16 bytes a row; past work_mem none.
Expected<void> make_index(const Plan& p, KeptRead& k, Ctx& ctx)
{
    const auto& keys = p.keyed->keys;
    const size_t most = ctx.work_mem > 0 ? size_t(ctx.work_mem) / sizeof(k.at[0]) : SIZE_MAX;
    Row key(keys.size());
    LOGOS_TRY(const bool whole, k.rows->each(ctx, [&](uint64_t place, RowRef row) -> Expected<bool> {
        for (size_t i = 0; i < keys.size(); i++) {
            LOGOS_TRY(key[i], eval(*keys[i], row, ctx));
            if (key[i].null) return true;           // = NULL holds for no row
        }
        if (k.at.size() == most) return false;
        k.at.emplace_back(hash_values(key), place);
        return true;
    }));
    k.indexed = true;
    k.too_large = !whole;
    if (k.too_large) k.at = {};
    std::ranges::sort(k.at);
    return {};
}

}

Expected<bool> run_kept(const Plan& p, Ctx& ctx, const Sink& sink)
{
    if (!p.all && !p.keyed) return run(*p.inputs[0], ctx, sink);        // one reader, once
    auto& entry = ctx.kept[&p];
    if (!entry) entry = std::make_shared<KeptRead>();
    const auto k = entry;
    if (p.keyed && !std::exchange(k->run_before, true)) return run(*p.inputs[0], ctx, sink);
    LOGOS_TRY_VOID(keep(p, *k, ctx));
    const bool by_key = p.keyed && !p.keyed->keys.empty();
    if (by_key && !k->indexed) { LOGOS_TRY_VOID(make_index(p, *k, ctx)); }
    if (!by_key || k->too_large) return k->rows->each(ctx, [&](uint64_t, RowRef r) { return give(sink, r, ctx); });
    const auto& vals = p.keyed->vals;
    Row key(vals.size());
    for (size_t i = 0; i < vals.size(); i++) {
        LOGOS_TRY(key[i], eval(*vals[i], RowRef{}, ctx));
    }
    const auto found = std::ranges::equal_range(k->at, hash_values(key), {}, &std::pair<uint64_t, uint64_t>::first);
    return k->rows->give_at(found, ctx, sink);
}

}
