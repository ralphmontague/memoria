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

// One actor (docs/reeve-actors-design.md, 2, 3, 5): the machine that is its state, its rows on
// the bench, the ledger of its actions. Times are timestamptz's, microseconds.

#include "actor_host.hpp"
#include "actor_kind.hpp"

#include "../storage/keeper.hpp"

#include <memoria/actors/body.hpp>
#include <memoria/circuit/machine_state.hpp>
#include <memoria/core/tools/block_hash.hpp>

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace memoria::sql::reeve {

// A bench of a kind, for the actors of one thread.
struct ActorBench {
    std::shared_ptr<const ActorKind> kind;
    std::unique_ptr<Bench> bench;
    Bench::Within within;             // who runs it
    // How long a step may take; one that is made again ten times as long, so that what has ended once ends again. 0: as long as it wants.
    std::chrono::milliseconds step_limit{};

    // An actor's number there. One that has gone and left nothing gives its number back.
    int64_t enter();
    void leave(int64_t number) { free_.push_back(number); }
    static constexpr int SlotBits = 20;

private:
    int64_t last_{};
    std::vector<int64_t> free_;
};
Expected<std::shared_ptr<ActorBench>> make_bench(Session& s, std::shared_ptr<const ActorKind> kind);

class ActorBody final: public actors::Body, public StepHost, private ChangeListener {
public:
    ActorBody(std::shared_ptr<ActorBench> on, std::string self);
    ~ActorBody() override;

    Expected<bool> open(circuit::Shelf& shelf) override;
    // One that nobody keeps: instead of `open`.
    Expected<void> begin() { return load(); }
    // Instead of `open`, of one whose actor had another version till now (docs/reeve-actors-design.md, 9). After an error the body is of no use, and
    // `before`, an ActorBody, is as it was. Never false.
    Expected<bool> follow(actors::Body& before, const actors::Entry& entry, std::vector<actors::Message>& out) override;
    // The same of rows that a test gives, by the names of the former states that `on upgrade` has: arrays of documents.
    using Former = std::map<std::string, Val, std::less<>>;
    Expected<void> upgraded(Former had, int64_t now, std::vector<actors::Message>& out) { return go_on(nullptr, std::move(had), now, false, out); }
    Expected<void> take(const actors::Entry& entry, std::vector<actors::Message>& out) override;
    // Instead of one whose timers' step fails: they go, and nobody hears of them.
    Expected<void> skip(const actors::Entry& entry, std::vector<actors::Message>& out);
    // After an error of `take` it is as it was before the entry, unless this says no.
    bool usable() const noexcept { return usable_ && machine_.usable(); }
    std::optional<int64_t> wake() const override;
    size_t bytes() const override;
    bool asks() const override;       // a try is under way
    Expected<void> write(circuit::Shelf& shelf) override { return state_.write(shelf, machine_); }
    void done(bool committed) noexcept override { state_.done(machine_, committed); }

    // Between entries.
    // `kind`: "shop.clerk", of which it has to be; empty: of any.
    Expected<Val> ask(const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args, int64_t now);
    Expected<void> rows(size_t relation, const std::function<Expected<void>(std::span<const Value>)>& fn) const;
    // Why a fact is so, or is not (docs/deem-reeve-design.md, 5): text, a line for each reason.
    Expected<std::string> why(const std::string& fact);
    // What these facts would come to if they were told now: JSON. All is as it was then.
    Expected<std::string> would(const std::string& facts, int64_t now);
    // S4: what the bench has and the machine has not, or the reverse; empty if they agree.
    Expected<std::string> differs();
    const ActorKind& kind() const noexcept { return *kind_; }
    const std::string& self_id() const noexcept { return self_; }
    const circuit::Machine& machine() const noexcept { return machine_; }
    bool replied() const noexcept { return replied_; }        // the last entry's

    static constexpr size_t MostSteps = 1000;
    static constexpr uint64_t MostRows = 10'000'000;            // that the rules of an entry's steps put out
    static constexpr size_t MostBytes = size_t{1} << 30;        // that the machine grows by in an entry

private:
    using Word = flow::Word;
    using Words = std::vector<Word>;
    struct Key {
        Hash128 h;
        bool operator==(const Key&) const = default;
        auto operator<=>(const Key& o) const noexcept { return std::pair(h.hi, h.lo) <=> std::pair(o.h.hi, o.h.lo); }
    };
    struct KeyHash { size_t operator()(const Key& k) const noexcept { return size_t(k.h.lo); } };
    using Set = std::unordered_map<Key, int64_t, KeyHash>;      // a row's RID on the bench
    using Due = std::tuple<int64_t, size_t, Key>;               // of a timer's row: its time, its relation

    struct Ordered {
        size_t action{};
        std::string former;           // the name of one that this version has not: its try runs, and is the last
        uint64_t tries{};
        bool runs{};
        int64_t at{};                 // of the next try
        int64_t until{};              // 0: no end
        std::string why;              // of the last error
        std::vector<Val> args;
    };
    struct Event {                    // to be taken
        size_t at{};                  // the event's place in the machine
        int handler{-1};
        std::string name;             // for messages
        std::vector<Val> args;
        Words words;
    };
    struct Told {                     // by the storage
        size_t relation{};
        std::optional<Key> was, is;
        Words was_words, is_words;
        int64_t from{}, to{};
        bool plain{true};             // no numeric with zeros behind
    };
    struct Did {                      // to a set: to be undone, and to be given to the machine
        size_t relation{};
        Key key;
        bool put{};
        int64_t rid{};
        size_t told{};                // the number of the event that it comes from
        Words words;
    };

    std::shared_ptr<ActorBench> on_;
    std::shared_ptr<const ActorKind> kind_;
    const std::string self_;
    const int64_t number_;            // on the bench
    circuit::Machine machine_;
    circuit::MachineState state_;
    std::vector<Set> sets_;           // by relations
    std::set<Due> due_;
    std::map<uint64_t, Ordered> ledger_;
    int64_t numbers_{}, actions_{};   // the last ones given
    bool usable_{true};
    bool skips_{};
    bool opened_{};                   // the entry says that the shard was opened

    // An entry's.
    int64_t now_{};
    uint64_t call_{};
    bool replied_{};
    std::vector<actors::Message>* out_{};
    Ctx* ctx_{};                      // the bench's, while it runs, and its storage
    Storage* st_{};
    std::chrono::milliseconds limited_{};     // it has a deadline of a step's
    bool stops_{};                    // the step that the machine makes is to end
    uint64_t rows_{};                 // the rules' rows
    size_t took_{};                   // the machine's bytes where the entry began
    std::vector<std::shared_ptr<Table>> tables_;    // likewise, by relations
    std::vector<Told> told_;
    size_t settled_{};
    bool ours_{};                     // the body itself writes the bench's tables
    std::optional<Error> bad_;        // of a row that could not be told
    std::vector<Did> did_;
    size_t given_{};                  // of did_, to the machine
    struct Late {                     // a timer that a handler set for a time that is here
        size_t relation{};
        Key key;
        std::vector<Val> row;
    };
    std::vector<Late> late_;
    std::map<uint64_t, std::optional<Ordered>> ledger_was_;
    std::vector<std::pair<uint64_t, std::optional<Ordered>>> ledger_did_;   // each change, what was before it
    struct Mark {
        size_t ledger{}, out{};
        int64_t numbers{}, actions{};
        bool replied{};
    };
    std::vector<Mark> marks_;
    int64_t numbers_was_{}, actions_was_{};

    Key key_of(size_t relation, std::span<const Word> row) const;
    Expected<std::vector<Val>> values_of(const std::vector<ActorKind::Column>& cols, std::span<const Param> as, std::span<const Word> row) const;
    Expected<Row> row_of(size_t relation, std::span<const Word> row, TextPool& pool) const;    // of the bench's table
    Expected<Words> words_of(const std::vector<ActorKind::Column>& cols, std::span<const Val> vs);

    Expected<void> load();
    Expected<void> go_on(const ActorBody* before, Former had, int64_t now, bool again, std::vector<actors::Message>& out);
    Expected<void> take_over(const ActorBody& before, Former& had);
    Expected<void> begin_rules();     // the machine's first step, with rows that are no news
    Expected<void> give_late();
    Expected<void> rest(Run& run, std::vector<Event> given);     // steps, till there is nothing more to do now
    Expected<void> on_bench(int64_t now, const std::function<Expected<void>(Ctx&)>& fn);
    Expected<void> attempt(int64_t now, std::vector<actors::Message>& out, const std::function<Expected<void>(Ctx&)>& fn);
    Expected<std::vector<Event>> suppose(const std::vector<ee::Rule>& facts);
    std::string in_text(const std::string& place) const;      // for why(): a rule of a text
    Expected<std::string> came_to(const std::vector<actors::Message>& out) const;
    void limit(bool again);           // what runs there from here on is a step of a program
    Expected<void> poll(size_t rows); // the machine's
    Expected<void> entry(Ctx& ctx, const std::optional<ToBody>& m);
    Expected<void> of_kind(const std::string& kind) const;
    Expected<void> event_of(Run& run, const EventMessage& m, std::vector<Event>& to);
    Expected<void> ended(const EndedMessage& m, std::vector<Event>& to);
    Expected<void> tend(std::vector<Event>& to);
    Expected<void> outcome(uint64_t id, bool sure, std::vector<Event>& to);
    Expected<void> lose(uint64_t id, std::string why);           // a former action, of which no rule and no handler hears
    Expected<void> begin_try(uint64_t id, Ordered& o);
    Expected<void> take_due(std::vector<Event>& to);
    Expected<void> give();
    Expected<void> step();
    Expected<void> refusals();        // of texts and budgets, in the machine's last step
    Expected<void> ordered();
    Expected<void> put(size_t relation, std::span<const Word> row, bool there);
    void add(size_t relation, const Key& key, int64_t rid, Words words, size_t told);
    void erase(size_t relation, const Key& key, Words words, size_t told);
    Expected<void> order(size_t action, std::vector<Val> args);
    Expected<void> forget(size_t action, const std::vector<std::optional<Word>>& like);
    Expected<void> emit(const FromBody& m);
    void touch(uint64_t id);
    Expected<void> keep();            // the ledger and the numbers, to the machine
    void undo(const Did& d);
    void clean();

    // StepHost
    uint64_t sent() override;
    void take_back(uint64_t mark) override;
    const std::string& self() const override { return self_; }
    Expected<void> wrote() override;
    Expected<Val> next_id() override;
    Expected<void> reply(Val v) override;
    Expected<void> order(Run& by, int fn, std::vector<Val> args) override;
    Expected<void> cancel(Run& by, int fn, const std::vector<std::optional<Val>>& args) override;
    Expected<void> send(EventMessage m) override;

    // ChangeListener
    void changed(const Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) override;
    bool keys(const Table&) const noexcept override { return true; }
    Expected<int64_t> key(Storage& st, const Table& t, const Row& row, std::optional<int64_t> rid) override;
    size_t mark() const noexcept override { return told_.size(); }
    void back(size_t mark) noexcept override;
    void finish(bool) noexcept override {}
};

}
