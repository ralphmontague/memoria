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

#include <memoria/core/error.hpp>
#include <memoria/core/stack/stack.hpp>

#include <utility>

namespace memoria::sql {

// The frames of a walk over what is whole in memory and was checked, a jsonb or a key (docs/heap-stack-design.md, 9). They need no
// limit: the check had one, with larger frames. As HeapFrames, declare it `[[indeterminate]] ImageFrames<F> in;`.
template <typename F>
class ImageFrames: public HeapFrames<F> {
public:
    ImageFrames() noexcept: HeapFrames<F>(HeapStack::NoLimit) {}

    template <typename... A>
    void enter(A&&... a)
    {
        if (!this->push(std::forward<A>(a)...)) [[unlikely]] panic("no memory for a walk over a value");
    }
};

}
