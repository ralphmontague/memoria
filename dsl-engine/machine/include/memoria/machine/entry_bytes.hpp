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

// The bytes of the entry that a cursor over a Multimap<Key, UTinyInt> is at.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace memoria::machine {

// In the leaf, or gathered into `buf` when they go on past it. Good until the cursor moves.
template <typename Cursor>
std::span<const uint8_t> entry_bytes(const Cursor& cur, std::vector<uint8_t>& buf)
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

}
