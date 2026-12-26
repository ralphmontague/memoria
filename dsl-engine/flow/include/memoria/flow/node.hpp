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

// The dataflow's nodes on the processor (docs/flow-design.md, 3). A node is made from its
// description, a Writ document of ir/flow.logos, and sees nothing but its ports: images
// pushed in, frames filled. The processor's nodes are the reference of every executor.

#pragma once

#include <memoria/flow/batch.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace memoria::flow {

// More columns than any rule or view has; a description beyond it is damaged.
inline constexpr size_t MAX_COLUMNS = size_t{1} << 16;

// A `Select`'s operations, on words. Comparisons are of words, so they serve every type;
// i*: integers, wrapping; f*: floats. A comparison gives 1 or 0.
enum class Op: uint8_t {
    eq = 1, ne, lt, le,
    band, bor, bnot,        // of 0 and 1
    iadd, isub, imul,
    fadd, fsub, fmul, fdiv,
    itof,
};

struct SelectOp {
    Op op;
    uint32_t a;
    uint32_t b{};
};

// The descriptions, each one image. A register of a Select: a column of the input, then
// `consts`, then an operation each.
Expected<lw::WritCtr> describe_sort(size_t columns);
Expected<lw::WritCtr> describe_merge(size_t columns);
Expected<lw::WritCtr> describe_distinct(size_t columns);
Expected<lw::WritCtr> describe_extreme(size_t columns, size_t key, bool last);
Expected<lw::WritCtr> describe_join(size_t left, size_t right, size_t key, std::span<const uint32_t> out);
Expected<lw::WritCtr> describe_select(size_t columns, std::span<const Word> consts, std::span<const SelectOp> code,
                                      std::optional<uint32_t> keep, std::span<const uint32_t> out);

class Node {
public:
    virtual ~Node() noexcept = default;

    virtual size_t ports() const noexcept = 0;
    virtual size_t columns_in(size_t port) const noexcept = 0;
    virtual size_t columns_out() const noexcept = 0;

    // A batch for a port. Its bytes stay where they are, unchanged, until `reset`.
    Expected<void> push(size_t port, BatchView in);
    // No more for the port before `reset`.
    Expected<void> finish(size_t port);

    // Fills `out` from its start, to its capacity if there is that much. True: there is
    // more, ask again. All ports must be finished.
    Expected<bool> pull(Frame out);

    // Ready for new input; the memory kept.
    void reset() noexcept;

protected:
    explicit Node(size_t ports): in_(ports), done_(ports) {}
    std::span<const BatchView> input(size_t port) const noexcept { return in_[port]; }

    // `out` is empty, of columns_out() columns and room for a row at least.
    virtual Expected<bool> fill(Frame out) = 0;
    virtual void restart() noexcept = 0;

private:
    std::vector<std::vector<BatchView>> in_;
    std::vector<uint8_t> done_;
};

// INVALID_ARGUMENT, in the description's terms, when it is not one of a node.
Expected<std::unique_ptr<Node>> make_node(std::span<const uint8_t> description);

// The operators themselves, for a caller that needs no node.
// Rows in any order into a sorted batch: equal rows one, no weight 0.
Expected<Batch> sorted(std::span<const BatchView> in, size_t columns);
// Two sorted batches into one.
Expected<Batch> merged(BatchView a, BatchView b);

}
