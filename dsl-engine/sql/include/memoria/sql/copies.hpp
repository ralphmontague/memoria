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

// The databases of a server that is one of a group with the same ones (docs/msqld-copies-design.md,
// 12). One server leads: its sessions write, and a COMMIT returns when a majority has the
// transaction. The others apply what it wrote, and their sessions read.
//
// Copies is the server's part in the group, with a thread of its own. Copy is a database's
// part, on the thread that its sessions run on.

#pragma once

#include <memoria/actors/links.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/store/device/block_device.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql {

struct CopyAccess;

class Copy {
public:
    struct Hooks {
        // The lead is lost: called once, before the next. Those who listen (listeners()) hear nothing here from now on.
        std::function<void ()> lost;
        // The lead is lost. The sessions with a transaction that writes are to end it; called again and again until none has one.
        std::function<void ()> end_writers;
        // The database can't go on, and why. Its sessions are to end.
        std::function<void (const std::string&)> stopped;
    };
    struct Status {
        bool leads{}, follows{};
        std::string stopped;            // why it applies nothing any more; empty: it does not
        bool doubt{};                   // nobody knows yet whether its last commit is confirmed; nobody is to read it
        uint64_t term{}, number{};      // the last commit's place
        uint64_t shown{};               // the number of the last commit that other sessions see
    };
    ~Copy();

    // Until stop(), in a fiber of the database's thread.
    void run();
    // From any thread. Its sessions have ended.
    void stop();
    Status status() const;              // on the database's thread
    // On any thread: it is known what is confirmed, and it has not stopped. Before that nobody is to read the database.
    bool usable() const noexcept;
    // Likewise. The session that writes, by Database::set_session()'s number; those with a LISTEN.
    std::optional<int32_t> writer() const;
    std::vector<int32_t> listeners() const;

private:
    friend struct CopyAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Copy();
};

class Copies {
public:
    struct Settings {
        uint64_t self{};
        std::map<uint64_t, std::string> servers;    // all of the group with their names, this one too
        std::string directory;                      // group.log and group.state are there
        std::shared_ptr<actors::Links> links;       // none: a group of this server
        std::chrono::milliseconds tick{100};        // a server that hears of no leader for 10 to 20 of them asks to be one
        std::chrono::milliseconds state_every{5000};    // how often the state's file is written, if something changed
        std::chrono::milliseconds point_every{10};  // what a follower's sessions see is no older than this, if it has the time
        std::chrono::milliseconds leave{2000};
        uint64_t cache_mb{16};
        size_t entry_bytes{size_t(1) << 20};        // about: an entry of what waits
        size_t piece_bytes{size_t(256) << 10};
        size_t queue_bytes{size_t(4) << 20};        // of a database, each way
        size_t open_bytes{size_t(64) << 20};        // entries that are not confirmed
        // How many entries the log keeps that no database here needs any more. A server that lacks one that is gone can't be helped yet.
        uint64_t keep{~uint64_t{0}};
        uint64_t chance{};                          // replication::Group's
        // Tests': where the log is, instead of a file.
        std::function<Expected<store::BlockDevicePtr> (const std::string& path, bool make)> device;
    };
    struct Status {
        uint64_t leader{};              // 0: nobody that it knows of
        uint64_t term{};
        uint64_t confirmed{}, last{};   // entries
        uint64_t kept{};                // the first entry in the log
        std::string trouble;            // why the group is to be opened again, or this server has no vote; empty: it is well
    };

    // One of its databases: a file of an OLTP store. All servers begin with the same files.
    static Expected<Database> open_database(std::string_view path);

    // A database, opened as ever, is to be one of a new group's: before its file is copied to the other servers.
    static Expected<void> make_member(const Database& db);

    // Reads the state's file. A directory without one and without a log begins a new group.
    static Expected<std::unique_ptr<Copies>> open(Settings settings);
    // As a process that is killed.
    ~Copies();

    // `session`: one of the database's for nobody else; on the database's thread, before start().
    Expected<std::shared_ptr<Copy>> attach(uint32_t oid, const Database& session, Copy::Hooks hooks = {});
    Expected<void> start();
    // After Copy::run() of all has returned. If it leads, another server gets the lead first, for which it waits `leave` at most.
    // An error: the state could not be written, and the next start takes longer.
    Expected<void> stop();
    // The group's thread ends without a word.
    void halt();
    Status status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Copies();
};

}   // namespace memoria::sql
