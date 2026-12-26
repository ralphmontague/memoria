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

// Where a state is kept (docs/datalog-state-design.md, 6): values by number, in order. All that is
// done to it between two commits is one transaction of whoever has it.

#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace memoria::circuit {

class Shelf {
public:
    virtual ~Shelf() noexcept = default;

    // The values with numbers in [from, to), in their order, while `fn` says true.
    virtual Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t number, std::span<const uint8_t> value)>& fn) = 0;
    // In place of the one with this number, if there is one.
    virtual Expected<void> put(int64_t number, std::span<const uint8_t> value) = 0;
    virtual Expected<void> drop(int64_t from, int64_t to) = 0;
    // Asked as something long goes on: an error stops it.
    virtual Expected<void> poll() { return {}; }
};

// Another shelf with four bytes more at each value, a sum of its number and its bytes: who reads a value trusts it, and damage is told as an error (CORRUPT_DATA)
// before anybody looks into it. What is not there cannot be seen here.
class SealedShelf final: public Shelf {
public:
    explicit SealedShelf(Shelf& to) noexcept: to_(to) {}

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t number, std::span<const uint8_t> value)>& fn) override;
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override;
    Expected<void> drop(int64_t from, int64_t to) override { return to_.drop(from, to); }
    Expected<void> poll() override { return to_.poll(); }

private:
    Shelf& to_;
    std::vector<uint8_t> buf_;
};

// A number is a kind, from 0 to 126, then a number of it.
constexpr int64_t shelf_at(uint64_t kind, uint64_t n = 0) noexcept { return int64_t(kind << 56 | n); }

// Bytes as values one after another, and back. How many values they are.
constexpr size_t SHELF_VALUE = 32 << 10;
constexpr uint64_t shelf_values(size_t bytes) noexcept { return (bytes + SHELF_VALUE - 1) / SHELF_VALUE; }
Expected<void> put_bytes(Shelf& shelf, uint64_t kind, uint64_t from, std::span<const uint8_t> bytes);
// One that is missing before the last is an error.
Expected<std::vector<uint8_t>> bytes_of(Shelf& shelf, uint64_t kind);

}
