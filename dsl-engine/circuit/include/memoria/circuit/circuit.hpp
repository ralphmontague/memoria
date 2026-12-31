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

// Rules over relations, kept up to date step by step (docs/datalog-circuit-design.md). The
// network of the rules is rows: a step costs what it changes, whatever the number of rules
// and of their shapes.

#pragma once

#include <memoria/circuit/outside.hpp>
#include <memoria/circuit/records.hpp>
#include <memoria/circuit/state.hpp>
#include <memoria/circuit/why.hpp>
#include <memoria/ee/ir.hpp>
#include <memoria/flow/batch.hpp>
#include <memoria/flow/symbols.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::circuit {

using flow::Word;

struct Relation {
    std::string name;
    std::vector<ee::Kind> kinds;
    // Of the rows that are equal but in the last column, a number, the one with the least of it is kept, -1, or the greatest, 1. A rule for it gives
    // nothing better than what it rests on: what would be is left out (docs/deem-circles-design.md, 3).
    int8_t best{};
};

// What the last step did.
struct StepStats {
    uint64_t relations{};     // relations that had changes, or tokens waiting for them
    uint64_t readings{};      // the tables of waiting tokens that a change of facts met
    uint64_t tokens{};        // changes of partial matches
    uint64_t rounds{};        // levels of recursions
    uint64_t rows{};          // rows that the nodes put out, those not kept included
};

// What a stage did, for reflection (docs/datalog-events-design.md, 5).
struct StageWatch {
    // Rows that a rule gives a relation, by the rule's number: how many matches more or fewer.
    std::function<void(uint64_t rule, size_t relation, std::span<const Word> row, int64_t by)> gave;
    // A recursion's levels, for each relation in it.
    std::function<void(size_t relation, uint64_t rounds)> went_round;
};

// The sizes of the tables of section 3 of the design.
struct TableSizes {
    uint64_t patterns{}, edges{}, kids{}, tokens{}, waiting{}, facts{}, groups{};
    bool operator==(const TableSizes&) const = default;
};

// A row that rules gave in the last step and that is not to be, of a group in which the least or the greatest is kept.
struct LeftOut {
    size_t relation;
    std::vector<Word> row;
    enum Why: uint8_t { better, too_far, too_many } why;        // than what it rests on; a number out of bounds; steps that change none
    auto operator<=>(const LeftOut&) const = default;
};

// What a rule's change came to.
struct RuleChange {
    uint64_t rule{};        // the rule's number: that of all rules with the same edges, while there is one
    uint64_t times{};       // how many times it is there now
};

struct Options {
    // Rows of one key that are met without asking whether the edges' constants give fewer
    // (section 4 of the design, "The other way round").
    size_t many{64};
    // The levels a recursion may have in a step; one that goes on longer is an error.
    size_t rounds{1'000'000};
};

class Circuit {
public:
    explicit Circuit(std::vector<Relation> relations, const Options& options = {});

    // Many circuits of the same rules (docs/datalog-memory-design.md, 4). One that has made no step, and whose facts are of relations that no
    // rule fills, is frozen: it does not change any more, and makes no step. CONFLICT for another; after any other error it is of no use.
    Expected<void> freeze();
    // One with the relations, the rules and the facts of `base`, which is frozen and outlives it: it does what one that was given all
    // that would do, from its first step on, and takes the room of what is its own. Rules of the base's may be taken away.
    // Those that stand on one base may be in threads of their own. Limits, a history, a holder, a poll are not the base's.
    static Circuit on(const Circuit& base);
    Circuit(Circuit&&) noexcept;
    Circuit& operator=(Circuit&&) noexcept;
    ~Circuit() noexcept;

    // The symbols of the facts and of the rules' constants. A cell: flow's word of the value,
    // a symbol's its number here, an unsigned's the number itself.
    // A symbol that no table holds is good until the end of the next step.
    flow::Symbols& symbols() noexcept;
    const flow::Symbols& symbols() const noexcept;
    // The records, likewise.
    Records& records() noexcept;
    const Records& records() const noexcept;

    // A relation more, at any time; its id. (Those of the constructor have their places as ids.)
    size_t add_relation(Relation relation);

    // A function for rules to call; its number. In a rule it is a functor "@outside" with the number as its `value`, of any
    // kinds. One that is a condition is of kind boolean.
    size_t add_function(OutsideFunction function);

    // The relation of a grouping's rows: the group's columns of the relation `of`, then its values. The rows of `of` are kept
    // nowhere: rules and facts may fill it, nothing else may read it, and `rows` says it has none.
    size_t add_grouping(size_t of, Grouping grouping);
    // Another grouping in the place of one that has no groups, over columns of the same kinds.
    void set_grouping(size_t values, Grouping grouping);
    // The groups there are whose first cell is in (above, upto] are asked for their rows at the next step, as if one of their own had
    // changed: `rows` may say another thing now than it did. `values` is what add_grouping() gave.
    Expected<void> touch(size_t values, flow::Word above, flow::Word upto);
    // The least first cell past `above` of a group that there is, as the last step left them.
    std::optional<flow::Word> next_group(size_t values, flow::Word above) const;

    // A rule for the next step: +1 adds it, -1 takes it away. `rule` is analysed (ee), its
    // relations' ids those of this circuit. One rule may be added more than once, and
    // is there until it was taken away as often. A recursion through a negation or an aggregate
    // is refused (INVALID_ARGUMENT, circle()). UNSUPPORTED, with the place, for what the
    // circuit does not have yet; NOT_FOUND for a rule to take away that is not there. After an
    // error all is as it was before the call.
    Expected<RuleChange> change_rule(const ee::Rule& rule, int weight);

    // The relations on the circles of the last rule given, if it was refused for one through a
    // negation or an aggregate; otherwise none.
    std::span<const size_t> circle() const noexcept;
    // Relations looked at to keep their order, in all (docs/datalog-program-design.md, 2).
    uint64_t ordered() const noexcept;

    // A fact for the next step: `weight` more of it (it is there while the sum is above 0).
    Expected<void> change(size_t relation, std::span<const Word> row, int64_t weight);

    // The changes given since the last step, and all that follows from them. After an error
    // the circuit is of no use, and says so: unless it has limits.
    Expected<void> step();

    // From the next step on. One that would do more is REFUSED, and with limits all is after any error as it was
    // before the step, what was given still waiting. It costs a copy of the rows that a step adds to the tables, till its end.
    void set_limits(const Limits& limits) noexcept;
    // Asked as a step goes on, every some ten thousand rows that its nodes put out, with their number since the last
    // time, and with 0 as tables take rows. An error ends the step, and is its error: not at once where a table has a
    // part of its rows, so it is to be told again till the step has ended. What is asked while a step is taken back is
    // only a turn for others.
    void set_poll(std::function<Expected<void>(size_t rows)> poll);
    // With limits or a history: what is given from here on belongs to the next step, which takes it back too if it fails.
    void hold();
    // Takes that back, if no step did. An error: the circuit is of no use.
    Expected<void> drop();
    // What is given from here on, and steps, are a supposition: drop() takes all of it back, limits or not. Rules are not of it.
    Expected<void> suppose();
    // From the next step on the steps are kept, to be taken back (docs/datalog-overlays-design.md, 3); what that costs is the rows that
    // each adds to the tables, as long as it is kept. As with limits, after an error in a step all is as it was before it.
    void set_history(bool on) noexcept;
    // To before the last step: facts, and what `changes` says. What was given for it waits again, and so does what was given since:
    // rules are those that there are, whichever step they came with.
    Expected<void> back();
    size_t history() const noexcept;
    size_t newest_bytes() const noexcept;
    void forget_oldest();
    // The rows that came (1) and went (-1) in the last `steps` steps, in all: relation by relation, in the rows' order.
    void since(size_t steps, const std::function<void(size_t relation, std::span<const Word> row, int64_t by)>& fn) const;
    // Who holds symbols and records in rows of his own says so when some are to be freed.
    using Holder = std::function<void(const std::function<void(std::span<const Word>)>& mark)>;
    void set_holder(Holder holder);
    // Whoever calls sees to it himself that `why` and `why_not` are not asked while something waits.
    void trust(bool on) noexcept;
    // A rule that comes again before the step it was to go with has its old number, and nothing changes.
    // Without it, it has a new one: its rows go with the old and come with the new.
    void revive(bool on) noexcept;
    // The rule of this number, which is gone, was never there: the one of the same text that comes again has the number before it.
    void never(uint64_t rule);
    // Of the last step, if it was refused for a limit.
    const std::optional<Diagnosis>& diagnosis() const noexcept;

    // A step in stages. A relation is of stage 0 unless it is said otherwise; a rule's head may not be
    // of an earlier stage than what its body reads. After `run(s)` the relations of the stages up to `s` are
    // as the step leaves them, unless they are given more, and `changes` and `rows` say so. step() is all three.
    void set_stage(size_t relation, size_t stage);
    size_t stage(size_t relation) const noexcept;
    Expected<void> begin();
    Expected<void> run(size_t stage);
    Expected<void> end();
    // From the next begin() on, whether it is kept what `watched` says.
    void watch(bool on) noexcept;
    // Of the relations of the stages up to `stage`, since the last call or begin().
    Expected<void> watched(size_t stage, const StageWatch& fn);
    // The levels that a recursion with this relation may take in a step, the least of its relations'; none:
    // as many as it wants, and past Options::rounds an error. What is left goes on with the next step.
    // From the first on (docs/datalog-events-design.md, 6), each negation keeps a copy of what it asks: the rules
    // that are there get theirs with the next step.
    Expected<void> set_budget(size_t relation, std::optional<size_t> levels);
    // Whether there has been one: the rules are in the circuit otherwise from then on.
    bool budgeted() const noexcept;
    Expected<void> have_budgets();
    std::optional<size_t> budget(size_t relation) const noexcept;
    // Of the recursions that were cut: a relation of theirs, the least level that has rows waiting, how
    // many wait in all, one that several ways lead to more than once.
    void tails(const std::function<void(size_t relation, uint64_t level, uint64_t rows)>& fn) const;
    // The relations that a cut recursion leaves unfinished. `old` false: they have what was found so far. True: they
    // rest on a negation or an aggregate over such a one, which asks what it was when it was last
    // finished. One may be both.
    void unfinished(const std::function<void(size_t relation, bool old)>& fn) const;
    bool finished() const noexcept;
    // Whether each row it has stays when the recursions are finished, if nothing else is given: it rests on no negation or aggregate over
    // an unfinished one, and on none of a recursion that lost a derivation since it was last finished (docs/deem-sides-design.md, 2).
    bool certain(size_t relation) const;
    // Whatever is unfinished when the relation gets its rows, for those that read it they are all: it was decided so.
    void set_decided(size_t relation);
    // The relations that have changes in this step or, after it, had some in the last one.
    void changed(const std::function<void(size_t relation)>& fn) const;

    // The rows that the last step added (+1) to a relation and removed from it (-1).
    void changes(size_t relation, const std::function<void(std::span<const Word>, int64_t)>& fn) const;
    // The relation's rows, in no order.
    void rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const;
    // Those with these values; a cell without one takes any.
    void rows(size_t relation, std::span<const std::optional<Word>> cells, const std::function<void(std::span<const Word>)>& fn) const;
    size_t size(size_t relation) const;
    bool contains(size_t relation, std::span<const Word> row) const;

    // One derivation of a row that is there, and of each that it rests on: computed from the tables
    // now, by the rules that are there. NOT_FOUND if the row is not; CONFLICT if something was given or a rule
    // changed since the last step.
    Expected<Explanation> why(size_t relation, std::span<const Word> row, const WhyLimits& limits = {});
    // For WhyLimits::indexes.
    static std::shared_ptr<Indexes> shared_indexes();
    // Whether the rules of one relation, or of those that they read, read the other.
    bool rests_on(size_t relation, size_t other) const;
    // Where a row stands among those that rules derive, below all that a rule makes with it: how deep the rules under its relation are, then the
    // round of its recursion. The same in each circuit with these rules and rows. `depths`: what one call has found out for the next, while no
    // rule changes.
    std::pair<uint64_t, uint64_t> standing(size_t relation, std::span<const flow::Word> row, std::map<size_t, uint64_t>& depths) const;
    // Why no row has these cells: the rules that could give one, and how far each gets. CONFLICT as above;
    // if there is such a row, why it is.
    Expected<Explanation> why_not(size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits = {});

    // ---- The state, kept elsewhere and put back (docs/sql-datalog-views-design.md, 17). All of it between steps, with nothing
    // that waits.

    // What a relation from outside is, whenever the circuit is made; empty, as at first: it is no part of the state, nor is
    // what is made of it.
    void set_key(size_t relation, std::string key);
    Numbers numbers() const;
    // Of edges only those in these pieces of so many numbers.
    Numbers numbers(size_t piece, std::span<const uint64_t> pieces) const;
    // From now on: the numbers of the edges that came or went since the last call of `touched_edges`, some more than once.
    void watch_edges();
    std::vector<uint64_t> touched_edges();
    // The tables that do not follow from the rules and the others: symbols and records are apart. Of a circuit on a base its own, with
    // its own rows alone; and so are the numbers above.
    std::vector<StateTable> state() const;
    // Where the table of this name is, and its columns; nothing, if there is none. One of the base's need not have rows here.
    std::function<std::optional<std::pair<uint64_t, size_t>>(const Name&)> places() const;
    // The base's relations that are something else here: another stage, a budget, more rules.
    std::vector<size_t> altered() const;
    // A step was made, and not taken back.
    bool stepped() const noexcept;
    // Of all numbers of a frozen one: another with the same rules may have others.
    Name numbering() const;
    // What the steps of the history added to them, in its order.
    Expected<void> added(const TakeRows& fn) const;
    // For a circuit without rules: those that come get the numbers that their names have here.
    Expected<void> expect(Numbers numbers);
    // Rules that got other numbers since the last call, from and to, in that order: one that comes may give another its other form, and that has
    // a name with a number of its own. Only where numbers are expected.
    std::vector<std::pair<uint64_t, uint64_t>> renumbered();
    // Whether there are the patterns and the edges that were expected, and no others.
    bool as_expected() const;
    // They are others: from here on names mean nothing.
    void expect_no_more();
    // For a circuit whose rules have come and which has made no step: the first one does not take these edges. They wait for the one after `restore`,
    // as they waited when the state was taken.
    Expected<void> hold_edges(std::span<const uint64_t> numbers);
    // In place of the rows that there are: these tables', with what `more` adds, and `waiting`. After an error the circuit is of no use.
    Expected<void> restore(std::vector<std::pair<uint64_t, flow::Arrangement>> tables, const std::function<Expected<void>(const TakeRows&)>& more,
                           std::vector<StateWaiting> waiting = {});
    // Whether something was given, or a rule changed, since the last step, and was not taken back: the tables are then not the rules'.
    // `came`: gets the edges that came, by number, and they do not count.
    Expected<bool> something_waits(std::vector<uint64_t>* came = nullptr);
    std::vector<StateWaiting> waiting() const;
    // The name of the table with a relation's facts from outside, whoever makes the circuit: with them alone all can be derived again.
    Name facts_name(size_t relation) const;

    const StepStats& stats() const noexcept;
    // What rules gave in the last step and did not before it, and is not to be.
    std::vector<LeftOut> left_out() const;
    TableSizes sizes() const;
    // What the tables, the history, symbols and records take, about. By the tables, not by their rows.
    size_t bytes() const noexcept;
    // All rows of a relation that no rule fills and none reads go, without a step and for good: no history has them.
    void clear(size_t relation);

private:
    struct Impl;
    explicit Circuit(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// The word of a value the analysis has parsed.
Word word_of(ee::Kind kind, ee::Word value) noexcept;

}
