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

// A rule machine in a file (docs/datalog-state-design.md, 6): an OLTP store of its own, which any
// program can have without a DBMS.

#pragma once

#include <memoria/circuit/machine_state.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace memoria::machine {

class StoredMachine {
public:
    struct Settings {
        uint64_t cache_mb{64};
        circuit::MachineState::Settings state{};
        circuit::Machine::Reader reader{};      // of texts that rules put into the program: what the file tells of may need it already
    };

    // The machine of this file; a new one, and the file, if it is not there. A store with something else in it is refused, and so is a file that
    // another process has open. The machine has no limits and no history: set them.
    static Expected<std::unique_ptr<StoredMachine>> open(const std::string& path, const Settings& settings);
    static Expected<std::unique_ptr<StoredMachine>> open(const std::string& path) { return open(path, Settings()); }
    // One of a type: the file has what is its own, and is opened with the same type (docs/datalog-memory-design.md, 8).
    static Expected<std::unique_ptr<StoredMachine>> open(const std::string& path, const Settings& settings, std::shared_ptr<const circuit::MachineType> type);
    // A type that is kept as a machine with rules and no step: read, and the file closed.
    static Expected<std::shared_ptr<const circuit::MachineType>> type(const std::string& path, const Settings& settings);
    static Expected<std::shared_ptr<const circuit::MachineType>> type(const std::string& path) { return type(path, Settings()); }
    ~StoredMachine() noexcept;
    StoredMachine(const StoredMachine&) = delete;
    StoredMachine& operator=(const StoredMachine&) = delete;

    // The texts of its rules are read from the file when they are asked for, never by a step (docs/datalog-memory-design.md, 12): an error of the file may be
    // one of a change of rules or of a question. Is the machine not usable() after it, it is to be opened again.
    circuit::Machine& machine() noexcept;
    // Whether the file had no machine.
    bool is_new() const noexcept;
    // Why the open left the last commit and took the one before (docs/oltp-single-flush-design.md, 4); empty: it did not.
    std::string dropped_point() const;

    // What was done to the machine since the last commit, in one transaction that is on the disk when this returns. After an error the file has the last commit, the
    // machine is what it was, and the next commit has all of it. What is supposed is not kept until `keep`.
    Expected<void> commit();
    const circuit::MachineState::Stats& stats() const noexcept;

private:
    struct Impl;
    explicit StoredMachine(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
