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

// Events, a state that rules change, actions, time and phases (docs/datalog-events-design.md): a
// loop around the circuit. Within a step everything is a function of the state and the events it
// began with; what the rules wish changed is seen from the next phase on, or from the next step.

#include <memoria/circuit/demand.hpp>
#include <memoria/circuit/program.hpp>
#include <memoria/ee/packed.hpp>

#include <algorithm>
#include <compare>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace memoria::circuit {

class MachineLog;
class MachineType;

class Machine {
public:
    using Row = std::vector<Word>;

    explicit Machine(const Options& options = {});
    // One of a type: it has the type's declarations, phases and rules, with their numbers, does what one that was given all that would do,
    // and takes the room of what is its own (docs/datalog-memory-design.md, 4).
    explicit Machine(std::shared_ptr<const MachineType> type);
    ~Machine() noexcept;
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    // As Program's, and the phases and the budgets. A relation's id here is its place among those declared; the
    // first are the machine's own: `now(time: number)`, the step's time, and what the phases did
    // (docs/datalog-events-design.md, 5). An event E declared makes `sys_unanswered_E` too, after it.
    Expected<void> declare(const ee::Program& more);
    const ee::Program& declared() const noexcept { return user_; }

    // kb-anchor: circuit.machine.add
    // As Program's; the rule names its phase. A fact of an event, a state or a timer is a change
    // from outside, for the next step. The notes are in the user's terms: of a relation on demand none is "unread".
    Expected<std::vector<Note>> add(ee::Rule rule, const std::string& file);
    // Of one that is there more than once that goes which was read there; else one that was read in the file; else one that no text of `sys_program` has;
    // else the last by its place. `own`: only one that was read in the file, and NOT_FOUND if there is none.
    Expected<void> remove(ee::Rule rule, const std::string& file, bool own = false);
    Expected<void> remove(uint64_t number);
    Expected<std::vector<Note>> check(ee::Rule rule, const std::string& file);
    // Those that hold now, for the program as it is.
    std::vector<Note> notes() const;
    // Whether a note of an earlier rule is still so.
    bool holds(const Note& note) const { return (note.kind != Note::unread && note.kind != Note::unfilled) || suspects_.contains(note.relation); }

    // From outside, for the next step. An event's row or a timer's comes (+1) or, if it has not
    // been taken yet, goes again (-1). A state's row is there or not, whatever the rules wished
    // before. An input's is counted, as Circuit::change does.
    Expected<void> change(size_t relation, std::span<const Word> row, int weight);

    // kb-anchor: circuit.machine.step
    // Times do not go back. After an error of the circuit the machine is of no use, unless it has limits.
    Expected<void> step(int64_t time);

    // The first step of a machine that goes on with what another one had: the rows of states and of inputs that were given for it have been there
    // all along, and so has what follows from them. So `+r` is not true of them, and nothing is handed out because of them; what rules wish of the
    // states comes as ever. CONFLICT after a step, with a history, limits or a supposition.
    Expected<void> begin(int64_t time);
    // What another machine has in states and timers that are declared here as there, for a machine that is to go on with it: rows to be given, in an
    // order that is the same whenever this is asked. What the other one's texts have declared (`sys_program`) is declared here first, if this one's
    // rules take texts too. `left`: the names of those that have rows and are declared otherwise here or not at all, with how
    // many. Those that `but` names are not looked at.
    struct Former {
        std::vector<std::pair<size_t, Row>> rows;
        std::map<std::string, size_t> left;
    };
    Expected<Former> of_former(const Machine& from, const std::function<bool(const std::string& name)>& but);

    // From the next step on (docs/datalog-why-design.md, 7). One that would do more is REFUSED, and with limits all is after
    // any error as it was before the step, what was given still waiting: to be mended, or taken back.
    void set_limits(const Limits& limits);
    // Asked as a step goes on (Circuit::set_poll): an error ends it, and is its error.
    void set_poll(std::function<Expected<void>(size_t rows)> poll) { program_.circuit().set_poll(std::move(poll)); }
    // What reads the texts that rules put into the program, `+sys_program(name, text)` (docs/deem-program-design.md): the text, what its places are
    // told by, what is declared already. Without one each is refused. It is no part of the machine's state: one that is opened again needs it before.
    using Reader = std::function<Expected<ee::Program>(std::string_view text, const std::string& file, const ee::Program& declared)>;
    void set_reader(Reader reader) { reader_ = std::move(reader); }
    // Of the last step, if it was refused for a limit; in the user's terms, as `why`.
    const std::optional<Diagnosis>& diagnosis() const noexcept { return diagnosis_; }
    // With limits: whatever was given and changed since the last step that was made, facts, rules in and out, all as if never.
    // What was declared stays, and so does what the rules wished for the next step.
    Expected<void> take_back();
    std::optional<int64_t> time() const noexcept { return time_; }

    // The last so many steps are kept to go back over, the oldest going first if they take more than `bytes`; none: 0, and what was
    // kept goes (docs/datalog-overlays-design.md, 3). As with limits, after an error in a step all is as it was before it.
    void set_history(size_t steps, size_t bytes = std::numeric_limits<size_t>::max());
    // To before the last step. What was given since goes (take_back), and what was given for that step waits again: for another
    // step, or to be taken back too. Time is that of the step before.
    Expected<void> back();
    size_t behind() const noexcept                              // steps that back() can go over: those kept, in a supposition its own
    {
        return marks_.empty() ? past_.size() : std::min(past_.size(), steps_made() - marks_.back().steps);
    }
    struct Made {
        int64_t time;
        size_t given;                       // changes: rules, facts
        size_t bytes;
    };
    // The steps kept, the oldest first.
    std::vector<Made> history() const;
    // The step that back() went over, once more: at its time, with what was given for it. What was given after it then waits, as it did.
    // Anything else given in between, or another step, and there is nothing to make again.
    Expected<void> forward();
    size_t ahead() const noexcept { return ahead_.size(); }     // steps that forward() can make

    // What if (docs/datalog-overlays-design.md, 4). From here on facts, rules and steps are a supposition, with a history or not. One may
    // be made in another. What is declared in it stays.
    Expected<void> suppose();
    // All as it was at the last suppose(): rows, what waited for the next step, time, the rules and their numbers.
    Expected<void> drop();
    // It was none: the steps are the machine's.
    Expected<void> keep();
    size_t suppositions() const noexcept { return marks_.size(); }
    // The rows that are there now and were not at the last suppose(), and the reverse: of one relation, or of all that are not of one
    // step or on demand, as `rows` tells them. It costs what the steps since then changed.
    Expected<void> differs(std::optional<size_t> relation, const std::function<void(size_t relation, std::span<const Word> row, bool there)>& fn) const;

    // A relation's rows: of an event, an action or a derived one those of the last step; of a state
    // those the next step begins with; of a timer those that wait. Of the machine's own what was
    // kept of each phase's last run, if a rule asks for it.
    void rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const;
    // The number, in the machine's own relations, of the rule that the last `add` or `remove` was of.
    uint64_t last() const noexcept { return touched_; }
    // What the last step hands out.
    void actions(const std::function<void(size_t relation, std::span<const Word>)>& fn) const;

    // Whether a relation has rows that may be so and are not certain: an open state, or a derived one that rests on one
    // (docs/deem-sides-design.md, 3); and those rows, after the last step. `rows` tells the certain ones, and of a state those known to be so.
    bool has_sides(size_t relation) const noexcept { return two_sides(relation); }
    // The levels that a step may take of its recursion: the least that a row of `sys_budget` says, or `.budget` if there is none.
    // Of a circular one the rounds that its group has.
    std::optional<size_t> budget(size_t relation) const noexcept
    {
        return circular(relation) ? known_[relation].rounds.size() + 1 : program_.circuit().budget(known_[relation].base);
    }
    void gap(size_t relation, const std::function<void(std::span<const Word>)>& fn) const;
    // Whether a row of an open state is known to be so and known not to be so: a conflict, and so in the gap though `rows` has it.
    bool both_ways(size_t relation, std::span<const Word> row) const;

    // The relation's rows with these cells. Of one on demand (docs/datalog-why-design.md, 6): they are derived for the question alone, over
    // what the last step left, and nothing is changed by it; the limits are those of a step. `rows` of such a one: what the
    // rules asked for in the last step. CONFLICT if a rule or a fact that is no event came or went since that step.
    Expected<void> ask(size_t relation, std::span<const std::optional<Word>> cells, const std::function<void(std::span<const Word>)>& fn);

    // kb-anchor: circuit.machine.why
    // Why a row of `rows`, `gap` or `actions` is there (docs/datalog-why-design.md, 3), in the user's terms: relations
    // by their ids here, rules by the numbers of sys_rule. What an earlier step wished is not gone back to.
    Expected<Explanation> why(size_t relation, std::span<const Word> row, const WhyLimits& limits = {});
    // Why no row has these cells; if one does, why it is there. Below the root also what took such a row away in the last
    // step, `-`, and what wished it, `+`: an event that comes with the next step, or a row that a later phase took away.
    Expected<Explanation> why_not(size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits = {});
    // A row as a program writes a fact: its relation, its cells; `_` leaves one open.
    Expected<std::pair<size_t, std::vector<std::optional<Word>>>> cells_of(const ee::Rule& fact, const std::string& file);
    struct Told {
        std::string place, text;            // "file:line:column", as written
        size_t phase;
        size_t head;
        std::set<size_t> reads;             // relations, wherever in the rule
        uint64_t times;                     // that it was added
    };
    // The rule of this number. Numbers go up from 1, and are not given again. NOT_FOUND: it is not there; another error: its text could not
    // be read from the store where the machine is kept.
    Expected<Told> rule(uint64_t number) const;
    // Its place alone, which is at hand always; nothing, if there is no such rule.
    std::optional<std::string> place_of(uint64_t number) const;
    uint64_t newest() const noexcept { return last_; }
    // How many there are, facts of a program too.
    size_t rules() const noexcept { return kept_.size(); }
    const std::shared_ptr<const MachineType>& type() const noexcept { return type_; }
    // No: something failed in the midst, a step or a text of a rule that could not be read, and nothing can be done with it any more. One that is
    // kept can be opened again from its last commit.
    bool usable() const noexcept { return ok_; }
    // Their numbers, those after one, in order.
    std::vector<uint64_t> numbers(uint64_t after = 0) const;
    // The rules that fill the relation or read it.
    std::set<uint64_t> rules_of(size_t relation) const;
    const std::vector<std::string>& phases() const noexcept { return phases_; }

    // The nearest time that a timer waits for.
    std::optional<int64_t> wake() const noexcept;
    // Whether a step at the time of the last one would have something to do: wishes, raised
    // events, timers that are due, a recursion that was cut.
    bool waiting() const noexcept;

    flow::Symbols& symbols() noexcept { return program_.circuit().symbols(); }
    Records& records() noexcept { return program_.circuit().records(); }
    const Circuit& circuit() const noexcept { return program_.circuit(); }

private:
    friend class MachineState;                          // keeps all of it elsewhere (docs/datalog-state-design.md)
    friend class MachineType;

    // The machine's own relations.
    enum class Sys: uint8_t { none, now, fired, changed, rounds, tail, unfinished, rules, unanswered, told, dates };
    // Those whose rows are in the relation itself, and not in what each phase has in its sight.
    static bool in_place(Sys s) noexcept { return s <= Sys::now || s == Sys::rules || s == Sys::told || s == Sys::dates; }

    // What a phase's rules wish of a relation, in relations of `program_`; an event has no `out`. For an
    // action: what they hand out.
    // What came and went of a relation of `program_` since the last step.
    struct Wish {
        size_t in;
        std::optional<size_t> out;
    };
    struct Watch {
        size_t before, came, went;
        std::optional<size_t> begins_as;        // new: the relation whose rows count as seen,
        std::vector<Wish> through{};            // with what these wished in the last step
        std::optional<std::set<Row>> began{};   // those rows, till the next step: if the relation is new
        bool compare{};                         // the circuit does not know what the last step changed: `before` against what there is
    };
    // What a relation is by the rules, and what it has by the steps, apart: of a type the first is its machines' too.
    struct Known {
        using Rules = ee::OverIds;              // by our numbers

        size_t base{};                          // in program_, as the first phase reads it
        std::optional<size_t> waits;            // a timer's rows that no step has had yet
        std::map<size_t, Wish> wishes;          // by phase
        std::map<size_t, size_t> versions;      // as it is after a phase
        Rules filled_by, rested_on_by;
        Rules read_later;                       // the rules of later phases that read a state or an event
        std::map<size_t, uint64_t> readers;     // how many rules, by phase
        uint64_t lasting{};                     // of `filled_by`, those that are not momentary
        bool given{};                           // it has rows from outside
        bool outside{}, written{};              // of a state, an event or a timer, once traces are asked for: rows came from outside, by rules in earlier steps
        std::optional<size_t> phase;            // a derived one's
        Sys sys{};
        size_t of{};                            // the event that sys_unanswered is of
        std::map<size_t, size_t> sights;        // of the machine's own: what a phase reads, by phase
        std::map<size_t, size_t> answered;      // an event's rows that a phase's rules matched
        Rules matched_by;                       // the rules that match an event or a timer
        Rules read_by;                          // rules, wherever in them
        // Once some relation is on demand, of those that rules derive:
        bool rests{};                           // on a relation on demand, or is one
        bool denies{};                          // below it a negation or an aggregate reads one that rests
        // Two sides (docs/deem-sides-design.md, 3): the rows that a derived one may have, in program_, if it rests on an open state;
        // and an open state's, `must` and `may`, as a phase reads them.
        std::optional<size_t> may;
        std::map<size_t, std::pair<size_t, size_t>> sides;
        std::optional<size_t> budget;           // what `.budget` says; a row of sys_budget goes before it
        // Of a circular one (docs/deem-circles-design.md, 1): the group that it is of, by the least of it, and its relations in program_ for each
        // round but the last, `must` and `may`: those of the last one are `base` and `may`. And one that has no rows, `must` before the first.
        std::optional<size_t> circle, nothing;
        std::vector<std::pair<size_t, size_t>> rounds;

        static Known on(const Known& b)
        {
            return {.base = b.base, .waits = b.waits, .wishes = b.wishes, .versions = b.versions, .filled_by = Rules::on(b.filled_by),
                    .rested_on_by = Rules::on(b.rested_on_by), .read_later = Rules::on(b.read_later), .readers = b.readers, .lasting = b.lasting,
                    .given = b.given, .outside = b.outside, .written = b.written, .phase = b.phase, .sys = b.sys, .of = b.of, .sights = b.sights, .answered = b.answered,
                    .matched_by = Rules::on(b.matched_by), .read_by = Rules::on(b.read_by), .rests = b.rests, .denies = b.denies,
                    .may = b.may, .sides = b.sides, .budget = b.budget, .circle = b.circle, .nothing = b.nothing, .rounds = b.rounds};
        }
    };
    struct Holds {
        std::map<Row, bool> pending;            // for the next step: there, or not
        std::set<Row> taken_back;               // a state's, wished and then unsaid from outside: the wish may last
        std::vector<Row> alive;                 // an event's or a timer's, of the last step
        std::vector<Row> due;                   // a timer's, of the step that is being made
        std::vector<std::vector<Row>> latest;   // of the machine's own: what each phase did when it last ran
        std::map<std::pair<size_t, size_t>, std::vector<Row>> shown;    // in the sight of a phase, of a phase
        bool busy{};                            // it is in busy_

        static Holds on(const Holds&) { return {}; }
    };
    // A rule. Its text is the most of it, and no step reads it.
    // Where a rule was read: a file of files_, and the place in it.
    struct Where {
        uint32_t file{};
        ee::Place loc;
        bool operator==(const Where& other) const noexcept { return file == other.file && loc.line == other.loc.line && loc.column == other.loc.column; }
    };
    struct Kept {
        struct Read {
            uint32_t relation: 29;
            uint32_t rests: 1;                  // a derived one that the rule matches
            uint32_t aside: 1;                  // a derived one that a negation or an aggregate of it reads
            uint32_t apart: 1;                  // only `may`, `gap`, `+` or `-` read it: the rule's head has no second side because of it
        };

        uint64_t times{1};
        uint32_t phase{}, head{};
        uint32_t file{};                        // of files_
        ee::Place loc;
        bool on_event{};                        // it matches an event, a timer, `+r` or `-r`
        bool momentary{};
        ee::Few<Read, 2> reads;                 // wherever in it, by their numbers
        ee::Few<Where, 0> places;               // where each of `times` was read; none: all of them where this one was
        ee::Few<char, 8> bytes;                 // ee::pack of the rule as it was read; none: it is where the machine is kept

        bool has(size_t relation) const noexcept
        {
            return std::ranges::any_of(reads, [&](const Read& r) { return r.relation == relation; });
        }
    };
    struct Looked {
        Kept kept;
        std::string place, product;             // the note, if nothing joins two parts of its body
    };
    struct FormAt {
        size_t rows, asked;
    };
    // A rule of the circuit that went in, to be taken out again if the rest is refused.
    struct Entered {
        ee::Rule rule;
        std::string file;
        bool fresh;                             // it had no number before
    };
    // What the first of a rule's own came to.
    struct First {
        std::optional<RuleChange> change;
        std::vector<Note> notes;
        uint64_t id{};
    };
    using Marks = std::vector<std::tuple<size_t, bool, bool>>;      // relations with their `rests` and `denies`

    std::shared_ptr<const MachineType> type_;   // what the containers stand on; so before them
    ee::Program user_;
    Program program_;
    std::vector<std::string> phases_{""};
    ee::OverVector<Known> known_;
    ee::OverVector<Holds> has_;
    std::vector<size_t> busy_;                  // the relations that ever had something in has_, or whose rules ever wished: a step looks at these
    ee::OverMap<size_t, Watch> watches_;        // by relation of program_; of a type's each is as a step leaves it
    std::map<size_t, std::pair<size_t, Wish>> fresh_;   // versions made since the last step: what was read before, and the wish
    using Wishes = std::vector<std::pair<size_t, size_t>>;
    Wishes wished_;                                     // relations and phases, for the first time by the last rule
    ee::OverMap<std::string, size_t> unused_;           // relations of our own that a rule made which was taken back
    std::set<size_t> unfilled_;                         // likewise what phases see of unanswered events
    ee::OverFlat<Kept> kept_;                           // by our numbers
    ee::OverVector<std::string> files_;
    ee::OverMap<std::string, uint32_t, std::less<>> file_ids_;
    ee::OverFlat<uint64_t> ours_;                       // our numbers by the circuit's
    ee::OverFlat<uint64_t> asks_of_;                    // likewise, the rules that ask for others' sake, and the second forms of rules, for `may`
    std::unordered_map<uint64_t, uint64_t> gone_;       // likewise, those they had before `put` since the last step
    ee::OverSet<size_t> suspects_;                      // the derived relations that rules read and none fills, or the reverse
    ee::OverMap<uint64_t, std::string> products_;       // of the rules with a note of their own, that note
    std::vector<uint64_t> removed_;                     // the numbers in the circuit of the rule that goes
    std::set<uint64_t> moved_;                          // rules with more than one number since then, by ours
    ee::OverVector<size_t> special_;                    // the relations that are more than derived or given
    ee::OverHashMap<size_t, std::pair<size_t, size_t>> wish_of_;        // by relation of program_: its phase, its relation
    struct Named {
        size_t relation;
        char change;                                    // what came or went, or a wish
    };
    ee::OverHashMap<size_t, Named> named_;              // the relations of program_ that say something of the user's
    ee::OverHashMap<size_t, size_t> user_of_;           // by relation of program_: the one derived or given
    // `cut(relation, side)`: the sides, "must" and "may", of relations of program_ that rules that act cannot use now
    // (docs/deem-sides-design.md, 2). There is one from the first budget on, or the first `may` or `gap`.
    std::optional<size_t> cuts_;
    static constexpr const char* CUT = "what is cut";
    bool opens_{};                                      // there is an open state, or a relation with a key
    std::vector<size_t> circular_;                      // the relations that are, those with a key by the one after them
    struct Round {
        size_t group, at;                               // from 1 on
        bool may;
    };
    std::optional<Round> round_;                        // that a rule is written for
    bool looks_{};                                      // some rule asks for what the phases did
    std::optional<size_t> suppose_;                     // sys_suppose, and after it sys_supposing, sys_would, sys_supposed
    bool supposing_{};                                  // the steps are of a supposition that a rule asked for
    uint64_t spent_{};                                  // the circuit's rows for the last step, those for what it asked to suppose included
    std::optional<size_t> program_texts_;               // sys_program, and after it its dates, sys_refused, sys_noted
    std::optional<size_t> row_budgets_;                 // sys_budget, and after it its dates
    Reader reader_;
    size_t rewritten_{};                                // of given_ before the step's own changes of the program
    bool quiet_{};                                      // what is done is a part of a step, and not said by somebody
    bool blank_{};                                      // it only looks at rules for another machine
    std::optional<size_t> trace_;                       // sys_trace, and after it sys_step and sys_end: if some text has named one of them
    uint64_t last_{}, touched_{};
    std::set<std::pair<int64_t, std::pair<size_t, Row>>> timers_;
    std::optional<int64_t> time_;
    bool ok_{true};
    bool fed_{};                                        // rows were given
    bool touched_since_{};                              // something that waits in the circuit
    bool given_in_part_{};                              // and some of it came before there were limits

    // Relations on demand.
    bool demands_{};
    ee::OverMap<Form, FormAt> forms_, spare_;           // spare: of rules that were refused
    ee::OverHashMap<size_t, Form> form_of_;             // by relation of program_, both of a form
    std::vector<Form> made_;                            // forms that have no rules yet
    bool finding_{};                                    // a rule that goes: it makes no form

    // The type's rules that are put into the circuit another way here, or once were.
    std::set<uint64_t> stirred_;
    void stir(uint64_t id);
    // Where rules go, if not into this one's circuit: to take the type's out of a machine of it, in the type's terms.
    Machine* into_{};
    Program& into() noexcept { return into_ ? into_->program_ : program_; }
    void renumber();

    // With limits or a history.
    Limits limits_;
    bool journal_{};
    bool taking_back_{};
    uint64_t coming_{};                                 // the number of the last rule that somebody gave
    std::optional<Diagnosis> diagnosis_;
    std::vector<std::function<Expected<void>(Machine&)>> given_;    // each takes one change back
    std::vector<Word> given_rows_;                      // likewise the facts of plain relations: relation, weight, cells
    // The same as it was given, but for the rows of plain relations: so many words of these came before it.
    struct Said {
        std::string rule, file;                         // or a row
        size_t relation;
        Row row;
        int weight;
        size_t rows;
    };
    std::vector<Said> said_;
    std::optional<uint64_t> again_;                     // the number of a rule that comes back
    // What feed(), reflect() and collect() change, as it was.
    struct Before {
        std::vector<std::tuple<size_t, std::map<Row, bool>, std::vector<Row>, std::vector<Row>>> rows;  // pending, alive, due
        std::vector<std::pair<size_t, Watch>> watches;
        std::map<size_t, std::pair<size_t, Wish>> fresh;
        std::set<size_t> unfilled;
        std::vector<std::pair<size_t, std::set<Row>>> taken_back;
        std::vector<std::pair<int64_t, std::pair<size_t, Row>>> timers;                 // that were due
        std::vector<std::pair<bool, std::pair<int64_t, std::pair<size_t, Row>>>> wished;     // that rules set, or unset
        std::vector<std::tuple<size_t, size_t, std::vector<Row>>> latest;
        std::vector<std::tuple<size_t, std::pair<size_t, size_t>, std::vector<Row>>> shown;
        std::vector<size_t> written;                    // relations that became this
    };
    std::optional<Before> before_;
    using Waited = std::vector<std::pair<size_t, std::map<Row, bool>>>;         // relations, and what waits for their next step
    // A step of the history: what it began with, what was given for it.
    struct Past {
        Before before;
        std::vector<std::function<Expected<void>(Machine&)>> given;
        std::vector<Word> given_rows;
        std::vector<Said> said;
        std::unordered_map<uint64_t, uint64_t> gone;
        std::set<uint64_t> moved;
        bool touched, in_part;
        std::optional<int64_t> time;                    // of the step before it
        size_t rewritten;                               // so many of `given` were given, the others are what the step made of sys_program
        size_t bytes;
    };
    std::deque<Past> past_;
    // A step that was gone back over, and what had been given after it.
    struct Ahead {
        int64_t time;
        std::vector<Said> said;
        std::vector<Word> rows;
    };
    std::vector<Ahead> ahead_;                          // the next one at the end
    size_t history_{}, history_bytes_{}, past_bytes_{}, forgotten_{};   // the last: how many steps before those of past_
    using Timer = std::pair<int64_t, std::pair<size_t, Row>>;
    // Where a supposition began.
    struct Mark {
        size_t steps, given, given_rows, said;          // made till then; what waited, in the journal
        bool touched;
        std::vector<Ahead> ahead{};
        std::vector<std::pair<size_t, std::map<Row, bool>>> pending{};  // of states
        std::map<Timer, bool> timers{};                 // those that came or went since: whether they were there
    };
    std::vector<Mark> marks_;

    // For who keeps it elsewhere: what is done to it, but what is a part of something that is told as a whole.
    std::unique_ptr<MachineLog> log_;
    bool part_{};

    // The circuit's questions to the machine.
    void answer();
    // For the machines of a type.
    Expected<void> freeze();
    // What a relation has, to be changed: a step will look at it.
    Holds& held(size_t relation)
    {
        Holds& h = has_.change(relation);
        if (!std::exchange(h.busy, true)) {
            busy_.push_back(relation);
        }
        return h;
    }
    // What sys_unanswered is of an event, or nothing: it stands after it.
    const Known* unanswered_of(size_t event) const noexcept
    {
        const Known* const is = event + 1 < known_.size() ? &known_[event + 1] : nullptr;
        return is && is->sys == Sys::unanswered && is->of == event ? is : nullptr;
    }

    ee::RelKind kind(size_t relation) const noexcept { return user_.rels[relation].is; }
    const std::string& name(size_t relation) const noexcept { return user_.rels[relation].name; }
    const std::string& inner_name(size_t inner) const noexcept { return program_.declared().rels[inner].name; }
    std::string in_phase(const char* word, size_t phase) const;
    std::string text(ee::Rule rule) const;

    // Relations and rules of our own in the circuit.
    Expected<size_t> hidden(const std::string& name, const std::vector<ee::Attr>& attrs, size_t stage = 0);
    Expected<void> own_rule(size_t head, std::vector<std::pair<size_t, bool>> body, int weight);
    Expected<size_t> seen(size_t relation, size_t phase);
    Expected<Watch> watched(size_t inner);
    std::vector<uint64_t> read_after(const Known& k, size_t phase) const;
    Expected<Wish> wished(size_t relation, size_t phase);
    Expected<Wish> wished_alone(size_t relation, size_t phase);
    Expected<void> unwished(size_t relation, size_t phase);
    Expected<void> unwished_alone(size_t relation, size_t phase);
    Expected<void> unwished(const Wishes& wishes);
    Expected<size_t> sight(size_t relation, size_t phase);
    // `may`: the rule's second form, for the rows that may be.
    Expected<ee::Rule> translated(const ee::Rule& rule, size_t phase, bool acts, bool may = false);
    bool acts(const ee::Rule& rule) const;
    // Two sides of a relation.
    Expected<void> guard();
    Expected<bool> cut(size_t phase);
    static ee::Literal side_cut(const std::string& relation, bool may, bool is, char side = 'u');
    bool is_cut(Reason& r) const;
    std::vector<ee::Rule> by_sides(const ee::Rule& rule, bool* unbound = nullptr) const;
    // An open state is declared with two relations after it: what is known not to be so, "not r", a state; and what may be so, "may r", which
    // rules fill. The state that a relation is one of these of:
    bool open(size_t relation) const noexcept { return user_.rels[relation].open; }
    std::optional<size_t> state_of(size_t relation) const noexcept
    {
        return relation >= 1 && open(relation - 1) ? std::optional(relation - 1) : relation >= 2 && open(relation - 2) ? std::optional(relation - 2) : std::nullopt;
    }
    // Beside a dated state, after those that an open one has: its rows with their dates, which the machine writes as a step begins.
    std::optional<size_t> dates_of(size_t relation) const noexcept
    {
        const auto& r = user_.rels[relation];
        return r.dated ? std::optional(relation + (r.open ? 3 : 1)) : std::nullopt;
    }
    // And the state that these are the dates of.
    size_t dated_by(size_t dates) const noexcept { return user_.rels[dates - 1].dated ? dates - 1 : dates - 3; }
    // Of what rules wished the dates wait with it, in `pending` of theirs.
    Row dated(const Row& row, int64_t time, bool own);
    Expected<void> date(size_t relation, const Row& with, bool on);
    // An open state and what is known not to be so, by either of them.
    std::optional<size_t> pair_of(size_t relation) const noexcept
    {
        return open(relation) ? std::optional(relation) : relation >= 1 && open(relation - 1) ? std::optional(relation - 1) : std::nullopt;
    }
    bool two_sides(size_t relation) const noexcept { return open(relation) || known_[relation].may; }
    Expected<void> know_facts(const ee::Rule& rule);
    Expected<ee::Rule> plainly(ee::Rule rule, const std::string& file) const;
    // A relation with a key (docs/deem-exceptions-design.md) is declared with one after it, "by r": its rows with the labels of the rules that
    // give them, which are the heads of these rules. The relation itself is filled by rules of ours. The relation that one is this of:
    bool keyed(size_t relation) const noexcept { return !user_.rels[relation].key.empty(); }
    std::optional<size_t> keyed_by(size_t relation) const noexcept { return relation >= 1 && keyed(relation - 1) ? std::optional(relation - 1) : std::nullopt; }
    // And the relation that one we declared stands beside: that, or sys_over, whose facts are apart, so that rules for it can be of any phase.
    std::optional<size_t> beside(size_t relation) const noexcept
    {
        return relation >= 1 && (keyed(relation - 1) || name(relation - 1) == OVER) ? std::optional(relation - 1) : std::nullopt;
    }
    // The rules that say what is in it.
    const Known::Rules& fillers(size_t relation) const { return known_[keyed(relation) ? relation + 1 : relation].filled_by; }
    // The name that the user knows.
    const std::string& told(size_t relation) const noexcept { return name(beside(relation).value_or(relation)); }
    size_t inner(const std::string& name) const { return size_t(program_.declared().find_rel(name)); }
    static constexpr const char* OVER = "sys_over";
    static constexpr const char* EVERY_OVER = "over by any way";
    static constexpr const char* ABOVE = "above";
    Expected<void> may_have_key(const ee::RelDecl& r, const std::string& file) const;
    Expected<void> make_key(size_t relation);
    // Circles through a negation.
    // From two on, which circles there are in the circuit does not depend on the number: no budget makes a rule refused that is there.
    static constexpr size_t ROUNDS = 4, LEAST_ROUNDS = 2, MOST_ROUNDS = 256;
    bool circular(size_t relation) const noexcept { return user_.rels[relation].circular; }
    static Expected<void> may_be_circular(const ee::RelDecl& r, const std::string& file);
    static Expected<void> may_keep_best(const ee::RelDecl& r, const std::string& file);
    Expected<void> make_circular(size_t relation);
    size_t in_round(size_t relation, size_t at, bool may) const;
    // Rounds as they have to be: by the rules, with one that comes, and by the budgets, `coming` as in set_levels().
    Expected<void> regroup(const Kept* rule = nullptr, bool coming = false);
    Expected<void> have_rounds(size_t relation, size_t n);
    bool decided(size_t relation) const;
    Expected<void> key_rules(size_t relation, int weight);
    Expected<void> over_rules(int weight);
    void set_stage(size_t relation, size_t stage);
    void set_phase(size_t relation, std::optional<size_t> phase);
    Expected<std::pair<size_t, size_t>> sides(size_t state, size_t phase);
    Expected<void> side_rules(size_t state, size_t phase, int weight);
    Expected<void> later_sides(std::optional<size_t> state, size_t phase, int weight);
    Expected<void> wish_rules(size_t state, size_t phase, int weight);
    std::vector<size_t> widened_by(const Kept& rule) const;
    std::vector<size_t> narrowed_at(size_t head) const;
    Expected<void> have_sides(const std::vector<size_t>& relations, bool two);
    Expected<void> may_have_sides(const ee::Rule& rule, const std::string& where, const std::vector<size_t>& widened) const;
    void mark_sides(std::vector<ee::Literal>& body, bool may) const;
    void mark_sides(ee::Expr& e, bool may) const;
    void all_certain(ee::Rule& rule) const;
    const uint64_t* rule_of(uint64_t number) const noexcept
    {
        const uint64_t* const is = ours_.get(number);
        return is ? is : asks_of_.get(number);
    }
    Expected<void> translate(std::vector<ee::Literal>& body, size_t phase);
    Expected<void> translate(ee::Expr& e, size_t phase);

    // Relations on demand: a rule in the terms of the circuit, once for each form of its head, with those that ask.
    bool on_demand(size_t relation) const noexcept { return user_.rels[relation].demand; }
    bool rewritten(const ee::Rule& rule) const;
    Expected<FormAt> form(const Form& f);
    Expected<OnDemand> in_form(const ee::Rule& rule, size_t phase, const std::optional<Form>& f);
    Expected<void> enter(const ee::Rule& rule, size_t phase, const std::string& file, uint64_t id, int weight, const std::optional<Form>& only,
                         First& first, std::vector<Entered>* in = nullptr, bool moves = false);
    Expected<void> fill_forms(const ee::Rule* coming, const Kept* as, uint64_t id, First& first, std::vector<Entered>& in);
    Expected<void> take_out(std::vector<Entered>& in);
    Marks marks_with(const Kept& rule);
    Marks marks_without(size_t head);
    std::vector<uint64_t> turned_by(const Marks& marks) const;
    void swap_marks(Marks& marks);
    Expected<void> turn_to(Marks& marks);
    void unmake();
    Expected<void> may_ask();
    Expected<void> supposing(size_t relation, std::span<const std::optional<Word>> cells, const std::function<Expected<void>(size_t inner)>& fn);
    Expected<std::string> label_of(uint64_t rule) const;
    std::string standing(Word of, Word other) const;
    Expected<void> rivals(Explanation& to, size_t node, Word label, bool only_in_the_way);
    Expected<Explanation> with_rivals(Explanation of, const WhyLimits& limits);
    Expected<void> candidates(Explanation& to, size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits, bool& certain);
    Expected<Explanation> not_there(size_t relation, const std::vector<size_t>& inner, std::span<const std::optional<Word>> cells, const WhyLimits& limits);

    // A rule that is kept, all its times, in or out of the circuit.
    Expected<void> put(uint64_t id, int weight);
    // `answered(..) :-` its body, for each event of its own that somebody asks about.
    Expected<void> answers(const ee::Rule& rule, size_t phase, const std::string& file, std::optional<size_t> only, int weight);
    Expected<void> unanswered(size_t event, size_t phase, int weight);
    Expected<Row> described(uint64_t id, const Kept& rule);
    uint32_t file_id(const std::string& file);
    // A rule that is there more than once is told by the place that comes first, and by one from outside before that of a text: so whose it is does not
    // rest on who gave it first.
    std::vector<Where> places(const Kept& rule) const;
    Where where(const Kept& rule) const;
    const std::string& file_of(const Kept& rule) const { return files_[where(rule).file]; }
    Expected<void> set_places(uint64_t id, std::vector<Where> all);
    std::string place(const Kept& rule) const;
    // Where the texts are that are not in memory, by our numbers. What an operation reads it has till its end, so what it did can be
    // taken back without reading.
    using Texts = std::function<Expected<std::string>(uint64_t number)>;
    Texts texts_;
    mutable std::unordered_map<uint64_t, std::string> near_;
    mutable bool unread_{};                             // one could not be read, and what was done since the operation began stands
    unsigned operations_{};
    struct Operation;
    Expected<std::string> bytes(uint64_t id, const Kept& rule) const;
    // As it was read.
    Expected<ee::Rule> read(uint64_t id, const Kept& rule) const;
    // That the texts of these are at hand, before anything is another.
    Expected<void> ready(std::span<const uint64_t> ids) const;

    // The relation's note, if it deserves one, at a rule that fills or reads it.
    void note(size_t relation, bool filled, const std::string& place, std::vector<Note>& out) const;
    void suspect(size_t relation);

    // The checks, in the user's terms.
    Expected<Looked> look_at(const ee::Rule& rule, const std::string& file) const;
    bool momentary(size_t relation) const noexcept;
    bool momentary(const Kept& rule, const std::set<size_t>& but = {}) const;
    Expected<void> may_last(size_t relation, const std::string& why) const;
    void lasts(std::vector<size_t> relations);
    void settle(size_t relation);
    bool stands(size_t relation) const;
    std::set<size_t> lasting_by(size_t relation) const;

    bool is_fact(const ee::Rule& rule) const;
    Expected<std::pair<size_t, Row>> row_of(const ee::Rule& fact, const std::string& file);
    Expected<void> fact(const ee::Rule& rule, const std::string& file, int weight);
    Expected<Word> constant(const ee::Expr& e, const std::string& file);

    Expected<void> feed(int64_t time);
    Expected<bool> see(size_t inner, const Watch& w);
    Expected<void> make(int64_t time);
    void remember(const Waited& waited);
    void recall();
    void say(Said s);
    Expected<void> change_row(size_t relation, std::span<const Word> row, int weight);
    void change_state(size_t relation, const Row& row, bool on);
    void remember_pending(size_t relation, const Row& row);
    Expected<void> give_again(const std::vector<Said>& said, const std::vector<Word>& rows);
    Expected<void> take_all_back();
    Expected<void> go_back();
    bool tells() const noexcept { return log_ && !part_ && !taking_back_; }
    // A rule that there is now, in what the machine knows by relations.
    void enlist(uint64_t id, const Kept& rule, std::string product);
    void delist(uint64_t id, const Kept& rule);
    Expected<void> may_change() const;
    static bool is_beside(const std::string& name);
    Expected<std::unique_ptr<Machine>> blank() const;
    Expected<std::string> circle(ee::Rule rule, const std::string& file) const;
    Expected<std::vector<Note>> add_rule(ee::Rule rule, const std::string& file);
    Expected<void> remove_rule(ee::Rule rule, const std::string& file, bool own = false);
    void keep_journal();
    void to_history(std::optional<int64_t> before, bool touched);
    void trim();
    void set_timer(const Timer& t, bool on);
    size_t steps_made() const noexcept { return forgotten_ + past_.size(); }
    bool compared(size_t relation) const;
    void words(const std::function<void(std::span<const Word>)>& mark) const;
    Diagnosis in_terms(const Diagnosis& of) const;
    void collect();
    // What sys_trace asks for of the step (docs/deem-traces-design.md, 2).
    static constexpr const char* TRACE = "sys_trace";
    static constexpr const char* SUPPOSE = "sys_suppose";
    static constexpr const char* TEXTS = "sys_program";
    static constexpr const char* BUDGETS = "sys_budget";
    static constexpr std::string_view TOLD[] = {"sys_step", "sys_end", "sys_supposing", "sys_supposed", "sys_refused", "sys_noted"};      // sys_would has rows by rules too
    struct Parts {
        size_t relation;
        Row row;
        bool open;
    };
    std::optional<Parts> parts_of(Word fact) const;
    bool is_would(size_t relation) const noexcept;
    Expected<void> one_step(int64_t time);
    Expected<void> suppose_asked();
    // The program as sys_program and sys_budget will have it in the step that begins.
    Waited texts_waiting() const;
    Expected<void> rewrite();
    Expected<void> change_texts();
    Expected<void> change_budgets();
    // Why there can be no budget for it, or nothing.
    static std::string no_budget(const std::string& name, const ee::RelDecl* of);
    // The budget that holds: the least by rows, or the program's own. `coming`: by the rows that the step that begins will have.
    Expected<void> set_levels(size_t relation, bool coming);
    std::optional<size_t> levels_of(size_t relation, bool coming);
    static std::string no_levels(const ee::RelDecl& of, int64_t levels);
    // Rows that were to be better than what they rest on, and the like: events of the next step.
    Expected<void> tell_left_out();
    // A row that was wished for and is not to be, and why, or what is odd about it: an event of the step.
    Expected<std::pair<size_t, Row>> say_of(size_t relation, const Row& row, size_t event, const std::string& what);
    Expected<std::vector<Note>> put_text(const std::string& name, std::string_view text);
    Expected<void> take_text(const std::string& name, std::string_view text);
    Expected<ee::Program> read_text(const std::string& name, std::string_view text) const;
    // What was given last is taken back, till so much of it is left.
    Expected<void> undo(size_t left);
public:
    // How many rows of the program's relations came or went in the last step. It is told by the state and by what was given, however the circuit
    // came by them, and is what `sys_suppose` counts. Relations on demand are not in it: which of their rows are made depends on how they are asked.
    uint64_t moves() const;
private:
    static constexpr int64_t STEP_WORK = 10;            // of a supposed step, beside its rows
    static constexpr int64_t MOST_WORK = int64_t{1} << 40;
    Expected<const char*> supposed_steps(Word id, std::span<const Word> facts, int64_t work, std::vector<Row>& would);
    struct Tracing;
    Expected<void> trace();
    Expected<void> trace(Tracing& t, Word fact, int64_t work);
    using Go = std::function<Expected<void>(size_t relation, size_t inner, std::span<const std::optional<Word>> cells, std::span<const std::optional<Word>> within)>;
    Expected<void> trace_labels(Tracing& t, size_t relation, const Reason& of, const Go& go);
    struct Rooted {
        bool there{};
        size_t relation{};                              // of an open state maybe what may be so of it
        std::optional<size_t> inner{};                  // where the circuit has the row, if a rule may have made it in this step
    };
    Rooted root_of(size_t relation, std::span<const Word> row) const;
    bool past_rules(size_t relation) const;
    std::optional<size_t> open_of(size_t relation) const noexcept;
    bool in_gap(size_t relation, std::span<const std::optional<Word>> cells, size_t phase) const;
    bool moved(size_t relation, std::span<const std::optional<Word>> cells) const;
    std::optional<size_t> first_of(size_t relation, std::span<const Word> row, std::optional<size_t> found, Tracing& t) const;
    Expected<Word> fact_of(size_t relation, std::span<const std::optional<Word>> cells);
    std::strong_ordering compare(const std::string& type, ee::Kind kind, Word a, Word b) const;
    int seat(size_t relation, std::map<size_t, int>& known) const;
    // What a phase did, once it is done, for those after it now, and for the others with the next step.
    Expected<void> reflect(size_t phase);
    Expected<void> show(size_t relation, size_t to, size_t of);
    size_t last_seen(size_t relation) const;
    bool there_after(const Known& k, const Row& row) const;
    // `from`: for each node of what is returned the one of `of` that it is.
    Explanation in_terms(const Explanation& of, std::vector<size_t>* from = nullptr) const;
};

// The declarations, phases, budgets and rules of many machines, once: a machine that does not change any more. Its machines may be
// in threads of their own, and hold it.
class MachineType {
public:
    // Of a machine that stands alone, before its first step and with no row given: CONFLICT for another. One that is kept elsewhere may be made
    // a type when it is opened, and is not kept further.
    static Expected<std::shared_ptr<const MachineType>> make(std::unique_ptr<Machine> of);
    const Machine& machine() const noexcept { return *machine_; }
    // Of all that is in it, with its numbers: two types of one name are the same. Made at the first call.
    const Name& name() const;

private:
    mutable std::once_flag named_;
    mutable Name name_{};
    explicit MachineType(std::unique_ptr<Machine> of) noexcept: machine_(std::move(of)) {}
    std::unique_ptr<Machine> machine_;
};

}
