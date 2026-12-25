
// Copyright 2022 Victor Smirnov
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

// An entry's values written over the old ones (docs/packed-performance.md,
// 5.25), for Multimap<K, V> and Multimap<RowId, V>.

#include <memoria/containers/multimap/multimap_tools.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/tools/span.hpp>

namespace memoria::multimap {

struct OverwriteValuesFn {
    template <typename LeafNodeSO, typename ValueView>
    void treeNode(LeafNodeSO&& node, size_t start, Span<const ValueView> values) const
    {
        auto column = node.template substream<IntList<1, 1>>();
        column.do_commit_update_fxd_max(start, values.size(), [&](size_t, size_t row) -> const ValueView& {
            return values[row];
        });
    }
};

// The values of the entry at `ii` replaced in their leaf, when they are as many
// as `values`, of a fixed size, and all in it; else false, nothing changed. The
// structure, the keys and the branches stay as they are.
template <typename Value, typename Ctr, typename KeysChunk>
Expected<bool> ctr_overwrite_values(Ctr& self, KeysChunk& ii, Span<const DTTViewType<Value>> values)
{
    if constexpr (DTTIsNDFixedSize<Value>)
    {
        const auto old = ii.values_in_leaf(static_cast<size_t>(ii.iter_leaf_position(0)));
        if (!old || old->size != values.size()) {
            return false;
        }
        if (values.size() > 0)
        {
            auto& path = ii.path();
            LOGOS_TRY_VOID(self.ctr_cow_clone_path(path, 0));
            LOGOS_TRY_VOID(self.ctr_update_block_guard(path.leaf().as_mutable()));
            self.leaf_dispatcher().dispatch(path.leaf().as_mutable(), OverwriteValuesFn{}, old->start, values);
        }
        return true;
    }
    else {
        return false;
    }
}

}
