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

// A database's part (docs/msqld-copies-design.md, 12): all of it on the database's thread.

#pragma once

#include "../storage/follower.hpp"
#include "../session/internal.hpp"
#include "copies_impl.hpp"

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/sql/copies.hpp>

namespace memoria::sql {

struct Copy::Impl {
    using Channel = copies_impl::Channel;
    using Event = copies_impl::Event;
    using Piece = copies_impl::Piece;

    // Gives the group what a transaction tells.
    struct Sink final: CommandSink {
        Impl& of;
        std::optional<Piece> last;      // kept until the commit
        bool given{};                   // some piece of the transaction was
        std::shared_ptr<Piece::With> with;      // goes with `last`
        explicit Sink(Impl& of): of(of) {}
        Expected<void> piece(Storage& from, std::span<const uint8_t> bytes, bool is_last) override;
        void committed() noexcept override;
        void dropped() noexcept override;
        bool committed_with(CommandSink& other) noexcept override;
        void take_back(const std::string& why) noexcept override;
        void shows(const SWMRPlace& at) noexcept override { of.to->about_to_show(at.term, at.number); }
        void shown() noexcept override { of.tell(); }
        size_t piece_bytes() const noexcept override { return of.piece_bytes; }
        SWMRPlace place;
    };

    std::shared_ptr<Channel> to;
    const uint32_t database;            // its number in the group
    Database session;
    Hooks hooks;
    size_t piece_bytes{};
    std::chrono::milliseconds point_every{}, disk_every{};

    std::optional<Follower> follower;
    std::optional<SWMRPlace> begun;     // the transaction that is being applied
    bool dirty{};                       // applied, and not seen by who reads
    std::chrono::steady_clock::time_point shown_at{};   // the last time that it was

    std::string stopped;
    std::atomic<bool> usable{};
    bool ends{};
    SWMRPlace place;                    // of a new one, or one that was opened again, when it was attached
    std::optional<std::pair<SWMRPlace, SWMRPlace>> told;    // what the group knows to be shown, and to be on the disk
    fibers::mutex mutex;
    fibers::condition_variable shows;   // something was agreed on
    fibers::condition_variable due;     // a consistency point is, before its time
    bool much{};                        // so much has come
    fibers::condition_variable adds;    // the database is to be added up
    bool to_add{};
    std::string differs;                // from the copies of most other servers, and in what

    Impl(uint32_t database, const Database& s, std::shared_ptr<Channel> to, Hooks hooks, size_t piece_bytes, std::chrono::milliseconds point_every,
         std::chrono::milliseconds disk_every):
        to(std::move(to)), database(database), session(s.session()), hooks(std::move(hooks)), piece_bytes(piece_bytes), point_every(point_every),
        disk_every(disk_every) {}

    Storage& st() const { return *DatabaseAccess::engine(session).st; }
    void run();
    // False: the events after it are old.
    Expected<bool> take(Event& e);
    Expected<bool> apply(Piece& p);
    Expected<void> follows();
    Expected<void> no_more_doubt(bool confirmed);
    Expected<void> go_back();
    Expected<void> leads(uint64_t term);
    Expected<void> show_applied();
    // What is shown and what is on the disk. `anyhow`: also when nobody is known to lead.
    void tell(bool anyhow = false);
    void points();
    Expected<void> last_point();
    void show();
    void make_copy(const std::string& path);
    void add_up();
    Expected<void> differs_in(const Event& e);
    fibers::fiber copier;
    bool copying{};
    void stop(std::string why, bool sick = false);
    void stop(std::string_view what, const Error& why);     // sick, if the store's disk is the cause

    static constexpr size_t Stack = size_t(8) << 20;                    // of a fiber that writes to the store
    static constexpr std::chrono::milliseconds LooksEvery{500};         // whether the store takes writers
    static constexpr uint64_t MostNew{uint64_t(64) << 20};              // bytes of new blocks without a consistency point
    // The database is added up for so long, and then others have its thread for four times as long.
    static constexpr std::chrono::microseconds Adds{1000};
};

// The group's part makes them, and a test that is the group itself.
struct CopyAccess {
    static std::shared_ptr<Copy> make(uint32_t database, const Database& session, std::shared_ptr<copies_impl::Channel> to, Copy::Hooks hooks, size_t piece_bytes,
                                      std::chrono::milliseconds point_every, std::chrono::milliseconds disk_every)
    {
        std::shared_ptr<Copy> c(new Copy());
        c->impl_ = std::make_unique<Copy::Impl>(database, session, std::move(to), std::move(hooks), piece_bytes, point_every, disk_every);
        return c;
    }
    static Copy::Impl& of(Copy& c) { return *c.impl_; }
};

}   // namespace memoria::sql
