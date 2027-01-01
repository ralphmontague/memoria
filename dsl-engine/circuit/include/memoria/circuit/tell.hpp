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

#include <memoria/circuit/why.hpp>
#include <memoria/ee/ir.hpp>

#include <functional>
#include <optional>
#include <string>

namespace memoria::circuit {

// What `why` and `why_not` found, as text (docs/datalog-why-design.md, 3). Whoever asks has values and rules in words of its own.
class Telling {
public:
    static constexpr size_t MOST = 4 << 20;          // bytes; what is deeper is not told then

    const ee::Program& declared;                     // whose relations the nodes name
    std::function<std::string(std::optional<size_t> relation, size_t column, ee::Kind kind, flow::Word w)> value;      // no relation: of a value in a body
    std::function<std::string(uint64_t number)> rule;                                          // after "by "
    std::function<std::string(size_t relation)> name{};                                        // none: as declared
    std::function<bool(size_t relation)> hidden{};                                             // nodes that are not told of

    // The cells of a node; one that is open as `_`.
    std::string cells(const Reason& r, size_t from, size_t to) const;
    // A line a node, down to a depth; `depth`: how far the first line is set in. `cut`: whether there is more, deeper or past `most` bytes.
    std::string tree(const Explanation& e, size_t depth, size_t to_depth, bool* cut = nullptr, size_t most = MOST) const;

private:
    std::string name_of(size_t relation) const { return name ? name(relation) : declared.rels[relation].name; }
};

}
