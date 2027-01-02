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

// What the group's thread and a database's say to each other, an entry of the group, and the
// state's file.

#pragma once

#include <memoria/api/store/swmr_place.hpp>
#include <memoria/core/error.hpp>
#include <memoria/fibers/future.hpp>
#include <memoria/replication/core.hpp>
#include <memoria/replication/proof.hpp>
#include <memoria/sql/copies.hpp>

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::sql::copies_impl {

// A piece of a transaction, on its way to the group or from it.
struct Piece {
    enum Flags: uint8_t { FIRST = 1, LAST = 2, GONE = 4 };   // GONE: the transaction was rolled back, and has no more
    SWMRPlace place;
    uint8_t flags{};
    std::vector<uint8_t> bytes;
    // The last piece of another database's transaction that is one with this one: both are in one entry.
    struct With;
    std::shared_ptr<With> with{};
};
struct Piece::With {
    uint32_t database{};
    Piece piece;
};

// ---- An entry

constexpr uint8_t KIND_PIECES = 1, KIND_DATABASES = 2, KIND_SERVERS = 3;

struct Head {
    uint32_t database{};
    uint64_t number{};
    uint8_t flags{};
    uint64_t from{}, size{};        // its bytes in the entry
};
struct Heads {
    uint64_t term{};
    std::vector<Head> parts;
};
std::vector<uint8_t> entry_of(uint64_t term, std::span<const std::pair<uint32_t, Piece>> pieces, Heads& heads);
Expected<Heads> heads_of(std::span<const uint8_t> entry);
// An entry of KIND_DATABASES: the term and one statement.
std::vector<uint8_t> entry_of(uint64_t term, const DatabaseStatement& s);
Expected<std::pair<uint64_t, DatabaseStatement>> statement_of(std::span<const uint8_t> entry);
// An entry of KIND_SERVERS: the term and all servers.
std::vector<uint8_t> entry_of(uint64_t term, const GroupServers& s);
Expected<std::pair<uint64_t, GroupServers>> servers_of(std::span<const uint8_t> entry);

// ---- The two threads

// What a copy adds up to after the transaction `number` (docs/copies-compared-design.md, 4).
struct Summed {
    uint64_t number{}, term{};
    int64_t at{};                   // when it was asked for
    uint64_t total{};
    std::map<uint64_t, uint64_t> all;       // by containers
};

struct Event {
    // DIFFERS: the copy is not as those of the servers in `text`, in `containers`.
    enum class Kind: uint8_t { PIECE, AGREED, LOST, REACHED, LEAD, LEADER, CONFIRMED, COPY, REMOVED, DIFFERS, STOP };
    Kind kind{};
    uint64_t number{};              // AGREED: the last transaction's; REACHED, LEAD: the term
    Piece piece;
    std::string text;               // LEADER; REMOVED: why this server is none of the group's any more
    std::vector<uint64_t> containers{};
};

// What wakes the group's thread.
struct Bell {
    std::mutex lock;
    std::condition_variable rung;
    bool on{};
    void ring()
    {
        {
            const std::lock_guard guard(lock);
            on = true;
        }
        rung.notify_one();
    }
    void wait_until(std::chrono::steady_clock::time_point when)
    {
        std::unique_lock guard(lock);
        rung.wait_until(guard, when, [&] { return on; });
        on = false;
    }
};

// Of one database. A mutex is held for a moment only, so a thread with fibers may wait for it.
struct Channel {
    size_t most{};                  // bytes each way
    std::shared_ptr<Bell> bell;     // the group's thread's
    std::shared_ptr<const replication::Proof> proof;    // of the group; none: its readers ask nobody
    // Places in the group's log (docs/replica-reads-design.md, 6), for any thread. The group's thread writes them.
    std::shared_ptr<const std::atomic<uint64_t>> confirmed;     // the last entry that is known to be; no COMMIT that returned is past it
    std::atomic<uint64_t> place{};      // the sessions see all that this entry and those before it did. It never goes back
    std::atomic<uint64_t> wanted{};     // somebody waits till the place is here: the next point is made without a delay
    std::atomic<uint64_t> fresh{};      // by the proof's clock: when that was all there was, as the leader said. 0: it never was

    std::mutex lock;
    std::deque<Event> events;
    size_t event_bytes{};
    bool full{};                    // the group's thread waits for room
    bool again{};                   // to be given everything once more that is not on the disk
    std::optional<fibers::promise<void>> sleeps;   // the database's fiber
    std::deque<Piece> pieces;
    size_t piece_bytes{};
    // The last transaction that the sessions see, and the last confirmed one that a crash leaves in its file. The first is the later one, or the same.
    std::optional<SWMRPlace> shown, on_disk;
    // While it is led here in the term `shows_in`: no session was shown a later transaction than `shows`. It is told before that, `shown` after it.
    uint64_t shows_in{}, shows{};
    std::string stopped;
    std::atomic<bool> sick{};           // it stopped, and its disk is the cause: to be opened again. The group's thread takes it back when that is no use
    std::atomic<bool> differs{};        // it stopped, and is not as the leader's: another copy may end so too
    std::optional<SWMRPlace> doubt;     // the last commit, of which nobody knows yet whether it is confirmed
    struct Copied {
        std::string path;
        SWMRPlace place;                // that the file has at least
        std::string failed;
    };
    std::optional<Copied> copied;       // the last one that was asked for
    std::string wants_copy;             // a file to be made for another server, of what is confirmed. None: nobody waits for it any more
    std::string damaged;                // a block of its file is bad, and the rest goes on; empty: none that is known
    std::string resigns;                // why this server is to give up its lead now
    std::optional<Summed> summed;       // after the last transaction that asked for it

    // The group's thread. False: not taken, everything is to be given again.
    bool give(Event e);
    void ask_copy(std::string path);        // instead of the one before. It may have to be told again: an event may be lost
    bool room();                    // for the pieces of an entry; else the bell rings when there is some

    // The database's. Waits for the next ones.
    std::deque<Event> take();
    bool nothing_new();
    void once_more();
    void told(const SWMRPlace& shown, const SWMRPlace& on_disk);
    void about_to_show(uint64_t term, uint64_t number);
    void may_show_all();            // that is confirmed: from now on it is not told what is shown
    void stop(std::string why, bool sick = false);
    void resign(std::string why);
    void tell_damaged(std::string why);
    std::string is_damaged();
    std::string copy_wanted();      // not made yet
    void told_copied(Copied c);
    void told_summed(Summed s);
    // False: there is no room for it.
    bool send(Piece& piece, bool wait);

private:
    void wake(std::unique_lock<std::mutex>& guard);
};

// ---- What the group's thread knows of a database

// The group's log as a database is told of it.
struct Confirmed {
    virtual uint64_t last() const = 0;                              // the last confirmed entry
    virtual uint64_t term_at(uint64_t index) const = 0;
    virtual uint64_t led() const = 0;                               // the term in which this server leads, 0: it does not
    // An entry's heads, and its bytes till the next call: none, if this server proposed it in the term it leads in. None at all: it is the group's own.
    struct Entry {
        Heads heads;
        std::span<const uint8_t> bytes;
        bool statement{};                                           // on databases: it has no parts
        bool servers{};                                             // all servers: likewise
    };
    virtual uint64_t done() const = 0;                              // up to which entry the statements on databases are done
    virtual Expected<std::optional<Entry>> entry(uint64_t index, bool bytes) = 0;       // `bytes`: also those of its own
protected:
    ~Confirmed() = default;
};

struct Feed {
    std::shared_ptr<Channel> to;
    uint64_t cursor{};              // the last entry that it was given
    uint64_t reached{};             // the last term it was told of
    uint64_t led{};                 // the term in which it is led here, 0: it is not
    // It is not led before this entry is confirmed. A database that was opened again may have lost commits that the group has not confirmed yet, but
    // was given: they come first, or their numbers would be there twice.
    uint64_t after{};
    SWMRPlace on_disk;
    uint64_t seen{};                // the number of the last transaction that its sessions see, on its disk or not
    std::string stopped;
    bool sick() const noexcept { return !stopped.empty() && to->sick; }
    std::string damaged;            // as the channel has it
    std::shared_ptr<Channel> heard; // the one that was told that this server was removed
    bool replace{};                 // it goes on, and another server is asked for a copy, which takes its place
    bool lost() const noexcept { return replace || (!stopped.empty() && !sick()); }
    // The confirmed transactions that are not on its disk, and where each begins, by their numbers. The last one may have no end yet.
    struct Transaction {
        uint64_t number{}, entry{};
        bool whole{};
        uint64_t end{};                 // the entry with its last piece, if it is whole
    };
    std::deque<Transaction> past;
    uint64_t some_of{};             // the entry with the end of the last transaction that its sessions see. There may be others in it that they do not

    uint64_t needs() const noexcept { return past.empty() ? cursor : past.front().entry - 1; }   // no entry up to this one
    // The first of `past` with a larger number.
    std::deque<Transaction>::const_iterator after_number(uint64_t number) const { return std::ranges::upper_bound(past, number, {}, &Transaction::number); }
    // The last entry of which its sessions see all.
    uint64_t shown() const
    {
        const auto next = after_number(seen);
        return next == past.end() || !next->whole ? cursor : next->end - 1;
    }
    // No session of this server was shown anything after this entry, if the server leads: `confirmed`, the last confirmed one, if it is not known better.
    uint64_t may_show(uint64_t confirmed) const;
    void has(const SWMRPlace& shown, const SWMRPlace& on_disk);
    std::string look();                                 // what the database has said since the last time. Not empty: why this server is to give up its lead
    Expected<void> give(uint32_t oid, Confirmed& log, uint64_t most);   // the confirmed entries that it was not given, up to `most`
    void lose();

private:
    // False: there is no room for it now.
    bool give_entry(uint32_t oid, uint64_t index, const Confirmed::Entry& entry);
};

// What waits for the group, about `most` bytes, the database `next` first. What is of another term than `term` is of nobody.
std::vector<std::pair<uint32_t, Piece>> waiting(std::map<uint32_t, Feed>& databases, uint32_t& next, uint64_t term, size_t most);

// ---- The state's file

// Addresses that Copies::move() changed on this server, from and to. One counts as long as the list that the group has confirmed has the address `from`.
struct Moves {
    struct One { GroupServers::One from, to; };
    std::map<uint64_t, One> all;
    // The list as it is to be. Those that are over go.
    GroupServers of(GroupServers list);
};

struct Kept {
    struct Database {
        SWMRPlace on_disk;
        std::string stopped;
        std::string name;
        std::optional<uint64_t> file{};     // of a state for another server: the size of its file, which is there too
        bool same{};                        // of such a state: the other server has the last commit, and it is confirmed
    };
    uint64_t server{};
    bool taken{};                           // the state came from another server, and this server's log may end before it
    bool removed{};                         // this server is none of the group's any more
    bool begins{};                          // it came to the group with nothing, and has no state yet
    replication::State state;
    uint64_t done{};                    // up to which entry the statements on databases are, `databases` is what they left
    std::map<uint32_t, Database> databases;
    uint32_t last_oid{};                    // the highest that a database ever had
    // By the entry `servers_at`, which may be a later one than that of the state: older ones are passed over. 0: the group began with them, and has confirmed
    // none. None at all: the file is of a server that did not know of a list yet.
    GroupServers servers;
    uint64_t servers_at{};
    Moves moves;                            // this server's own word
};
std::string to_text(const Kept& kept);
Expected<Kept> kept_of(std::string_view text);
// None: there is no such file.
Expected<std::optional<Kept>> read_kept(const std::string& path);
Expected<void> write_kept(const std::string& path, const Kept& kept);
// The names in a directory are on the disk.
Expected<void> write_text(const std::string& path, const std::string& text);        // aside, flushed, renamed
Expected<void> sync_directory(const std::string& path);

}
