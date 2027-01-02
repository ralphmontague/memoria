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

// A state of single databases for another server (docs/msqld-copies-design.md, 16): what goes to it and what comes from it. All of it is the group's thread's.

#pragma once

#include "copies_impl.hpp"

#include <memoria/replication/group.hpp>

#include <chrono>
#include <set>

namespace memoria::sql::copies_impl {

// Of the group's thread. The first two: of a server that was elected.
struct StateOf {
    virtual Expected<std::optional<Kept>> state_now() = 0;                      // none: not at this moment
    virtual Expected<std::optional<Kept>> state_after(uint64_t index) = 0;      // likewise, with the entries up to there; none also if the log begins later
    virtual Kept what_is_here() = 0;
    virtual std::map<uint32_t, Feed>& feeds() = 0;
    virtual const std::string& directory() const = 0;
    virtual std::chrono::milliseconds patience() const = 0;                     // a server that has asked for a state asks again sooner
    virtual bool may_ask(bool lacks) = 0;
    virtual Expected<void> has_room(const Kept& state) = 0;                     // for the files of one that begins to come
    virtual void took(const Kept& state, const Expected<void>& r) = 0;          // all of it is here, or can't be taken
protected:
    ~StateOf() = default;
};

class States final: public replication::States {
public:
    explicit States(StateOf& of): of_(of) {}
    ~States() override;

    bool in_parts() const override { return true; }
    bool may_ask(bool lacks) override { return of_.may_ask(lacks); }
    std::vector<uint8_t> has() override;
    std::optional<uint64_t> needs() const override;
    void tidy();                                // now and then: no files stay that nobody waits for
    Expected<std::unique_ptr<Copy>> copy() override { return std::unique_ptr<Copy>(); }
    Expected<std::unique_ptr<Copy>> copy_for(uint64_t to, std::span<const uint8_t> has) override;
    Expected<void> begin(const replication::State& state) override;
    Expected<void> add(std::span<const uint8_t> bytes) override { return noted(take(bytes)); }
    Expected<void> end() override;

    Kept came;                                  // after end()

private:
    struct Out {
        uint64_t to{};
        Kept state;
        std::set<uint32_t> waits;               // databases whose copies are being made
        std::chrono::steady_clock::time_point asked;       // the last time
    };
    struct Sends;
    bool waited_for() const;                    // the server that asked for out_ does so still
    void drop_out();
    Expected<void> noted(Expected<void> r);     // what can't be taken goes
    Expected<void> take(std::span<const uint8_t> bytes);
    Expected<void> ends();
    std::string out_path(uint32_t oid) const;
    std::string in_path(uint32_t oid) const;
    Expected<void> next_file();
    void close_file();

    StateOf& of_;
    std::optional<Out> out_;
    uint64_t copies_{};                         // each has files of its own: one that comes late is of an older state
    bool clean_{};                              // there is no "outgoing". What an earlier process left goes at first

    // What comes: the size of the list, the list, the files in the order of their databases
    std::string text_;
    std::optional<size_t> text_size_;
    bool listed_{};
    std::map<uint32_t, Kept::Database>::iterator file_;
    int fd_{-1};
    uint64_t left_{};
    replication::State state_;
};

// The state's files are here as a whole, and what is to be done with them is not done.
std::string incoming(const std::string& directory);

}
