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

// What was done to a machine, call after call, as bytes (docs/datalog-state-design.md, 2). Nothing in
// it is a number of the circuit: a row's cells are values, so that a machine which gives symbols
// other numbers, or another build, does the same again.

#pragma once

#include <memoria/circuit/packed.hpp>
#include <memoria/circuit/records.hpp>
#include <memoria/ee/ir.hpp>

#include <cstdint>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::circuit {

class Machine;

// Declarations as bytes: what a machine makes of them, not where their rows are read from.
void pack(PackWriter& w, const ee::RelDecl& d);
ee::RelDecl unpack_relation(PackReader& r);
void pack(PackWriter& w, const ee::Program& p);         // without its rules
ee::Program unpack_program(PackReader& r);
// Its components and the library's texts that it uses; nothing if there are none.
void pack_definitions(PackWriter& w, const ee::Program& p);
void unpack_definitions(PackReader& r, ee::Program& p);

inline void put_int(PackWriter& w, int64_t v) { w.number(uint64_t(v) << 1 ^ uint64_t(v >> 63)); }
inline int64_t get_int(PackReader& r)
{
    const uint64_t v = r.number();
    return int64_t(v >> 1 ^ (0 - (v & 1)));
}

class MachineLog {
public:
    void declared(const ee::Program& p);
    void rule(std::string_view packed, const std::string& file, int weight);
    void row(const ee::Program& p, flow::Symbols& symbols, const Records& records, size_t relation, std::span<const flow::Word> row, int weight);
    void step(int64_t time, uint64_t rows);
    void back(uint64_t rows);
    void take_back();
    void suppose();
    void drop();                // since the last suppose() nothing was done but declarations
    void keep();

    std::span<const uint8_t> bytes() const noexcept { return w_.out; }
    // What was done before the first supposition that there still is.
    size_t firm() const noexcept { return marks_.empty() ? w_.out.size() : marks_[0].at; }
    // The first so many are kept elsewhere.
    void taken(size_t bytes);

    // An image was made, and the record begins anew, with so many bytes that are kept already and what they did.
    void image_made(size_t bytes, std::set<uint64_t> rules) noexcept;
    // The next image is needed: a step went back over that is in this one, or somebody says so.
    bool past() const noexcept { return past_; }
    void need_image() noexcept { past_ = true; }
    uint64_t steps() const noexcept { return steps_; }
    uint64_t rows() const noexcept { return rows_; }    // that the nodes put out
    uint64_t length() const noexcept { return taken_ + w_.out.size(); }
    std::set<uint64_t>& rules() noexcept { return rules_; }             // by number: came, went, or there more or fewer times

    // Does all of it again.
    static Expected<void> replay(Machine& m, std::span<const uint8_t> bytes);

private:
    enum Entry: uint8_t { DECLARE = 1, RULE, NO_RULE, ROW, NO_ROW, STEP, BACK, TAKE_BACK, SUPPOSE, KEEP };
    struct Mark {
        size_t at;
        std::vector<std::pair<size_t, size_t>> declared;        // since then, from and to
        uint64_t steps;
    };

    PackWriter w_;
    std::vector<Mark> marks_;
    uint64_t steps_{};          // since the image, less those gone back over
    uint64_t rows_{}, taken_{};
    bool past_{};
    std::set<uint64_t> rules_;

    void slim() noexcept;

    // How many steps have to be kept for each `back` in it to find its own.
    static size_t history_for(std::span<const uint8_t> bytes);
};

}
