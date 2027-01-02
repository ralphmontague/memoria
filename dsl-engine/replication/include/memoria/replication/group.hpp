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

// One server's part in a group (docs/shard-copies-design.md): its core, its log
// and what it says to the others; or a group of its own (docs/shard-log-design.md, 8).
// Whoever has a state keeps in it what it has of the log. It is of the thread
// that opened it, and waits for the disk only.

#include <memoria/replication/log.hpp>
#include <memoria/replication/proof.hpp>

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace memoria::replication {

// The state of whoever uses a group, for another server that lacks entries which the log no longer has (docs/shard-copies-design.md, "SC-d in detail").
class States {
public:
    // One that changes no more, whatever becomes of the state meanwhile.
    class Copy {
    public:
        virtual ~Copy() = default;
        State state;                            // not older than the last point
        // The next bytes of it, `most` or so. None: that was all.
        virtual Expected<std::vector<uint8_t>> next(size_t most) = 0;
    };
    virtual ~States() = default;
    // Of a server that leads the group. None: it is not sure yet that its state is as the others' are, and will be asked again.
    virtual Expected<std::unique_ptr<Copy>> copy() = 0;
    // A state that has parts, of which a server may lack some only. Then a server is given one when it asks, and says what it has: has(), in bytes that only
    // the user knows, is copy_for()'s there. copy() is not called.
    virtual bool in_parts() const { return false; }
    // Whether one may be asked for now: each time before that is done. And if one that comes can't be taken (begin(), add(), end()) the group goes on,
    // and asks again when this says so. `lacks`: the leader's log has not the next entries any more that this server needs, whatever else it wants a
    // state for.
    virtual bool may_ask(bool lacks) { (void)lacks; return true; }
    virtual std::vector<uint8_t> has() { return {}; }
    // The first entry that the state being made for another server needs after it: the log keeps those from there on. None: none is being made.
    virtual std::optional<uint64_t> needs() const { return {}; }
    virtual Expected<std::unique_ptr<Copy>> copy_for(ServerID to, std::span<const uint8_t> has) { (void)to; (void)has; return copy(); }
    // One from another server is about to come. What came of another one goes.
    virtual Expected<void> begin(const State& state) = 0;
    virtual Expected<void> add(std::span<const uint8_t> bytes) = 0;     // what next() gave there, in its order
    // That was all. It takes the place of the state, in the last two points of its store, and that says Settings::taken at the next open.
    virtual Expected<void> end() = 0;
};

class Group {
public:
    struct Settings {
        ServerID id{1};
        uint64_t cache_mb{16};
        std::vector<ServerID> voters{};             // of a new group; none: this server alone
        bool joins{};                               // a new server of a group that is there: it has no members till it hears of them
        // It has no state at all, and entries are of no use to it before one: nothing that it hears is for its log till then. It says so to who leads,
        // and asks for a state if want_state() said so. A number that has a vote already was another server's, or this one's in an earlier life, of
        // which nobody knows any more what it promised: then it says nothing to anybody, had_vote().
        bool begins{};
        // All others are given up: this server alone is the group, whatever its log says of members. For the last time that it is opened: what it confirms
        // then no other one knows of.
        bool alone{};
        // To Message::to, whenever; it may be lost. What it says is true from
        // now on, and its data stay as long as somebody has them.
        std::function<void(Message)> send{};
        uint64_t message_bytes{1 << 20};            // of the entries in one message, unless one is larger
        // With others: so many of the last entries stay for them, also those that this server's state has.
        uint64_t keep{1 << 20};
        uint64_t keep_bytes{1 << 30};       // and of these no more than so many bytes, about: a state is less to send then
        States* states{};                   // none: it can neither give nor take one
        bool taken{};                       // the state came from another server, and the log may end before it
        uint64_t chance{};                  // another one at each open, for tests that are run again; 0: the system's
        // Between two calls of tick(), the same on all servers. 0: they come as they like, and no server that leads has a lease.
        std::chrono::nanoseconds tick{};
        std::shared_ptr<Proof> proof{};     // none: one of its own
    };
    struct Entry {
        uint64_t index{};
        uint8_t kind{};                     // the user's, below KIND_MEMBERS
        std::span<const uint8_t> bytes;     // till the next call
    };
    // An entry that this server gave the group.
    struct Proposed {
        uint64_t index{}, term{};
    };
    enum class Fate: uint8_t {
        OPEN,           // nobody knows yet
        THERE,          // it is confirmed
        GONE            // it never will be
    };

    // The state of a new group.
    static State first_state(const Settings& settings);

    // `state`: what the state's store has on its disk. Alone in its group the server leads when
    // this returns. For the errors and `fresh` see Log::open().
    static Expected<std::unique_ptr<Group>> open(store::BlockDevicePtr device, bool fresh, const State& state, const Settings& settings);
    ~Group() noexcept;

    // From another server, and that time went on. An error: it can't be of a sound group, or this server's disk
    // failed; then the group is to be opened again with the state's last point.
    Expected<void> hear(const Message& message);
    Expected<void> tick();

    // The state is of no use. This server takes another one, and asks for it if `ask`. The log is sound, so it keeps entries and votes as before; it
    // leads() no more till it is opened with a new state (Core::yield()).
    void want_state(bool ask) noexcept;
    // One was taken: the group is to be opened again with it. Until then it does nothing.
    bool replaced() const noexcept { return replaced_; }

    // The next entry that the state does not have; none: it has all that are known to be confirmed. peek()
    // gives the one after it as well. ahead(): the same of all that are in the log, also those that may never be confirmed.
    Expected<std::optional<Entry>> next();
    Expected<std::optional<Entry>> peek();
    Expected<std::optional<Entry>> ahead();
    // For a user that keeps by itself how far each part of its state is. A confirmed entry; none: it is one of the group's own.
    Expected<std::optional<Entry>> entry(uint64_t index);
    uint64_t term_at(uint64_t index) const noexcept { return core_->term_of(index); }       // begin() - 1 <= index < end()
    Expected<State> state_at(uint64_t index) const { return core_->state_at(index); }       // of the state with the entries up to there
    void has_all() noexcept { has_ = confirmed_; }                                          // before propose()

    // This server leads, and knows all entries that the group had before.
    bool leads() const noexcept;
    // 0: nobody that it knows of.
    ServerID leader() const noexcept { return settings_.begins ? told_by_ : wants_ && core_->leader() == core_->id() ? 0 : core_->leader(); }
    ServerID had_vote() const noexcept { return had_vote_; }        // who said so; 0: nobody
    // Else it lost entries that it may have confirmed, and has no vote until it has them again.
    bool whole() const noexcept { return core_->whole(); }
    uint64_t term() const noexcept { return core_->term(); }

    // A new entry, when this server leads and the state has all others. It is on this disk when this returns, and was sent to the others before.
    // After an error nobody knows whether it is in the log: the group
    // is of no use, and is to be opened again with the state's last point. REFUSED: this server does not lead; nothing was done.
    Expected<Proposed> propose(uint8_t kind, std::span<const uint8_t> bytes);
    // Whether this server still leads: a round of heartbeats, that a majority has answered when is_there() says so. Whatever the group had confirmed
    // when this was called is known here then. REFUSED: it does not lead.
    struct Round {
        uint64_t number{}, term{};
    };
    Expected<Round> ask_round();
    // The same without a question, as a rule: Proof::holds() with the term in which it leads(), for any thread.
    const Proof& proof() const noexcept { return *proof_; }
    Core::Said said() const noexcept { return core_->said(); }      // by the proof's clock
    bool is_there(const Round& round) const noexcept { return round.term == there_.term && round.number <= there_.number; }
    // Asked till it is known: once the log has dropped the entry it is taken for GONE.
    Fate fate(const Proposed& entry) const noexcept;
    // Core::hand_over(). Not when the last entry may need another one: propose() is a CONFLICT from now on.
    Expected<void> hand_over(ServerID to);
    ServerID hands_to() const noexcept { return core_->hands_to(); }
    // Core::tell().
    Expected<void> tell(ServerID to);
    // Of a voter that could lead and answers: how many entries it lacks. `soon`: only if one message has them all, and nobody is given a state, which
    // would begin anew.
    std::optional<uint64_t> lacks(ServerID server, bool soon);
    const Members& members() const noexcept { return core_->members(); }
    // Core::change(). One that gives or takes a vote: only if a majority of those that vote then answers now, else CONFLICT, since nobody could confirm
    // it. The leader itself is not removed: it hands over first. After an error that is no CONFLICT and no INVALID_ARGUMENT it is as after propose().
    Expected<void> change(Change what, ServerID server);
    // It has said something lately, or is this server. Of one that leads.
    bool answers(ServerID server) const noexcept;
    // This server gives it a state, and it has not got all of it yet.
    bool gives(ServerID server) const noexcept { const auto it = giving_.find(server); return it != giving_.end() && !it->second.there; }
    bool changed() const noexcept { return core_->kept().members.back().index <= confirmed_; }      // the last change is confirmed
    // The state has it, a confirmed one of this server's own, and the only one after what the state had.
    void has(const Proposed& entry) noexcept;
    // propose(), of a server alone: it is confirmed when this returns, and the state has it.
    Expected<uint64_t> add(uint8_t kind, std::span<const uint8_t> bytes);

    // With all that next() and add() gave. It belongs into the commit that has
    // what came of them.
    State state() const;
    uint64_t index() const noexcept { return has_; }             // of the last one that the state has
    uint64_t confirmed() const noexcept { return confirmed_; }   // the last one that this server knows to be
    // The state has gone back to what it was with the entry `index`: next() gives those after it once more.
    void back(uint64_t index) noexcept { has_ = index; }
    // The state's store has this one on its disk. The entries before the last
    // point but one go with the next write.
    void point(const State& state) noexcept;

    const std::string& loss() const noexcept { return log_->loss(); }
    // The last entry that the log had when it was opened, and its term.
    TermStart found() const noexcept { return found_; }
    uint64_t begin() const noexcept { return log_->begin(); }
    // The entries from this one on are Settings::keep_bytes: with others those before it go as soon as the state has them.
    uint64_t keeps_from() const noexcept { return log_->last(settings_.keep_bytes); }
    uint64_t end() const noexcept { return log_->end(); }
    bool alone() const noexcept;
    bool only_voter() const noexcept;       // nobody else could lead

private:
    Group() = default;
    Expected<void> work();
    Core& core() noexcept;                  // and it knows what time it is
    void prove() noexcept;
    Expected<const Entries::One*> at(uint64_t index);
    Expected<std::optional<Entry>> after(uint64_t& index);
    uint64_t fit(uint64_t from, uint64_t to);
    void sized(uint64_t first, const Write& write);
    void drop();
    uint64_t held() const noexcept;
    void give_state(ServerID to, uint64_t least = 0, std::optional<std::span<const uint8_t>> has = {});
    void give_pieces(ServerID to);
    void say(ServerID to, const std::string& why);
    void forget_state(ServerID to);
    void piece_answered(const Message& m);
    Expected<void> piece_came(const Message& m);
    void answer_piece(ServerID to, uint64_t copy, uint64_t had, bool all);
    void tick_states();
    Expected<void> hear_with_nothing(const Message& message);

    Settings settings_;
    std::unique_ptr<Log> log_;
    std::optional<Core> core_;
    std::shared_ptr<Proof> proof_;
    uint64_t confirmed_{}, has_{};          // has_: the state, with what it was given
    uint64_t point_{}, drop_{};             // the last point; the entry the log may begin with, 0: no new one
    uint64_t dropped_{};                    // that the core was told
    Round there_;                           // the last one
    std::shared_ptr<const Entries> read_;   // some of them, from read_from_ on
    std::shared_ptr<const Entries> ahead_;
    uint64_t read_from_{};
    std::deque<uint64_t> sizes_;            // of the entries from sizes_from_ on, all that came since the open, or the last of them
    uint64_t sizes_from_{1};

    // Who gets a state, and then the entries after it: until it has those the log keeps them.
    struct Giving {
        uint64_t number{};                  // of the copy, by chance
        std::unique_ptr<States::Copy> copy; // none: all is sent
        State state;
        std::map<uint64_t, Message> sent;   // the pieces that are not answered
        uint64_t next{1};
        uint64_t opening{};                 // of the receiver, 0: it has said nothing yet
        bool there{};                       // it has the state
        uint64_t has{};                     // it has the log up to here
        unsigned silent{};                  // ticks
    };
    std::map<ServerID, Giving> giving_;
    std::map<ServerID, uint64_t> answered_; // when each server last did so to entries or a heartbeat
    uint64_t ticks_{};
    std::string said_;                      // why a state could not be given, last
    // What comes here.
    struct Taking {
        uint64_t number{}, had{}, term{};
        unsigned silent{};                      // since this server asked, or a piece came
        uint64_t index{};
        unsigned since{};                       // the last piece
    };
    uint64_t refused_{};                        // one that could not be taken
    std::optional<uint64_t> lacks_at_;          // the tick at which the leader said that last
    bool lacks() const noexcept;
    Expected<bool> taken(const Message& message, std::span<const uint8_t> bytes);
    Taking taking_;
    uint64_t begins() const noexcept { return std::max(log_->begin(), dropped_); }
    bool wants_{}, asks_{}, replaced_{};
    ServerID told_by_{}, had_vote_{};           // Settings::begins
    uint64_t told_at_{};
    uint64_t opening_{};
    TermStart found_;
    std::mt19937_64 random_;
};

}
