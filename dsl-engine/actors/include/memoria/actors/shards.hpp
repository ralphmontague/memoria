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

// Shards of actors in a directory, and the threads that turn them (docs/actors-shard-design.md, 8): one
// for each CPU that the process may use, or as many as there are shards. An actor has one thread at a
// time, and never waits for another shard. All shards of a directory are in one file, and their commits
// share its flushes (docs/shared-device-design.md).

#pragma once

#include <memoria/actors/links.hpp>
#include <memoria/actors/shard.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::actors {

// The CPUs that this process may use.
std::vector<int> usable_cpus();

class Shards {
public:
    // The servers that have a copy of the directory each (docs/shard-copies-design.md). Each shard is led by one of them. Any server takes a call and passes it on to
    // that one; only look() and inside(), which have a function in them, are REFUSED where the shard is not led. A call that others got is done once, whatever is
    // lost on the way. REFUSED: nothing was done, and it may be asked again. CLOSED: nobody knows; once a later call to that shard is answered, this one has been
    // done or never will be.
    struct Others {
        std::string group;              // a name that all of them have; it stays with the directory, as `self` does
        uint64_t self{};                // from 1 on
        std::vector<uint64_t> servers;  // all of them, for a new directory
        bool joins{};                   // a new directory of a server that the others are to be told of after it is opened (set_servers()); it has as many shards as theirs
        std::shared_ptr<Links> links;
        uint64_t keep{1 << 20};         // Shard::Others::keep
        uint64_t keep_bytes{1 << 30};   // Shard::Others::keep_bytes, for each shard
        // A turn takes calls till it has so many bytes, and the others wait for the next one: it goes to each server in one entry, and a server that has much
        // to write and to send says nothing meanwhile.
        size_t turn_bytes{8 << 20};
        size_t largest{64 << 20};       // of one call: more is INVALID_ARGUMENT. What an actor sends to another one goes in any case
        std::chrono::milliseconds tick{100};        // a server that hears of no leader for 10 to 20 of them asks to be one
        // Whoever waits is told after that: CLOSED if the call may have been done, REFUSED if it never went to a leader.
        std::chrono::milliseconds unknown{10'000};
        std::chrono::milliseconds quiet{std::chrono::hours(1)};     // after that without a call this server asks a shard for a new number for its calls. Much less than Shard::Settings::callers_kept
        // A shard here that did something else than on its leader gets the leader's state. If it does that again sooner than so, the program or the machine
        // is the cause: the shard stays out, says so in Stats::useless, and asks for a state when that time is over.
        std::chrono::milliseconds state_again{std::chrono::hours(1)};
        // The servers lead about as many shards each: a shard goes to the one whose turn it is, by its number, when that one has been fit to lead for so
        // long. If it does not lead then, or not for long, the next try is after ten times that, and then twice as long each time. 0: each stays where it is.
        std::chrono::milliseconds settled{3000};
    };
    struct Settings {
        // How many shards a new directory gets; 0: `per_cpu` for each CPU. One that is there keeps its number.
        size_t shards{};
        size_t per_cpu{1};
        bool make{true};                // a directory without shards gets them; false: it is an error, since it had some
        size_t threads{};               // 0: one for each CPU, but no more than shards
        bool pin{true};                 // each to a CPU of its own
        std::vector<int> cpus;          // the CPUs to use; none: usable_cpus() of the thread that opens them
        // The first of the CPU heaps that the threads bind to, one each (memory::start_heaps(), which is the program's to call); -1: they allocate from the
        // global heap, whose counters all threads share, and many shards are no faster than a few.
        int heaps{-1};
        Shard::Settings shard{};        // of each; `index`, `shards` and `others` are given to them, and `log` is for a new directory
        std::optional<Others> others;   // the shards have logs then
        size_t memory{};                // what the actors of all of them may take together (Shard::Settings::memory, together); 0: as `shard` says
        std::function<int64_t()> clock; // none: the system's, in milliseconds
        // In each of the threads when its shards are closed and no body is left: what the maker keeps for a thread goes here. Its thread_local
        // destructors would run after those of what it uses.
        std::function<void()> leaving;
    };
    // What went out of the actors, in a shard's thread, when it is durable. After a crash the last ones come again, with the numbers that they had:
    // (shard, number) is one message. It must not wait for these shards: of what is below only the calls with `then` are for it. False: it is not
    // taken yet, and comes again after another open, until taken() says so. The first of them may come before open() has returned the shards.
    using Out = std::function<bool(uint64_t shard, const Shard::Out&)>;

    // `maker` is called in all threads.
    static Expected<std::unique_ptr<Shards>> open(const std::string& directory, const Settings& settings, Maker maker, Out out);
    ~Shards() noexcept;                 // what waits is told CLOSED; states are not written, as in a crash
    Shards(const Shards&) = delete;
    Shards& operator=(const Shards&) = delete;

    // Durable when they return, or when `then` is called, in a shard's thread. Those of one thread to one actor keep their order.
    Expected<uint64_t> make(std::string_view type);
    Expected<void> send(uint64_t actor, Bytes message);
    void make(std::string_view type, std::function<void(Expected<uint64_t>)> then);
    void send(uint64_t actor, Bytes message, std::function<void(Expected<void>)> then, bool in_any_case = false);
    // How many more messages send() takes for the actor now.
    void room(uint64_t actor, std::function<void(Expected<uint64_t>)> then);

    // All of it or nothing, durable when `then` is called: with a type the actor is made. The first one's shard writes it, and hands on what is for
    // others; `then` waits for those too, but if the shards are closed or led elsewhere meanwhile they are handed on after that.
    struct Given {
        uint64_t actor;
        Bytes message;
        std::string type{};
    };
    void give(std::vector<Given> all, std::function<void(Expected<void>)> then);
    // From a store that keeps what it gives until `then` is called, and gives it again if that never is: what came before is passed over. Numbers
    // grow, and are given here in their order. With others `then` is not called if the shard is led elsewhere; whoever gives again begins with the first one
    // that was not taken, since a later one is passed over without those before it.
    void carry(uint64_t number, Given what, std::function<void()> then);
    // The last number that a shard had from carry() when they were opened.
    uint64_t carried() const noexcept;

    // Shard::follow() in all of them; `then` when it is durable in each, or CLOSED. What a thread sends after that is taken by actors of the new
    // type, but by one that did not go over. Two of them one after another come to all shards in their order.
    void follow(std::string_view type, std::function<void(Expected<void>)> then);
    // The types of all actors, and how many each has, and the last ones that all shards were told, by their kinds; from the shards' threads. `followed`: as inside().
    struct Types {
        std::map<std::string, uint64_t, std::less<>> actors;
        std::map<std::string, std::string, std::less<>> told;       // empty where the shards do not agree
    };
    void types(std::function<void(Expected<Types>)> then, bool followed = false);

    // What `out` said no to is taken; `then`, if any, when that is durable, which waits for what went out of the shard before it to be taken too.
    void taken(uint64_t shard, uint64_t number, std::function<void(Expected<void>)> then);
    // One more for the refused messages of the actor's shard.
    void lose(uint64_t actor, std::string why, Bytes message);

    // `n` numbers in a row of a shard that nobody else gets, the first of them; which shard, the shards choose. An actor made under one of them has its
    // first message in the same write. A number that has an actor: CONFLICT.
    void reserve(uint64_t n, std::function<void(Expected<uint64_t>)> then);
    void make(std::string_view type, uint64_t actor, Bytes first, std::function<void(Expected<void>)> then);

    // What an actor's body says to that (Body::answer()), after what it took; wherever it is led.
    void ask(uint64_t actor, Bytes question, std::function<void(Expected<Bytes>)> then);
    Expected<Bytes> ask(uint64_t actor, Bytes question);
    // An actor's body, in its thread, after what it took; the call waits for it. What the same thread sent before is an entry then, and one that it
    // has taken unless very many wait.
    Expected<void> look(uint64_t actor, std::function<void(Body&)> fn);
    void look(uint64_t actor, std::function<void(Body&)> fn, std::function<void(Expected<void>)> then);
    // In a shard's thread, between its turns. Not for long: its actors wait. `followed`: when all actors there have had the types that they were told.
    void inside(uint64_t shard, std::function<void(Shard&)> fn, std::function<void(Expected<void>)> then, bool followed = false);
    // Waits till nobody has anything to do but wait for the time.
    void rest();
    // All states written, and the threads ended. What comes after is told CLOSED. With others the shards that are led here go to other servers first, for
    // which it waits a second at most.
    Expected<void> stop();

    // These servers are to have the shards, those of them that are new and those that have them now. `then` when it is so for each shard. That takes as long as
    // the new ones need for the states. A new one is opened before with Others::joins and a number that no server had, and all have to have a way to it. Then those
    // that are not in the list go; they can be closed after that. Asked again, here or on another server, it goes on from where it is. CONFLICT: another list
    // came later. REFUSED, CLOSED: no shard's leader answered for Others::unknown; after CLOSED it may go on all the same. Stats::waits says what it waits for.
    void set_servers(std::vector<uint64_t> servers, std::function<void(Expected<void>)> then);
    Expected<void> set_servers(std::vector<uint64_t> servers);

    size_t size() const noexcept;
    size_t threads() const noexcept;
    // The server that leads a shard, as far as this one knows; 0: none, or there are no others.
    uint64_t leader(uint64_t shard) const noexcept;
    // How often commits waited for a flush of the disk, once each (Shard::Settings::two_flushes; a large one twice), and how many flushes were made for them.
    struct Flushes {
        uint64_t asked{}, made{};
    };
    Flushes flushes() const noexcept;           // with those of the logs
    struct Stats {
        Shard::Stats shard;
        uint64_t failed{};              // turns that were undone, and opens that failed after one of a shard with a log
        std::string why;                // the last of them
        uint64_t opened_again{};        // after a turn that failed (docs/shard-log-design.md, 7)
        uint64_t replaced{};            // states that came from the leader (docs/shard-copies-design.md, "SC-d in detail")
        uint64_t handed{};              // how often this server told another one to lead, whether that one did or not
        std::string useless;            // Shard::useless(), now: the server is out of this shard's group till it has a new state
        std::string loss;               // Shard::loss(), the last one that there was. Not that of a write which failed here, and whose callers were told
        std::vector<uint64_t> servers, learners;    // Shard::voters(), learners()
        bool out{};                     // the shard has servers, and this one is not among them: it was removed
        std::string waits;              // where the shard is led, while it is given other servers: what for
    };
    std::vector<Stats> stats();

private:
    struct Impl;
    explicit Shards(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

}
