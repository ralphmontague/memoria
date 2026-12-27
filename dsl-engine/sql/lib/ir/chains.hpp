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

#include <memoria/sql/stmt_ref.hpp>

#include <cstddef>
#include <string_view>
#include <vector>

namespace memoria::sql {

// `a AND b AND c ..`, or of ORs, of more operands than this is a balanced tree in L2: with a level for each operand every
// pass over it is that deep, and conditions of thousands of keys are written so. A shorter one leans to the left, as
// PostgreSQL's parser has it.
inline constexpr size_t LongChain = 64;

// The operands of a chain as it was written: of `a OR b OR c` the three, of `a OR (b OR c)` two. Of a long one all, since
// which of its parentheses were written is not known.
inline std::vector<ExprRef> chain_items(ExprRef e)
{
    const std::string_view op = e.op();
    auto is = [&](ExprRef x) {
        return x && x.kind() == EK::binary && x.op() == op && x.args().size() == 2 && x.args()[0] && x.args()[1];
    };
    std::vector<ExprRef> out;
    auto go = [&](auto& self, ExprRef x, bool right) -> void {
        if (!right && is(x)) {
            self(self, x.args()[0], false);
            self(self, x.args()[1], true);
        }
        else out.push_back(x);
    };
    auto all = [&](auto& self, ExprRef x) -> void {
        if (is(x)) {
            self(self, x.args()[0]);
            self(self, x.args()[1]);
        }
        else out.push_back(x);
    };
    all(all, e);
    if (out.size() > LongChain) return out;
    out.clear();
    go(go, e, false);
    return out;
}

}
