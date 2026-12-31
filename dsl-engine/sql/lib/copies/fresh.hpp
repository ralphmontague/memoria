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

// Reads on a server that does not lead, as fresh as on the one that does (docs/replica-reads-design.md, 7).

#pragma once

#include "copies_impl.hpp"

#include "bounds.hpp"

#include <chrono>
#include <functional>

namespace memoria::sql::copies_impl {

class FreshReads {
public:
    using Clock = std::chrono::steady_clock;
    FreshReads();

    // Of a fiber of any thread: see Copies::fresh().
    Expected<bool> wait(Bell& bell, std::vector<uint32_t> of, Clock::time_point until, std::function<bool ()> gives_up);
    // On any thread: a note of another server's.
    void heard(uint64_t from, const std::vector<uint8_t>& note);

    struct Turn {
        uint64_t self{}, leader{};                  // 0: nobody that it knows of
        uint64_t term{}, confirmed{};
        bool leads{};
        const replication::Proof& proof;
        actors::Links* links{};
        std::map<uint32_t, Feed>& databases;        // what they show is told already
        std::function<Bounds::Shown()> may;         // of the server that leads: what its sessions may have been shown by now
        std::chrono::milliseconds patience{};       // without a leader
        bool tick{};
    };
    // The group's thread's, whenever something may have changed. The servers that got an answer: what they were told of is to be confirmed there soon.
    std::vector<uint64_t> turn(const Turn& t);
    // When the next one gives up.
    Clock::time_point soonest() const noexcept { return soonest_; }
    // Nobody waits any more, and nobody will.
    void end();

private:
    // Numbers of an earlier life of this server mean nothing: an answer to it may come late.
    struct Note {
        bool answer{};
        uint64_t life{}, question{};
        uint64_t place{};                           // of an answer
        std::map<uint32_t, uint64_t> places;        // likewise: of the databases that are led there, instead of `place`
    };
    struct Waits {
        std::vector<uint32_t> of;
        Clock::time_point until;
        std::function<bool ()> gives_up;
        fibers::promise<bool> answer;
        std::vector<uint64_t> places;                // of each of `of`
    };
    struct Question {
        uint64_t life{}, number{};
        uint64_t at{};                              // when it was here, by the proof's clock
    };
    static std::vector<uint8_t> bytes(const Note& n);
    static std::optional<Note> note(const std::vector<uint8_t>& b);
    void ask(const Turn& t);
    void hear_question(const Turn& t, uint64_t from, const Note& n);
    void hear_answer(const Note& n);
    std::vector<uint64_t> answer(const Turn& t);

    std::mutex lock_;
    std::vector<Waits> new_;
    std::vector<std::pair<uint64_t, Note>> notes_;
    bool ended_{};

    // The group's thread's
    uint64_t life_{}, number_{};                    // of the last question
    bool asked_{};                                  // and it has no answer yet
    std::vector<Waits> next_, now_, placed_;        // for the next question, for this one, for a place
    std::map<uint64_t, Question> questions_;        // the last one of each server
    std::optional<Clock::time_point> alone_;        // since when no leader is known
    Clock::time_point soonest_{Clock::time_point::max()};
};

}
