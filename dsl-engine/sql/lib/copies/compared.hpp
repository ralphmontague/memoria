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


// Whose copy of a database is not as that of the others (docs/copies-compared-design.md, 5). Each server tells the others what its copy adds up to after one
// and the same transaction, and each looks for itself whether it is one of the most.

#pragma once

#include "copies_impl.hpp"

#include <memoria/actors/links.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace memoria::sql::copies_impl {

class Compared {
public:
    using Clock = std::chrono::steady_clock;
    // So many containers are told one by one. Of a database with more only the total is.
    static constexpr size_t MostTold = 4096;

    // On any thread. False: it is no such note.
    bool heard(uint64_t from, const std::vector<uint8_t>& note);

    struct Turn {
        uint64_t self{};
        const std::set<uint64_t>& voters;
        const std::set<uint64_t>& servers;
        actors::Links* links{};
        std::map<uint32_t, Feed>& databases;
        std::function<std::string (uint32_t oid)> called;
        std::function<void (std::string)> say;
        std::chrono::milliseconds again{5000};      // notes may be lost
    };
    // The group's thread's, all that follow. A copy that differs hears of it by its channel.
    void turn(const Turn& t);
    const std::map<uint32_t, Copies::Compared>& results() const noexcept { return results_; }

private:
    struct Note {
        bool answer{};
        uint32_t oid{};
        Summed sums;
    };
    struct Mine {
        std::shared_ptr<Channel> to;
        Summed sums;
        bool looks{true};               // something came
        bool whole{};                   // it has those of all voters
        bool told{};                    // the copy was told that it differs
        size_t others{};                // about so many it was said that they do
        unsigned times{};
        Clock::time_point next{};
    };
    static std::vector<uint8_t> bytes(const Note& n);
    static std::optional<Note> note(const std::vector<uint8_t>& b);
    void look(const Turn& t, uint32_t oid, Mine& m);

    std::mutex lock_;
    std::vector<std::pair<uint64_t, Note>> came_;

    std::map<uint32_t, Mine> mine_;
    std::map<uint32_t, std::map<uint64_t, Summed>> theirs_;     // the last ones of each server
    std::map<uint32_t, Copies::Compared> results_;
};

}
