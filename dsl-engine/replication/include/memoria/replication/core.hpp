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
#pragma once

// One server's part in a Raft group (docs/raft-core-design.md): elections,
// confirming, members. A function of what it is told: no clock, no threads, no
// I/O, no entries' data. Whoever runs it is called its driver.

#include <memoria/core/error.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <vector>

namespace memoria::replication {

using ServerID = uint64_t;          // 0: none

// Entries from `index` on are of `term`.
struct TermStart {
    uint64_t index{};
    uint64_t term{};
    bool operator==(const TermStart&) const = default;
};

struct Members {
    std::vector<ServerID> voters;
    std::vector<ServerID> learners;     // get the entries, have no vote

    bool votes(ServerID id) const noexcept;
    bool has(ServerID id) const noexcept;
    size_t majority() const noexcept { return voters.size() / 2 + 1; }
    bool operator==(const Members&) const = default;
};

// The members from the entry `index` on. 0: from the group's beginning.
struct MembersAt {
    uint64_t index{};
    Members members;
    bool operator==(const MembersAt&) const = default;
};

// What a state on the disk says of itself, written with each of its points: the
// last entry it has, that one's term, and the members after it.
struct State {
    uint64_t index{}, term{};
    MembersAt members;
    bool operator==(const State&) const = default;
};

// What a server remembers beside its log's entries, written in one commit with them.
struct Kept {
    uint64_t term{};
    ServerID vote{};
    bool whole{true};                   // false: entries were lost that it may have confirmed
    std::vector<TermStart> terms;       // of the log's entries
    std::vector<MembersAt> members;     // the last one counts; those before it are for a cut
    bool operator==(const Kept&) const = default;
};

using Data = std::shared_ptr<const void>;

struct Message {
    enum class Kind: uint8_t {
        PRE_VOTE, PRE_VOTE_ANSWER, VOTE, VOTE_ANSWER,
        ENTRIES,            // also a heartbeat, with no entries
        ENTRIES_ANSWER,     // also to a STATE
        STATE,              // made by the driver: state_message()
        LEAD_NOW,           // from the leader: the receiver is to ask for votes (hand_over())
        // The driver's own, for which it is a state in pieces (group.hpp). The core is not given them.
        PIECE, PIECE_ANSWER
    };

    Kind kind{};
    ServerID from{}, to{};
    uint64_t term{};                    // PRE_VOTE and a `yes` to it: the term the sender would begin

    // PRE_VOTE, VOTE: the sender's last entry; LEAD_NOW: its index. ENTRIES: the one before the first.
    // STATE: the last one in the state. ENTRIES_ANSWER, yes: the last one that is
    // surely the leader's; no: the one that did not fit, and in `last` and
    // `index_term` one after which nothing agrees. The answers to votes: the
    // last one that the sender knows to be confirmed.
    uint64_t index{};
    uint64_t index_term{};

    uint64_t count{};                   // ENTRIES: index + 1 .. index + count
    std::vector<TermStart> terms;       // of these
    std::vector<MembersAt> members;     // among these; STATE: at its last entry
    uint64_t confirmed{};
    uint64_t last{};                    // ENTRIES: the leader's last entry
    uint64_t round{};                   // ENTRIES: the leader's last round of heartbeats, returned by the answer; LEAD_NOW: the same
    uint64_t opening{};                 // ENTRIES_ANSWER: the sender's; ENTRIES: the receiver's, as it last said; LEAD_NOW: too
    bool yes{};                         // VOTE: the leader told the sender to lead; ENTRIES, PIECE: the receiver has a vote
    bool whole{};                       // VOTE_ANSWER, PRE_VOTE_ANSWER: the sender has all it ever confirmed; ENTRIES_ANSWER: and it could lead

    Data data;                          // ENTRIES, STATE: the driver's
};

// To be done in this order: cut, restart, add, remember; one commit.
struct Write {
    enum class Own: uint8_t { NONE, BEGIN, MEMBERS };

    uint64_t number{};
    uint64_t cut_from{};                // the entries from here on go; 0: none
    bool restart{};                     // the state in `data` takes the place of the store's; the log is
    uint64_t state_index{};             // empty after this entry
    uint64_t state_term{};

    uint64_t first{}, count{};          // the entries to add
    uint64_t skip{};                    // `data` has so many before them
    std::vector<TermStart> terms;       // of the entries to add
    Own own{};                          // one entry of the core's, without data. MEMBERS: kept->members.back()
    Data data;

    std::optional<Kept> kept;
    bool promise{};                     // the term, the vote or the members changed: a second point before written()
};

struct Read {
    uint64_t ticket{};
    uint64_t index{};                   // to be applied before the read
};

struct Output {
    std::vector<Write> writes;
    std::vector<Message> messages;
    std::vector<ServerID> states;       // who needs a copy of the state; then state_sent()
    uint64_t apply{};                   // entries up to here may be applied
    std::vector<Read> reads;
};

struct Params {
    uint32_t election_ticks{10};        // a server waits for a leader for 1 to 2 times so long
    uint32_t heartbeat_ticks{1};
    size_t   window{64};                // messages under way to one server
    uint64_t near{1024};                // a learner may be so many entries behind to become a voter
    // Of the server's clock (Core::clock()): a server that heard a leader helps no other one to lead for so long. The same on all servers, and no longer
    // than election_ticks take. A leader that a majority has answered leads for LEASE tenths of it, by its own clock: the clocks may run a tenth apart
    // (docs/replica-reads-design.md, 3). 0: nobody has a clock, and there are no leases.
    uint64_t patience{};
    // The end of what goes into one message of the entries from .. to - 1.
    std::function<uint64_t(uint64_t from, uint64_t to)> fit;
};

// What the driver found on the disk.
struct Opening {
    ServerID id{};
    Kept kept;
    uint64_t begin{1};                  // the log's first entry
    uint64_t begin_term{};              // the term of the entry before it
    uint64_t end{1};                    // the entry to come
    uint64_t applied{};                 // in the state; begin - 1 <= applied < end, and it is the
                                        // same entry there as in the log (State::term)
    bool lost{};                        // entries at the end are gone that may have been on the disk
    uint64_t number{};                  // another one at each opening: by chance
    uint64_t seed{};
    uint64_t now{};                     // Core::clock()
};

enum class Role: uint8_t { FOLLOWER, PRE_CANDIDATE, CANDIDATE, LEADER };
enum class Change: uint8_t { ADD_LEARNER, MAKE_VOTER, REMOVE };

class Core {
public:
    Core(Opening opening, Params params);

    // The server's own clock, which never goes back; before each of the calls that follow. It need not show the time of others.
    void clock(uint64_t now) noexcept { now_ = std::max(now_, now); }
    // An error: the message can't be of a sound group. Nothing goes on then.
    Expected<void> step(const Message& message);
    void tick();
    // Its driver can do nothing as the leader. It keeps entries and votes as before, and waits longer than others before it asks to lead: then its log
    // has something that they lack. It gives them that, and leads no more.
    void yield() noexcept;
    void written(uint64_t number);

    // The leader only; REFUSED otherwise. The index of the first of them.
    Expected<uint64_t> propose(uint64_t count, Data data);
    // Its entry's index. CONFLICT: another change is not confirmed, or the
    // leader has confirmed nothing yet, or the learner is behind, or could not lead.
    Expected<uint64_t> change(Change what, ServerID server);
    // The other server is to lead: a voter that says it can. Until then, or till hands_to() is 0 again since it did not work for election_ticks,
    // nothing is proposed or changed here: CONFLICT.
    Expected<void> hand_over(ServerID to);
    ServerID hands_to() const noexcept { return hands_to_; }
    // On the leader, of a voter that could lead: how many entries it does not have, as far as it has said. None: it could not.
    std::optional<uint64_t> lacks(ServerID server) const noexcept;
    // A ticket. When the lead is lost its reads are never given out.
    Expected<uint64_t> read();
    // On the leader: this server is to hear now what is confirmed, and not with the next heartbeat. Else it does nothing.
    void tell(ServerID to);

    // By its own clock: at this moment the server surely led, and nobody else after it. 0: it does not lead, or nothing of its term is confirmed.
    uint64_t proved() const noexcept { return reads_well() ? proved_ : 0; }
    // The last entry that a leader said is confirmed, and when it came here, by its own clock. This server may lack it yet.
    struct Said {
        uint64_t entry{}, at{};
    };
    const Said& said() const noexcept { return said_; }
    // Before this moment nobody else leads, as long as this says so: it is asked again after each call, and before the messages go. 0: it is not known.
    uint64_t leads_until() const noexcept;

    // Of the state with the entries up to `index`, begin - 1 <= index <= applied.
    Expected<State> state_at(uint64_t index) const;
    // `index`: it has the state with the entries up to there. None: it got none.
    void state_sent(ServerID to, std::optional<uint64_t> index);
    // With such a state; on the leader only.
    Expected<Message> state_message(ServerID to, uint64_t index) const;
    // The log begins with this entry now; the one before it is applied.
    void dropped(uint64_t begin);

    Output take();

    ServerID id() const noexcept { return id_; }
    Role role() const noexcept { return role_; }
    ServerID leader() const noexcept { return leader_; }
    // The leader sends its entries to somebody, maybe only to a server that has gone and has not heard of it.
    bool tells() const noexcept { return !peers_.empty(); }
    uint64_t term() const noexcept { return kept_.term; }
    uint64_t begin() const noexcept { return base_ + 1; }
    uint64_t end() const noexcept { return last_ + 1; }
    uint64_t confirmed() const noexcept { return confirmed_; }
    bool whole() const noexcept { return kept_.whole; }
    const Kept& kept() const noexcept { return kept_; }
    const Members& members() const noexcept { return kept_.members.back().members; }
    // begin() - 1 <= index < end()
    uint64_t term_of(uint64_t index) const noexcept;

private:
    enum class Mode: uint8_t { PROBE, STREAM, STATE };

    struct Peer {
        uint64_t match{};               // it has on its disk what the leader has, up to here
        uint64_t next{};
        Mode mode{};
        bool waiting{};                 // PROBE: a message is under way
        bool active{};                  // answered since the last look
        bool can{};                     // it could lead
        std::deque<uint64_t> sent;      // STREAM: the last entries of the messages under way
        uint64_t round{};
        uint64_t opening{};
        uint64_t told{};                // in this round it was told to lead, last
    };

    struct Pending {                    // a write that is not on the disk yet
        uint64_t number, last, cut_to;
    };
    struct Held {
        uint64_t after;
        Message message;
    };

    ServerID id_;
    Params params_;
    Kept kept_;
    bool changed_{};                    // kept_ is to be written
    uint64_t said_term_{};              // in the last write
    ServerID said_vote_{};
    MembersAt said_members_;

    uint64_t base_, base_term_, last_;
    uint64_t durable_;                  // entries up to here are on the disk
    uint64_t confirmed_, applied_;
    uint64_t opening_;
    uint64_t whole_at_{NEVER};

    Role role_{Role::FOLLOWER};
    bool yields_{};
    ServerID leader_{};
    uint32_t elapsed_{}, timeout_{}, beat_{};
    std::map<ServerID, bool> yes_;      // to its last question, and whether they are whole
    uint64_t vote_write_{};             // CANDIDATE: its own vote is on the disk with this one
    std::mt19937_64 random_;
    uint64_t now_{};
    Said said_;
    uint64_t heard_{};                  // when it heard a leader last, or was opened: it may have before
    uint64_t seen_{};                   // the last round of the leader of its term

    // LEADER
    std::map<ServerID, Peer> peers_;
    uint64_t own_first_{};              // the first entry of its term
    uint64_t round_{};
    std::deque<Read> reads_;            // a ticket is its round
    struct Beat {
        uint64_t round, at;
    };
    std::deque<Beat> beats_;            // that no majority has answered
    uint64_t proved_{};                 // when the last one went that was
    ServerID hands_to_{};
    uint32_t hands_for_{};              // ticks

    uint64_t issued_{}, written_{};
    std::deque<Pending> pending_;
    std::deque<Held> held_;
    Output out_;

    static constexpr uint64_t NEVER = ~uint64_t{0};
    static constexpr uint64_t LEASE = 9;

    uint64_t run_first(uint64_t index) const noexcept;
    uint64_t agree(uint64_t index, uint64_t term) const noexcept;
    bool has_all_of(const Message& m) const noexcept;

    uint64_t issue(Write write);
    void remember();
    void send(Message m);
    Message message(Message::Kind kind, ServerID to) const;

    void follow(uint64_t term, ServerID leader);
    void new_timeout();
    void ask();
    void campaign(bool told = false);
    void lead();
    bool enough(const std::set<ServerID>& ids) const noexcept;
    std::set<ServerID> all_voters() const;
    bool elected() const noexcept;
    bool may_lead() const noexcept;
    bool is_led() const noexcept;
    bool reads_well() const noexcept { return role_ == Role::LEADER && confirmed_ >= own_first_; }

    void add_terms(const std::vector<TermStart>& terms);
    void add_members(uint64_t from, uint64_t end, const std::vector<MembersAt>& changes);
    void cut(uint64_t from);
    void confirm(uint64_t index);
    void find_confirmed();
    void find_reads();
    bool answered(uint64_t round) const;

    void send_entries(ServerID to, Peer& peer, bool heartbeat);
    void needs_state(ServerID server, Peer& peer);
    bool removed(ServerID server) const noexcept;
    bool knows(ServerID server, const Peer& peer) const noexcept;       // that it was removed, or never will
    void entries_message(ServerID to, const Peer& peer, uint64_t before, uint64_t end);
    void heartbeat();
    uint64_t add_own(Write::Own own, uint64_t count, Data data);
    void set_peers();
    Expected<void> takes() const;
    void tell_to_lead();

    void on_vote(const Message& m);
    void vote_answer(const Message& to, bool yes);
    void on_vote_answer(const Message& m);
    void answer(const Message& to, bool yes, uint64_t index, uint64_t hint = 0, uint64_t hint_term = 0);
    Expected<void> on_entries(const Message& m);
    Expected<void> on_state(const Message& m);
    void on_lead_now(const Message& m);
    Expected<void> on_answer(const Message& m);
};

}
