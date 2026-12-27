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

// A machine kept on a shelf (docs/datalog-state-design.md): an image of it, and the record of what
// was done to it since. A commit costs by what was given, an open by the image and the steps since.

#pragma once

#include <memoria/circuit/machine.hpp>
#include <memoria/circuit/saved.hpp>
#include <memoria/circuit/shelf.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace memoria::circuit {

class MachineState {
public:
    // When an image is made, besides the first and one that is needed: a replay of the record would cost more than reading `part` of the
    // image. `least`: the bytes that are not worth it.
    struct Settings {
        double part{0.5};
        uint64_t least{1 << 20};
        bool derive{};                  // the image's derived rows are not used, but made anew, as another build would
    };
    MachineState() = default;
    explicit MachineState(const Settings& settings): settings_(settings) {}

    // The machine that is on the shelf, into `m`, which is as it was made; false: there is none, and `m` is the one to be kept.
    // From here on `m` tells what is done to it; limits and a history are not kept, and are set after this. An error: `m` is of no use.
    // A machine of a type goes into one of the same type, and only what is its own is on the shelf (docs/datalog-memory-design.md, 8).
    Expected<bool> open(Shelf& shelf, Machine& m) { return open(shelf, m, {}); }
    // `between` gives a shelf with the last commit whenever it is asked, but from the shelf's thread, and what it gives is good till the next one.
    // The machine then has the texts of its rules there and not in memory, and an error of the shelf may be one of a change of rules
    // or of a question (docs/datalog-memory-design.md, 12).
    using Between = std::function<Expected<Shelf*>()>;
    Expected<bool> open(Shelf& shelf, Machine& m, Between between);
    // The name of the type that the machine on the shelf is of; nothing, if it is of none or there is no machine.
    static Expected<std::optional<Name>> type_of(Shelf& shelf);
    // What was done to the machine since the last one that was committed, in the transaction that is about to be. What is supposed waits
    // until it is kept. After an error the transaction goes back, and nothing else is lost.
    Expected<void> write(Shelf& shelf, Machine& m);
    // Whether there is something to write.
    bool unsaved(const Machine& m) const noexcept;
    // How the transaction ended.
    void done(Machine& m, bool committed) noexcept;

    struct Stats {
        uint64_t image{}, record{};     // bytes on the shelf, those of the image about
        uint64_t images{};              // made since the open
        bool settled{true};             // the last of them can be used as it is; else its rows are derived again
        uint64_t steps{};               // made again at the open
        bool derived{};                 // at the open the rows were derived again
    };
    const Stats& stats() const noexcept { return stats_; }

private:
    struct Image {
        SavedTables tables{};
        uint64_t rules{};               // bytes of them
        uint64_t bytes{};               // of all but the record, about
        uint64_t record_values{};
    };
    friend class MachineType;
    struct Saving;
    struct Of;

    // False: something in the circuit waits for a step, and no image has to be made now.
    Expected<bool> image(SealedShelf& shelf, Machine& m, bool must);

    Settings settings_;
    Stats stats_;
    std::optional<Image> has_, next_;
    size_t taken_{};                    // of the machine's record, by the transaction that ends
    bool next_image_{}, next_settled_{};
    std::optional<uint64_t> put_off_{};     // after so many steps an image was
    bool anew_{};                       // nothing of what the shelf has is of use for the next image
    std::vector<uint8_t> first_;        // of the new record: what was given and waits
    std::set<uint64_t> first_rules_;
    std::vector<uint64_t> wrote_;       // the rules in the image that is written
    // What came since the last image, for the next one: pieces of texts and of edges' numbers.
    std::set<uint64_t> texts_[2], edges_;
};

}
