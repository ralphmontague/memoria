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
        bool sick{};                    // it stopped, its disk is the cause, and the log still has what it lacks: see Copies::Settings::heals
        std::string damaged;            // a block of its file is bad on the disk. Another server gives a copy, if this one need not lead; till then it goes on
    };
    ~Copy();

    // Until stop(), in a fiber of the database's thread.
    void run();
    // From any thread. Its sessions have ended.
    void stop();
    Status status() const;              // on the database's thread
    // On any thread: it is known what is confirmed, and it has not stopped. Before that nobody is to read the database.
    bool usable() const noexcept;
    // A transaction after which each server of the group adds up its copy, and they compare (docs/copies-compared-design.md): its number. On the server that
    // leads, on the database's thread, and returns as a COMMIT. `now`: as a timestamptz has it.
    Expected<uint64_t> compare(int64_t now);
    Expected<int64_t> compared_at() const;      // when the last one was, likewise; 0: there was none
    // Likewise. Places in the group's log, of which one that a COMMIT returned with is not past `confirmed` (docs/replica-reads-design.md, 6).
    LogPlace place() const;
    // Likewise. The session that writes, by Database::set_session()'s number; those with a LISTEN.
    std::optional<int32_t> writer() const;
    std::vector<int32_t> listeners() const;

private:
    friend struct CopyAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Copy();
};

// CREATE, DROP and ALTER DATABASE .. RENAME in a group (docs/msqld-copies-design.md, 16): the group confirms it, and then each server does it.
struct DatabaseStatement {
    enum class What: uint8_t { MAKE = 1, DROP, RENAME };
    What what{};
    uint32_t oid{};
    std::string name;                               // MAKE, RENAME: the new one
    std::string locale, mark;                       // MAKE; the mark is no other statement's
    uint32_t from{};                                // MAKE: its template, 0: none
    uint64_t from_number{};                         // the last transaction of the template that it has
    friend bool operator==(const DatabaseStatement&, const DatabaseStatement&) = default;
};

// The servers of a group as all of them have them: an entry of its log has them all (docs/group-servers-design.md, 3). Each has a number, which the group
// gives once.
struct GroupServers {
    struct One {
        std::string host;
        uint16_t port{};
        std::string name{};                         // its certificate's; none: the host
        bool goes{};                                // it is to leave the group
        friend bool operator==(const One&, const One&) = default;
    };
    std::map<uint64_t, One> all;
    uint64_t highest{};                             // number that the group ever gave
    bool removed(uint64_t server) const { return server && server <= highest && !all.contains(server); }
    // Those that are to be connected. One that goes, and whose address or name another one has by now, is not.
    GroupServers connected() const;
    friend bool operator==(const GroupServers&, const GroupServers&) = default;
};
// What is to be of them: one comes, one goes, or both. Or `moves` is at `comes` from now on, and stays the server that it is.
struct ServersChange {
    std::optional<GroupServers::One> comes{};
    uint64_t goes{}, moves{};
};

class Copies {
public:
    struct Settings {
        uint64_t self{};
        // All of a new group, this one too. When the group has confirmed a list, that one counts, and these may be none (At::servers).
        std::map<uint64_t, GroupServers::One> servers;
        // Gets the group's list: in start(), and then on the group's thread, which is not to wait, each time that it changes. None: whoever runs this can't
        // follow it. Then the list is what `servers` says at each start, and does not change.
        std::function<void (const GroupServers&)> follows;
        // A server that comes to a group which is there, in a directory without a group's state and without databases: it gets all from the server that
        // leads. `servers` are those that it may ask, and itself. Needs `follows`. A directory that has a state knows better.
        bool joins{};
        // The group is given up, and this server takes all that its own log has into the databases: no other one is asked or told. After that the directory
        // is no server's of the group any more.
        bool alone{};
        std::string directory;                      // group.log and group.state are there
        std::shared_ptr<actors::Links> links;       // none: a group of this server
        std::chrono::milliseconds tick{100};        // a server that hears of no leader for 10 to 20 of them asks to be one
        std::chrono::milliseconds state_every{5000};    // how often the state's file is written, if something changed
        std::chrono::milliseconds point_every{10};  // what a follower's sessions see is no older than this, if it has the time
        std::chrono::milliseconds disk_every{1000}; // how often what was committed is made durable in a database's file. Till then it is in the log
        std::chrono::milliseconds leave{2000};
        uint64_t cache_mb{16};
        size_t entry_bytes{size_t(1) << 20};        // about: an entry of what waits
        size_t piece_bytes{size_t(256) << 10};
        size_t queue_bytes{size_t(4) << 20};        // of a database, each way
        size_t open_bytes{size_t(64) << 20};        // entries that are not confirmed
        // What the log keeps that no database here needs any more: about so many bytes, and no more than so many entries. A server that lacks one
        // that is gone gets a state. Entries of small commits are a hundred bytes: a limit of them would come long before that of the bytes.
        uint64_t keep{~uint64_t{0}};
        uint64_t keep_bytes{uint64_t(1) << 30};
        // A database that stopped here is asked of the server that leads. Else it stays as it is, to be looked at.
        bool asks{true};
        // Whoever runs this opens a database again that is Copy::Status::sick, by opened_again(), or says that it can't be, by give_up(). Nobody is asked
        // for one meanwhile, and the log keeps what it lacks, up to keep_bytes. Else a sick one is as any other that stopped.
        bool heals{};
        // A database whose copy came is asked for again after these pauses, each twice the one before; after `copies_calm` without one they begin anew.
        // One that differs from the others' again within that time is not asked for before it is over: then no disk is the cause.
        std::chrono::milliseconds copies_first{std::chrono::seconds(10)}, copies_most{std::chrono::minutes(10)}, copies_calm{std::chrono::hours(1)};
        // On the group's thread, if there is no room for the copy of one that give_up() said is useless: removes its file.
        std::function<void (uint32_t oid)> makes_room;
        // Tests': whether the disk takes files of so many bytes. None: it is asked.
        std::function<Expected<void> (uint64_t bytes)> can_take;
        uint64_t chance{};                          // replication::Group's
        // Tests': where the log is, instead of a file.
        std::function<Expected<store::BlockDevicePtr> (const std::string& path, bool make)> device;
    };
    // The last comparison of a database, as far as this server knows.
    struct Compared {
        uint64_t number{};              // the transaction after which the copies were added up
        int64_t at{};                   // when that was asked for
        std::vector<uint64_t> same, others;     // the servers with a vote whose copies are as the one here, this one too, and those whose are not
        bool enough{};                  // more than half have one
        bool differs{};                 // and it is not the one here, which is to be replaced
    };
    struct Status {
        uint64_t leader{};              // 0: nobody that it knows of
        uint64_t term{};
        uint64_t confirmed{}, last{};   // entries
        uint64_t kept{};                // the first entry in the log
        std::string trouble;            // why the group is to be opened again, or this server has no vote; empty: it is well
        // The databases that it is to get from another server.
        struct Waits {
            unsigned copies{};                                  // that were tried, since there was none for `copies_calm`
            std::chrono::steady_clock::time_point next{};       // when the next one may be asked for
            std::string why;                                    // it is not asked for now: the disk, or the room
        };
        std::map<uint32_t, Waits> waits;
        bool removed{};                 // from its group: `trouble` says by whose word, its databases have stopped, and it does not start again
        bool settled{};                 // it leads, and all statements on databases that were ever confirmed are done here
        bool begins{};                  // it came with nothing (Settings::joins), and has no databases yet. `trouble`: why it gets none
        std::vector<uint64_t> votes;    // the servers that have one, as far as this one knows
        std::string waits_for;          // it leads, and servers come or go: what the next step of that waits for
        uint64_t waits_at{};            // the server whose step that is
        std::map<uint32_t, Compared> compared;      // since the server began, by the databases' numbers
        uint64_t found{}, found_term{}; // the last entry that the log had when this server opened it, and that one's term
    };

    // One of its databases: a file of an OLTP store. All servers begin with the same files.
    static Expected<Database> open_database(std::string_view path);

    // A database, opened as ever, is to be one of a new group's: before its file is copied to the other servers.
    static Expected<void> make_member(const Database& db);

    // Reads the state's file. A directory without one and without a log begins a new group.
    static Expected<std::unique_ptr<Copies>> open(Settings settings);
    // As a process that is killed.
    ~Copies();

    // The databases that the state's file knows of, and their names, none for a new group: which one start() finds without an attach() is one that
    // stopped.
    std::optional<std::map<uint32_t, std::string>> databases() const;
    // `session`: one of the database's for nobody else; on the database's thread, before start().
    Expected<std::shared_ptr<Copy>> attach(uint32_t oid, const Database& session, Copy::Hooks hooks = {}, const std::string& name = {});

    // Returns when the databases `of` show all that was confirmed when this was called, whatever server leads (docs/replica-reads-design.md, 7). In a fiber
    // of any thread. False: it is `until`, or `gives_up`, which the group's thread asks with each tick, wants no more of it. 57P03: nobody has led for
    // 20 ticks.
    Expected<bool> fresh(std::vector<uint32_t> of, std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max(),
                         std::function<bool ()> gives_up = {});

    // ---- Statements on databases. In a fiber, any thread's.
    // Of the server that leads: returns when this server has done it. 25006: it does not lead, and nobody is told of it; 40003: nobody knows whether it
    // will be done.
    Expected<void> confirm(const DatabaseStatement& statement);
    // The next one that is confirmed, for one fiber, which does it and says so. None: end_statements() was called. The databases of a server that
    // follows get nothing that comes after it before that.
    // Or a state came from another server, since a database stopped here or the log of the others does not have any more what this one lacks. The
    // databases of `stays` go on. All others are to be closed, then put_incoming(), then those of `serves` are opened with their names and given to
    // done(). It is no error if that is not done: the next start does it.
    struct Given {
        uint64_t entry{};
        DatabaseStatement statement;
        bool state{};
        std::set<uint32_t> stays;
        std::map<uint32_t, std::string> serves;
    };
    std::optional<Given> next();
    // Returns when it is in the state's file. `made`: a new database's part, or that of one that was opened again, by attach_new(), and it is to run()
    // after this. `failed`: this server can't do it, and why; its database stops here.
    // A state came, so what a statement waits for may not come any more: it is to end with an error, and next() is the state. On any thread.
    bool takes_state() const noexcept;
    using Made = std::vector<std::pair<uint32_t, std::shared_ptr<Copy>>>;
    // True: the state's file has it, and a crash does not bring it again.
    bool done(const Given& what, Made made, const std::string& failed = {});
    // The files that came from another server take their places, those of databases that are gone go: before open(), and for a Given with a state. Does
    // nothing if none came. `path`: a database's file by its OID and its name.
    // What a directory says before open(), and after put_incoming().
    struct At {
        bool there{};                               // it has a state's file; else the rest is of a new group, or of a server that joins one
        uint64_t server{};
        bool begins{}, removed{};                   // Status
        std::vector<std::string> names;             // of its databases
        // The list that open() begins with: the one that the group has confirmed. Before there is one, each server's command line counts, `said`, and without
        // that the one that it had last. May have none.
        GroupServers servers;
        uint64_t index{};                           // the last entry that its state has. All up to there was confirmed
    };
    // Of a server that is stopped: these servers are at other addresses now, each with the number that it had. The ones that are new to it. Who leads gives the
    // group the list with them (docs/group-servers-design.md, 17).
    static Expected<std::vector<uint64_t>> move(const std::string& directory, const std::map<uint64_t, GroupServers::One>& to);
    static Expected<At> at(const std::string& directory, const std::map<uint64_t, GroupServers::One>& said, bool joins = false);
    static Expected<void> put_incoming(const std::string& directory, const std::function<std::string (uint32_t oid, const std::string& name)>& path);
    Expected<std::shared_ptr<Copy>> attach_new(uint32_t oid, const Database& session, Copy::Hooks hooks = {});
    // A database whose file was closed and opened again, by nobody's word (docs/self-healing-design.md, 4): attach_again(), then opened_again(), which
    // returns when the group gives it what it lacks, then run(). Not while a Given is done. An error: it is of no use, and another server gives it.
    Expected<std::shared_ptr<Copy>> attach_again(uint32_t oid, const Database& session, Copy::Hooks hooks = {});
    Expected<void> opened_again(uint32_t oid, const std::shared_ptr<Copy>& part);
    // It can't be opened again, or is sick again and again. `useless`: its file is damaged, and may go if the copy needs its room.
    void give_up(uint32_t oid, const std::string& why, bool useless = false);
    // ---- Servers that come and go (docs/group-servers-design.md)
    // The list that counts here. On any thread.
    GroupServers servers() const;
    // Of the server that leads, in a fiber of any thread: returns when the group has the new list, with the number of the one that comes. 25006 and 40003
    // as of confirm(); 55000: others still come or go, or too few would be left that answer; 42710: another server has the address or the name;
    // 42704: there is no such server. Whoever leads carries the list out, one server at a time (docs/group-servers-design.md, 15). One that comes can be
    // taken back before that is over: then the one that was to go for it stays, if it has its vote still.
    Expected<uint64_t> change_servers(const ServersChange& change);
    // The server `by` says that this one was removed: it has a list without it. On any thread.
    void was_removed(uint64_t by);
    // Before the databases' parts are stopped.
    void end_statements();
    Expected<void> start();
    // After Copy::run() of all has returned. If it leads, another server gets the lead first, for which it waits `leave` at most.
    // An error: the state could not be written, and the next start takes longer.
    Expected<void> stop();
    // The group's thread ends without a word.
    void halt();
    Status status() const;
    // The highest OID that a database of the group ever had. A new one gets a higher one: a server that was away, and has the file of a database that
    // was dropped, would take it for the new one's.
    uint32_t last_oid() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Copies();
};

}   // namespace memoria::sql
