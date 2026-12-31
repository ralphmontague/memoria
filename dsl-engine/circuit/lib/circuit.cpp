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

#include <memoria/circuit/circuit.hpp>

#include "edges.hpp"
#include "sums.hpp"
#include "pattern.hpp"
#include "levels.hpp"
#include "ranks.hpp"
#include "search.hpp"
#include "rows.hpp"

#include <memoria/ee/chance.hpp>
#include <memoria/ee/over.hpp>
#include <memoria/ee/packed.hpp>

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace memoria::circuit {

using ee::OverHashMap;
using ee::OverHashSet;
using ee::OverMap;
using ee::OverVector;
using flow::Arrangement;
using flow::Op;
using flow::SelectOp;

namespace {

using Places = std::vector<uint32_t>;

Places range(size_t from, size_t to)
{
    Places p(to - from);
    std::iota(p.begin(), p.end(), uint32_t(from));
    return p;
}

void add(Places& to, const Places& more) { to.insert(to.end(), more.begin(), more.end()); }

// A select that keeps the rows equal in each pair of columns, and puts out `out`.
Expected<flow::lw::WritCtr> describe_equal(size_t columns, std::span<const std::pair<uint32_t, uint32_t>> equal,
                                           std::span<const uint32_t> out)
{
    std::vector<SelectOp> code;
    std::optional<uint32_t> keep;
    for (const auto& [a, b]: equal) {
        code.push_back({Op::eq, a, b});
        const auto r = uint32_t(columns + code.size() - 1);
        if (keep) {
            code.push_back({Op::band, *keep, r});
            keep = r + 1;
        }
        else {
            keep = r;
        }
    }
    return flow::describe_select(columns, {}, code, keep, out);
}

}

// What rules make of the circuit and what steps do to it are apart: `Rel` is what a relation is, `RelHas` its rows and what waits for it, and
// so it is with the others. A circuit may stand on another, which it does not change (docs/datalog-memory-design.md, 5): all
// here is that one's till it is changed.
struct Circuit::Impl {
    // The tokens that wait for a relation by the same columns of it, whatever the pattern:
    // key, pattern, b, the token's other values. One table for each width of tokens.
    struct Reading {
        size_t relation;
        Places key;                     // the relation's columns, in their order
        size_t width;
        size_t order;                   // the relation's, that begins with them
        std::vector<size_t> patterns;
        bool constants{};               // some of them have: there is another way than by the key
    };
    struct ReadHas {
        Arrangement waiting;
        Rows held;                      // tokens of this step, till the relation is complete

        static ReadHas on(const ReadHas& base) { return {Arrangement::on(base.waiting), Rows(base.held.columns())}; }
    };

    struct Rel {
        Relation is;
        std::vector<Places> orders;     // of its columns, that its rows are kept in; the first: as declared
        std::vector<size_t> readings, keyless, absences;
        std::vector<size_t> asked_by;   // aggregates, whose groups they are
        std::optional<Cut> cut{};       // what it is of its relation
        std::optional<size_t> found_for{}, values_of{};         // the aggregate whose rows, whose values they are
        std::optional<size_t> bare_for{};                       // the pick whose groups they are, without what each is drawn by
        std::optional<size_t> grouped_for{}, groups_of{};       // the grouping whose rows, whose groups' they are
        std::optional<size_t> id;       // among those of `outside`; none: made here, for an absence or an aggregate
        size_t stage{};                 // turns are taken by it first
        std::optional<size_t> budget{}; // of a recursion with it, in levels a step
        bool asks{};                    // read by a negation or an aggregate only: it waits for what is finished
        size_t node{};                  // among `ranks`
        ee::OverIds rules{};            // those with it as their head, by number

        // Recursion (docs/datalog-recursion-design.md).
        std::optional<size_t> leveled{};                // its rows with levels, if it ever was in a group
        bool recursive{};                               // it is in one now: its rules make `leveled`
        // Of a relation with levels:
        std::optional<size_t> plain{};                  // whose rows they are
        size_t group{};

        static Rel on(const Rel& base)
        {
            Rel r{.is = base.is, .orders = base.orders, .readings = base.readings, .keyless = base.keyless, .absences = base.absences,
                  .asked_by = base.asked_by, .cut = base.cut, .found_for = base.found_for, .values_of = base.values_of, .bare_for = base.bare_for,
                  .grouped_for = base.grouped_for, .groups_of = base.groups_of, .id = base.id, .stage = base.stage, .budget = base.budget,
                  .asks = base.asks, .node = base.node, .rules = ee::OverIds::on(base.rules), .leveled = base.leveled,
                  .recursive = base.recursive, .plain = base.plain, .group = base.group};
            return r;
        }
    };
    struct RelHas {
        struct Order {
            Arrangement rows;
            uint64_t since{};           // the `tick` it was made at
        };
        std::vector<Order> orders;      // as Rel's
        Arrangement counts;
        Rows change;                    // of the counts, in this step
        Rows delta;                     // of the set, in the last step
        std::optional<size_t> queued{}; // the rank it waits for its turn at
        bool turns{};                   // `delta` is of more than one, and not summed up
        std::optional<Arrangement> given{};             // the facts given, if it has or had rules
        std::map<Word, Rows> agenda{};                  // with levels: by them, rows to look at then

        static RelHas on(const RelHas& base)
        {
            RelHas h{.orders = {}, .counts = Arrangement::on(base.counts), .change = Rows(base.change.columns()), .delta = Rows(base.delta.columns())};
            for (const Order& o: base.orders) {
                h.orders.push_back({Arrangement::on(o.rows)});
            }
            if (base.given) {
                h.given = Arrangement::on(*base.given);
            }
            return h;
        }
    };

    void asks(size_t relation)
    {
        rels.change(relation).asks = true;
        asking_nodes.insert(rels[relation].node);
    }

    // The first budget: a negation that asks a whole row had no copy of its relation, and gets one.
    // Both forms' edges change in one step, as when relations are grouped.
    Expected<void> ask_copies()
    {
        budgets = true;
        std::vector<std::pair<uint64_t, size_t>> rules;        // that end with this head
        edges.each([&](const Edges::Edge& e) {
            const Pattern& p = patterns[e.pattern].is;
            if (p.kind == Pattern::head && rels[p.relation].asked_by.empty()) {
                rules.emplace_back(e.to, rels[p.relation].plain.value_or(p.relation));
            }
        });
        std::ranges::sort(rules);
        for (const auto& [number, head]: rules) {
            auto steps = steps_of(number);
            const auto bare = [&](const PlanStep& s) { return s.pattern.kind == Pattern::absent && !rels[s.pattern.relation].cut; };
            if (std::ranges::none_of(steps, bare)) {
                continue;
            }
            const auto times = int(edges.at(number)->rules);
            const auto old = form(steps, head);
            for (auto& s: steps) {
                if (bare(s)) {
                    Cut c{s.pattern.relation, {}, s.pattern.columns.size()};
                    for (uint32_t i = 0; i < c.width; i++) {
                        c.columns.push_back({Column::fresh, i});
                    }
                    LOGOS_TRY(s.pattern.relation, cut(c, times));
                }
            }
            const auto now = form(std::move(steps), head);
            uses(now, body_of(head), times);
            uses(old, body_of(head), -times);
            LOGOS_TRY(const auto in, change_edges(now, times, number));
            LOGOS_TRY(const auto out, change_edges(old, -times));
            (void)in;
            (void)out;
        }
        return {};
    }

    // One level more, if the recursion's budget has it.
    bool spend(size_t group)
    {
        std::optional<size_t> budget;
        for (const size_t m: groups[group].members) {
            if (!rels[*rels[m].plain].recursive) {
                return true;                // it is in no recursion any more: the rows that it had by level go
            }
            if (const auto b = rels[*rels[m].plain].budget; b && (!budget || *b < *budget)) {
                budget = b;
            }
        }
        if (!budget) {
            return true;
        }
        GroupHas& g = group_has.change(group);
        if (g.levels == *budget) {
            return false;
        }
        if (g.levels++ == 0) {
            budgeted.push_back(group);
        }
        return true;
    }

    void finish(const std::vector<size_t>& members)
    {
        if (!tails.empty() && std::erase_if(tails, [&](size_t l) { return std::ranges::contains(members, l); })) {
            mark();
        }
    }

    // The nodes that a node which is in `to` leads to, by all that reads it. What was decided is read as finished.
    template <typename On>
    void lead(std::vector<size_t> from, std::set<size_t>& to, On&& on) const
    {
        while (!from.empty()) {
            const size_t n = from.back();
            from.pop_back();
            if (decided.contains(n) || !on(n)) {
                continue;
            }
            for (const auto& [by, times]: ranks.read_by(n)) {
                if (to.insert(by).second) {
                    from.push_back(by);
                }
            }
        }
    }

    // What rests on a recursion that was cut and has lost something since it was finished: rows of it may go yet.
    const std::set<size_t>& shaky() const
    {
        const auto look = [&] {
            std::vector<size_t> from;
            for (const size_t l: tails) {
                if (std::ranges::any_of(groups[rels[l].group].members, [&](size_t m) { return lost.contains(m); })) {
                    from.push_back(rels[l].node);
                }
            }
            std::set<size_t> nodes(from.begin(), from.end());
            lead(std::move(from), nodes, [](size_t) { return true; });
            return nodes;
        };
        if (!shaky_) {
            shaky_ = look();
        }
#ifndef NDEBUG
        else if (*shaky_ != look()) {
            panic("a circuit: what may lose rows is not what it was, and nobody has said so");
        }
#endif
        return *shaky_;
    }

    // What the cut recursions leave unfinished, and what waits for it; the changes put off are looked at again.
    void mark()
    {
        open.clear();
        waits.clear();
        shaky_.reset();
        std::vector<size_t> todo, asking;
        for (const size_t l: tails) {
            if (open.insert(rels[l].node).second) {
                todo.push_back(rels[l].node);
            }
        }
        lead(std::move(todo), open, [&](size_t n) {
            const bool asks = asking_nodes.contains(n);
            if (asks) {
                asking.push_back(n);
            }
            return !asks;
        });
        lead(std::move(asking), waits, [](size_t) { return true; });
        for (const size_t r: std::exchange(put_off, {})) {
            wake(r);
        }
    }

    // Relations with levels that have their turns together, level by level: those that read each
    // other, or one that did.
    struct Group {
        size_t node;
        std::vector<size_t> members;
        OverMap<std::pair<size_t, size_t>, uint64_t> uses{};    // by its rules: head, read, times
        bool looser{};                  // one of the uses is gone
        int8_t best{};                  // what some of them keep: Relation::best. Their levels are of its numbers then

        static Group on(const Group& base) { return {base.node, base.members, decltype(uses)::on(base.uses), base.looser, base.best}; }
    };
    struct GroupHas {
        uint64_t rounds{};              // since somebody asked, if they are watched
        uint64_t levels{};              // of this step, if it has a budget
        uint64_t taken{};               // of this step, if they have a limit
    };

    // An aggregate (section 5). The groups asked for, a set; the rows found for them, which
    // are counted and kept nowhere but in `table`; the values, a set that the rules match.
    struct Agg {
        std::shared_ptr<const Aggregate> is;
        ee::Rule rule;                  // with the relations' ids
        size_t asked, found, values;
        std::optional<size_t> bare{};   // of a pick
    };
    struct AggHas {
        Arrangement table;              // (group, part) of a Total, or the rows found
        Rows change;                    // of the rows found, in this step
        Rows touched;                   // the groups asked for, or no more, since the last turn
        Sums sums{};                    // of a pick's table

        static AggHas on(const AggHas& base) { return {Arrangement::on(base.table), Rows(base.change.columns()), Rows(base.touched.columns())}; }
    };

    // A grouping from outside: the sums of its parts, by group, and of each extreme its values.
    struct Grp {
        Grouping is;
        size_t found, values;
    };
    struct GrpHas {
        Arrangement table;              // (group, which, part)
        std::vector<Arrangement> extremes;      // (group, value)
        Rows change;                    // of the rows found, in this step
        Rows touched;                   // groups to be asked, though none of their rows changed

        static GrpHas on(const GrpHas& base)
        {
            GrpHas h{Arrangement::on(base.table), {}, Rows(base.change.columns()), Rows(base.touched.columns())};
            for (const auto& e: base.extremes) {
                h.extremes.push_back(Arrangement::on(e));
            }
            return h;
        }
    };

    struct Pat {
        Pattern is;
        size_t reading{}, order{};
        uint64_t edges{};
        Places wait{};                  // of (pattern, b, values), a waiting row's columns
        Places place{};                 // of each value, among the key and the others of a waiting row
        ee::OverFlat<uint64_t> kids{};                  // b: its edges of this pattern

        // By the constants (section 4, "The other way round"); made when first taken.
        bool by_consts{};               // its edges are in net_by_consts
        std::optional<size_t> exact{};  // the relation's order that begins with key and constants

        static Pat on(const Pat& base)
        {
            return {base.is, base.reading, base.order, base.edges, base.wait, base.place, decltype(kids)::on(base.kids), base.by_consts, base.exact};
        }
    };
    struct PatHas {
        explicit PatHas(const Pattern& p): held(2 + p.width), new_edges(2 + p.edge_consts()), new_kids(1), passing(2 + p.width) {}

        Rows held;                      // without a key: (pattern, b, values)
        Rows new_edges;                 // b, constants, b'
        Rows new_kids;                  // b
        Rows passing;                   // an absence's tokens (pattern, b, values): on, unless a fact is there

        static PatHas on(const PatHas& base)
        {
            PatHas h(Pattern{});
            h.held = Rows(base.held.columns());
            h.new_edges = Rows(base.new_edges.columns());
            h.passing = Rows(base.passing.columns());
            return h;
        }
    };

    // ---- Nodes: what runs, and holds what it works with while it does. Each is made at its first use.

    struct PatNodes {
        NodePtr to_wait, kid_tokens, kid_wait;
        NodePtr met, met_net;           // what a join by the key gave: to (pattern, b, constants, values)
        NodePtr facts, facts_net, facts_tokens;         // without a key
        NodePtr edge_tokens, edge_facts, edge_out;      // an edge that comes or goes
        NodePtr token_net;
        NodePtr pass_net, pass_edges;
        NodePtr exact_facts, exact_out, held_net;       // tokens and edges to the facts
        NodePtr far, far_waiting, far_net, far_tokens;  // facts to the edges

        // What it computes with (b', values, other constants): a node, or a function where
        // words do not do; neither if there is nothing.
        NodePtr code;
        std::optional<Function> function;
        bool coded{};
        // The same of a head, b' before it; made when first watched.
        NodePtr named_code;
        std::optional<Function> named_function;
    };
    struct ReadNodes { NodePtr facts, tokens; };        // the joins of changed facts and of changed tokens
    struct LevelNodes { NodePtr derivations, there, drop, best; };
    struct AggNodes { NodePtr before, there, parts, extreme; };
    struct GrpNodes {
        NodePtr before, parts;
        std::vector<NodePtr> extreme;
    };
    // All that a circuit needs, whichever of the relations and the patterns is whose.
    struct Crew {
        Runner::Common common;
        Regexes regexes;
        std::vector<NodePtr> token_kids;                // by the tokens' width
        std::vector<NodePtr> unnamed, unleveled;        // by columns: a row without its rule, without its level
        std::vector<std::unique_ptr<PatNodes>> patterns;
        std::vector<std::unique_ptr<ReadNodes>> readings;
        std::vector<std::unique_ptr<AggNodes>> aggs;
        std::vector<std::unique_ptr<GrpNodes>> grps;
        std::unordered_map<size_t, LevelNodes> levels;                  // by relation
        std::unordered_map<size_t, std::vector<NodePtr>> permutes;      // likewise, and by order
    };
    Crew crew;                      // its own: all of it, or that of what the base does not have
    std::unique_ptr<Crew> lent;     // the base's, while something runs

    template <typename T>
    static T& made(std::vector<std::unique_ptr<T>>& of, size_t i)
    {
        if (of.size() <= i) [[unlikely]] {
            of.resize(i + 1);
        }
        if (!of[i]) [[unlikely]] {
            of[i] = std::make_unique<T>();
        }
        return *of[i];
    }
    template <typename T>
    T& nodes_of(std::vector<std::unique_ptr<T>> Crew::* of, size_t i, size_t below)
    {
        return i >= below ? made(crew.*of, i - below) : made((*lent).*of, i);
    }
    PatNodes& nodes(size_t pattern) { return nodes_of(&Crew::patterns, pattern, patterns.below()); }
    ReadNodes& read_nodes(size_t reading) { return nodes_of(&Crew::readings, reading, readings.below()); }
    AggNodes& agg_nodes(size_t agg) { return nodes_of(&Crew::aggs, agg, aggs.below()); }
    GrpNodes& grp_nodes(size_t grp) { return nodes_of(&Crew::grps, grp, grps.below()); }
    LevelNodes& level_nodes(size_t relation) { return (relation < rels.below() ? *lent : crew).levels[relation]; }
    // Those that do for any circuit.
    Crew& any() noexcept { return lent ? *lent : crew; }

    // ---- One that stands on another (docs/datalog-memory-design.md, 4 to 6)

    const Impl* base{};
    bool began{true};               // false: what follows from the base's rules alone comes with the first step
    bool stepped{};
    // Of one that others stand on:
    bool frozen{};
    bool waited{};                  // something waited for the first step
    std::map<size_t, Rows> first;   // by pattern: the edges from the root that something follows from at once
    std::vector<size_t> stocked;    // the relations with rows
    mutable std::mutex lending;
    mutable std::vector<std::unique_ptr<Crew>> idle;

    // The base's nodes for as long as something runs: those that nobody has, or new ones. A step has them from its beginning to its end.
    void borrow()
    {
        if (!base || lent) {
            return;
        }
        {
            const std::lock_guard lock(base->lending);
            if (!base->idle.empty()) {
                lent = std::move(base->idle.back());
                base->idle.pop_back();
            }
        }
        if (!lent) {
            lent = std::make_unique<Crew>();
        }
        run.lent = &lent->common;
        world.lent = &lent->regexes;
    }
    void give_back()
    {
        if (lent) {
            run.lent = nullptr;
            world.lent = nullptr;
            const std::lock_guard lock(base->lending);
            base->idle.push_back(std::move(lent));
        }
    }
    struct Lease {
        explicit Lease(Impl& c): of(c.lent ? nullptr : &c) { c.borrow(); }
        ~Lease()
        {
            if (of) {
                of->give_back();
            }
        }
        Lease(const Lease&) = delete;
        Impl* of;
    };

    explicit Impl(const Impl& b):
        base(&b), began(!b.waited), options(b.options),
        world{.symbols = flow::Symbols::on(b.world.symbols), .records = Records::on(b.world.records),
              .outside = OverVector<OutsideFunction>::on(b.world.outside)}
    {
        const auto on = [](auto& mine, const auto& its) { mine = std::remove_cvref_t<decltype(its)>::on(its); };
        on(rels, b.rels);
        on(has, b.has);
        on(outside, b.outside);
        on(ranks, b.ranks);
        on(readings, b.readings);
        on(read_has, b.read_has);
        on(patterns, b.patterns);
        on(pat_has, b.pat_has);
        on(pattern_of, b.pattern_of);
        on(edges, b.edges);
        on(groups, b.groups);
        on(group_has, b.group_has);
        on(negative, b.negative);
        on(cut_of, b.cut_of);
        on(agg_of, b.agg_of);
        on(aggs, b.aggs);
        on(agg_has, b.agg_has);
        on(grps, b.grps);
        on(grp_has, b.grp_has);
        on(tokens_, b.tokens_);
        on(net_, b.net_);
        on(net_by_consts_, b.net_by_consts_);
        on(kids_.emplace(table(2)), *b.kids_);
        on(with_node, b.with_node);
        on(asking_nodes, b.asking_nodes);
        on(decided, b.decided);
        on(keys, b.keys);
        last_b = b.last_b;
        free_nodes = b.free_nodes;
        free_groups = b.free_groups;
        budgets = b.budgets;
        watch_next = b.watch_next;
        trusted = b.trusted;
        reviving = b.reviving;
    }

    Expected<void> freeze()
    {
        if (base || frozen || stepped || !ok || logging || !layers.empty() || expected || !held.empty()) {
            return make_error(ErrorCode::CONFLICT, "a circuit that others are to stand on has made no step, and stands on none itself");
        }
        for (const auto& [rank, r]: queue) {
            LOGOS_TRY(auto change, copy_of(has[r].change));
            LOGOS_TRY(change, run.sort(std::move(change)));
            if (!change.empty() && !rels[r].rules.empty()) {
                return make_error(ErrorCode::CONFLICT, "facts were given to {}, which rules fill: they are for the circuits that stand on this one",
                                  name(r));
            }
        }
        LOGOS_TRY(waited, something_waits());
        ok = false;
        for (const auto& [rank, r]: std::exchange(queue, {})) {
            RelHas& h = has.change(r);
            h.queued.reset();
            LOGOS_TRY(const auto change, run.sort(std::exchange(h.change, Rows(h.change.columns()))));
            LOGOS_TRY(const auto rows, run.distinct(change, h.counts));
            LOGOS_TRY_VOID(add_to(h.counts, change));
            LOGOS_TRY_VOID(add_to(h.orders[0].rows, rows));
            for (size_t i = 1; i < h.orders.size(); i++) {
                LOGOS_TRY(const auto o, in_order(r, i, rows));
                LOGOS_TRY_VOID(add_to(h.orders[i].rows, o));
            }
            if (!rows.empty()) {
                stocked.push_back(r);
            }
        }
        // By their constants too, all that have some: one that wanted them later would make a copy of all.
        for (size_t p = 0; p < patterns.size(); p++) {
            if (patterns[p].is.reads() && patterns[p].is.consts > 0) {
                patterns.change(p).by_consts = true;
            }
        }
        for (const size_t id: std::exchange(new_edges, {})) {
            PatHas& h = pat_has.change(id);
            LOGOS_TRY(const auto kid_rows, run.sort(std::exchange(h.new_kids, Rows(1))));
            LOGOS_TRY(const auto rows, run.sort(std::exchange(h.new_edges, Rows(h.new_edges.columns()))));
            LOGOS_TRY_VOID(enter_net(id, rows, kid_rows));
            const Pattern& p = patterns[id].is;
            if (p.kind == Pattern::match && !std::ranges::contains(stocked, p.relation)) {
                continue;                           // it finds nothing till somebody gives something
            }
            Rows root(rows.columns());
            for (const auto& f: rows.frames()) {
                const BatchView v = f.view();
                const size_t n = size_t(std::upper_bound(v.column(0), v.column(0) + v.rows(), Word(0)) - v.column(0));
                LOGOS_TRY_VOID(root.append(v, 0, n));
            }
            if (!root.empty()) {
                first.emplace(id, std::move(root));
            }
        }
        // One run a table, for all that will meet it.
        Expected<void> st{};
        const auto settle = [&](Arrangement& a) { st = st ? a.settle() : std::move(st); };
        kids();
        for (auto* tables: {&tokens_, &net_, &net_by_consts_}) {
            tables->each_own([&](size_t, Arrangement& a) { settle(a); });
        }
        settle(*kids_);
        for (const size_t r: stocked) {
            RelHas& h = has.change(r);
            settle(h.counts);
            for (auto& o: h.orders) {
                settle(o.rows);
            }
        }
        LOGOS_TRY_VOID(std::move(st));
        went = {};
        renumbered.clear();
        crew = {};
        run.own = {};
        world.regexes.clear();
        ok = frozen = true;
        return {};
    }

    Impl(std::vector<Relation> relations, const Options& o): options(o)
    {
        for (auto& r: relations) {
            add_relation(std::move(r), outside.size());
        }
        // The empty token, where every rule begins.
        const Word root[1] = {0};
        Rows r(1);
        if (ok) {
            check(r.append(root, 1));
        }
        check(add_to(At{At::tokens, 0}, r));
    }

    // Making an empty table fails only without memory: kept till the first step says so.
    void check(Expected<void> r)
    {
        if (!r) {
            ok = false;
        }
    }
    Arrangement table(size_t columns)
    {
        auto a = Arrangement::make(columns);
        if (!a) {
            std::terminate();           // out of memory for a table's first frame
        }
        return std::move(*a);
    }

    Options options;
    Runner run;
    World world;
    flow::Symbols& symbols{world.symbols};
    size_t sweep_at{};                              // no sweep below so many symbols and records
    OverVector<Rel> rels;
    OverVector<RelHas> has;
    const std::string& name(size_t relation) const { return rels[relation].is.name; }
    Relations outside;                              // the relations that are not the circuit's own, by their ids
    Ranks ranks;                                    // of the relations: their order in a step
    OverVector<Reading> readings;
    OverVector<ReadHas> read_has;
    OverVector<Pat> patterns;
    OverVector<PatHas> pat_has;
    OverHashMap<std::string, size_t> pattern_of;
    Edges edges;
    // The numbers that edges had, and rules by their plain steps, which go with the next step, the last at the end; and those that no rule
    // has had, for the one that got it was refused or taken back. What goes and comes before a step is no change by this: a rule that came
    // and went may have joined relations into one recursion and parted them again, and all the edges of their rules with them.
    struct Went {
        using Numbers = std::unordered_map<std::string, std::vector<uint64_t>>;
        Numbers edges, rules;
        std::unordered_set<uint64_t> never;
    };
    Went went;
    std::optional<uint64_t> had(const Went::Numbers& of, const std::string& key) const
    {
        if (const auto it = of.find(key); it != of.end()) {
            for (const uint64_t n: it->second | std::views::reverse) {
                if (!went.never.contains(n) && !edges.contains(n)) {
                    return n;
                }
            }
        }
        return {};
    }
    bool reviving{};
    uint64_t last_b{};
    OverVector<Group> groups;
    OverVector<GroupHas> group_has;
    OverMap<std::pair<size_t, size_t>, uint64_t> negative;      // nodes: reads through a negation or an aggregate
    OverHashMap<std::string, size_t> cut_of;        // the relations that absences ask
    OverHashMap<std::string, size_t> agg_of;
    OverVector<Agg> aggs;
    OverVector<AggHas> agg_has;
    OverVector<Grp> grps;
    OverVector<GrpHas> grp_has;
    std::vector<size_t> new_edges;                  // patterns that have some in this step

    OverVector<Arrangement> tokens_;                // by width: b, values
    std::vector<Rows> new_tokens;                   // changes not yet taken
    OverVector<Arrangement> net_, net_by_consts_;   // by the constants: (pattern, b, c.., b'), and
                                                    // (pattern, column constants, b, b', the others)
    std::optional<Arrangement> kids_;               // b, pattern

    std::set<std::pair<size_t, size_t>> queue;      // (stage and rank, relation)
    std::vector<size_t> circle;                     // the last rule's that was refused for one
    std::vector<size_t> free_nodes;                 // of `ranks`
    std::vector<size_t> free_groups;                // without members
    struct WithNode {
        std::optional<size_t> relation, group;      // had it when made, may have another now
    };
    OverVector<WithNode> with_node;
    std::optional<size_t> done_rank;                // of the last turn: relations up to it are as they should be
    bool ok{true};
    std::vector<size_t> reported;
    // Budgets.
    bool budgets{};                                 // somebody has asked for one
    std::set<size_t> tails;                         // relations with levels whose recursion was cut
    std::vector<size_t> budgeted, limited;          // groups with levels counted
    std::map<LeftOut, int64_t> left_out;            // by how many derivations more than before the step
    std::set<size_t> lost;                          // relations with levels that a derivation went from since they were last finished
    std::set<size_t> open, waits;                   // nodes: unfinished, and resting on what asks them
    mutable std::optional<std::set<size_t>> shaky_; // of `open`, once asked for
    OverHashSet<size_t> decided;                    // nodes of relations that are finished for whoever reads them
    OverHashSet<size_t> asking_nodes;               // of the relations with `asks`
    std::set<size_t> put_off;                       // relations whose changes wait for what they read; one may have more turns than one
    // Reflection.
    bool watching{}, watch_next{};
    std::map<size_t, Rows> gave;                    // by head: (rule, row), what is not taken yet
    std::vector<size_t> went_round;                 // groups with rounds
    StepStats stats;

    const Arrangement& at(OverVector<Arrangement>& v, size_t i, size_t extra)
    {
        while (v.size() <= i) [[unlikely]] {
            v.push_back(table(v.size() + extra));
        }
        return v[i];
    }
    const Arrangement& tokens(size_t width) { return at(tokens_, width, 1); }
    const Arrangement& net(size_t consts) { return at(net_, consts, 3); }
    const Arrangement& net_by_consts(size_t consts) { return at(net_by_consts_, consts, 3); }
    Arrangement& kids()
    {
        if (!kids_) {
            kids_ = table(2);
        }
        return *kids_;
    }
    // A relation's rows as they were declared.
    const Arrangement& rows_of(size_t relation) const { return has[relation].orders[0].rows; }

    // A long one lets the thread's others in between its frames, and ends all the same: a table has all of a batch, or none.
    Expected<void> add_to(Arrangement& a, const Rows& sorted)
    {
        for (const auto& f: sorted.frames()) {
            LOGOS_TRY_VOID(a.add(f.view(), &f == &sorted.frames().back()));
            run.took(f.view().rows());
        }
        return {};
    }

    // ---- A step's log (docs/datalog-why-design.md, 7)

    // A table by its place: it may move while a step runs.
    struct At {
        enum Kind: uint32_t { tokens, net, net_by_consts, kids, counts, given, order, group, parts, extreme, waiting,
                              change, delta, new_edges, new_kids, agenda,           // no tables: what waits, in Kept
                              stock };                                              // rows of the base's, that a first step says came
        Kind kind;
        uint32_t of{};
        uint64_t at{};                      // which of a relation's; of what waits in a recursion the level, which may be a number and its steps
    };
    Arrangement& arrangement(const At& t)
    {
        const auto by_width = [&](OverVector<Arrangement>& v, size_t extra) -> Arrangement& {
            at(v, t.of, extra);
            return v.change(t.of);
        };
        switch (t.kind) {
            case At::tokens: return by_width(tokens_, 1);
            case At::net: return by_width(net_, 3);
            case At::net_by_consts: return by_width(net_by_consts_, 3);
            case At::kids: return kids();
            case At::counts: return has.change(t.of).counts;
            case At::given: return *has.change(t.of).given;
            case At::order: return has.change(t.of).orders[t.at].rows;
            case At::group: return agg_has.change(t.of).table;
            case At::parts: return grp_has.change(t.of).table;
            case At::extreme: return grp_has.change(t.of).extremes[t.at];
            default: return read_has.change(t.of).waiting;
        }
    }

    Limits limits;
    std::optional<Diagnosis> diagnosis;
    bool logging{};
    bool supposing{};
    bool trusted{};
    std::vector<Word> log;                          // the batches added: table, rows, columns, the cells, the weights
    // What there was between the steps besides the tables.
    struct Kept {
        std::vector<Word> rows;                     // that wait, as in the log: by relation, by pattern, by relation and level
        std::vector<std::pair<size_t, Rows>> deltas;
        std::vector<size_t> queued, new_edges;
        std::set<size_t> put_off;
        std::set<size_t> tails, lost, open, waits;
        StepStats stats;
        bool begun{};                               // `deltas` are here, and not in their places
        bool began{};
    };
    std::optional<Kept> kept;
    std::vector<size_t> made_by_consts;             // patterns, in this step
    uint64_t tick{1}, from{};                       // of the steps with a log: the present one's beginning
    // The steps that can be taken back (docs/datalog-overlays-design.md, 3), the last at the end.
    struct Layer {
        std::vector<Word> log;
        Kept kept;                                  // `deltas` with `rows`; for `open` and `waits` relations, whose nodes they were
        std::vector<size_t> made_by_consts;
        Went went;
        uint64_t from;
        std::vector<Word> left;                     // the changes put off by it
    };
    std::deque<Layer> layers;
    bool history{};
    std::function<void(const std::function<void(std::span<const Word>)>&)> holder;
    // Whose turn it is.
    std::optional<size_t> turn;
    std::optional<size_t> doing, reading;           // the pattern, or the reading, that it is at

    static void pack(std::vector<Word>& to, const At& t, const Rows& rows)
    {
        for (const auto& f: rows.frames()) {
            const BatchView v = f.view();
            if (v.rows() == 0) {
                continue;
            }
            const Word head[] = {Word(t.kind) | Word(t.of) << 32, t.at, v.rows(), v.columns()};
            to.insert(to.end(), std::begin(head), std::end(head));
            for (size_t c = 0; c < v.columns(); c++) {
                to.insert(to.end(), v.column(c), v.column(c) + v.rows());
            }
            const size_t at = to.size();
            to.resize(at + v.rows());
            std::memcpy(to.data() + at, v.weights(), v.rows() * sizeof(Word));
        }
    }

    Expected<void> add_to(const At& t, const Rows& sorted)
    {
        if (sorted.empty()) {
            return {};                  // and the table is not made one's own
        }
        if (logging) {
            pack(log, t, sorted);
        }
        return add_to(arrangement(t), sorted);
    }

    // Each batch of a log: fn(table, rows, columns, cells, weights).
    template <typename Fn>
    static Expected<void> each_packed(const std::vector<Word>& log, Fn&& fn)
    {
        for (size_t at = 0; at < log.size();) {
            const At t{typename At::Kind(uint32_t(log[at])), uint32_t(log[at] >> 32), log[at + 1]};
            const size_t n = log[at + 2], columns = log[at + 3];
            const Word* cells = log.data() + at + 4;
            LOGOS_TRY_VOID(fn(t, n, columns, cells, cells + n * columns));
            at += 4 + n * (columns + 1);
        }
        return {};
    }
    template <typename Fn>
    Expected<void> each_logged(Fn&& fn) { return each_packed(log, std::forward<Fn>(fn)); }

    // The rows of a batch of a log, `sign` of each.
    Expected<void> unpack(Rows& to, size_t n, size_t columns, const Word* cells, const Word* weights, int64_t sign)
    {
        for (size_t from = 0; from < n; from += flow::FRAME_ROWS) {
            const size_t m = std::min(n - from, flow::FRAME_ROWS);
            LOGOS_TRY(auto b, flow::take_frame(columns, m));
            const flow::Frame f = b.frame();
            for (size_t c = 0; c < columns; c++) {
                std::copy_n(cells + c * n + from, m, f.column(c));
            }
            for (size_t i = 0; i < m; i++) {
                f.weights()[i] = sign * int64_t(weights[from + i]);
            }
            f.set_rows(m);
            if (to.empty() || m == flow::FRAME_ROWS) {
                to.push(std::move(b));
                continue;
            }
            LOGOS_TRY_VOID(to.append(b.view(), 0, m));
            flow::give_frame(std::move(b));
        }
        return {};
    }

    Expected<Rows> copy_of(const Rows& rows)
    {
        Rows out(rows.columns());
        for (const auto& f: rows.frames()) {
            LOGOS_TRY_VOID(out.append(f.view(), 0, f.rows()));
        }
        return out;
    }

    // What waits for the next step.
    Kept waiting_now() const
    {
        Kept k;
        const auto change = [&](size_t r) { pack(k.rows, At{At::change, uint32_t(r)}, has[r].change); };
        for (const auto& [rank, r]: queue) {
            k.queued.push_back(r);
            change(r);
        }
        k.put_off = put_off;
        for (const size_t r: put_off) {
            if (!has[r].queued) {
                change(r);
            }
        }
        k.new_edges = new_edges;
        for (const size_t p: new_edges) {
            pack(k.rows, At{At::new_edges, uint32_t(p)}, pat_has[p].new_edges);
            pack(k.rows, At{At::new_kids, uint32_t(p)}, pat_has[p].new_kids);
        }
        k.tails = tails;
        k.lost = lost;
        k.open = open;
        k.waits = waits;
        for (const size_t l: tails) {
            for (const auto& [level, rows]: has[l].agenda) {
                pack(k.rows, At{At::agenda, uint32_t(l), uint64_t(flow::int_of_word(level))}, rows);
            }
        }
        k.stats = stats;
        k.began = began;
        return k;
    }

    void keep()
    {
        kept = waiting_now();
        from = ++tick;
        logging = true;
    }

    bool keeps() const noexcept { return limits || history; }
    void hold()
    {
        if (keeps() && ok && !logging) {
            keep();
        }
    }
    Expected<void> suppose()
    {
        if (!ok || logging) {
            return make_error(ErrorCode::CONFLICT, "a supposition is made between steps, one at a time");
        }
        supposing = true;
        keep();
        return {};
    }
    Expected<void> drop()
    {
        if (logging) {
            LOGOS_TRY_VOID(undo());
            ok = true;
        }
        return ok ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "the circuit failed in an earlier step and cannot go on");
    }

    void forget_log()
    {
        logging = supposing = false;
        log.clear();
        if (log.capacity() > size_t{1} << 20) {
            log.shrink_to_fit();
        }
        kept.reset();
        made_by_consts.clear();
        tick++;
    }

    // The step that is done goes to the history.
    void to_history()
    {
        Layer l{.log = {log.begin(), log.end()}, .kept = std::move(*kept), .made_by_consts = std::move(made_by_consts), .went = std::exchange(went, {}),
                .from = from, .left = {}};
        for (const auto& [r, rows]: std::exchange(l.kept.deltas, {})) {
            pack(l.kept.rows, At{At::delta, uint32_t(r)}, rows);
        }
        l.kept.rows.shrink_to_fit();
        for (auto* nodes: {&l.kept.open, &l.kept.waits}) {
            const auto of = std::exchange(*nodes, {});
            for (size_t r = 0; !of.empty() && r < rels.size(); r++) {
                if (of.contains(rels[r].node)) {
                    nodes->insert(r);
                }
            }
        }
        for (const size_t r: put_off) {
            pack(l.left, At{At::change, uint32_t(r)}, has[r].change);
        }
        layers.push_back(std::move(l));
    }

    // What waits goes.
    void drop_waiting()
    {
        for (const auto& [rank, r]: queue) {
            has.change(r).change.clear();
            has.change(r).queued.reset();
        }
        queue.clear();
        for (const size_t r: std::exchange(put_off, {})) {
            has.change(r).change.clear();
        }
        for (const size_t p: std::exchange(new_edges, {})) {
            pat_has.change(p).new_edges.clear();
            pat_has.change(p).new_kids.clear();
        }
        for (const size_t l: std::exchange(tails, {})) {
            has.change(l).agenda.clear();
        }
        lost.clear();
    }

    // All as it was before begin(), wherever the step is.
    Expected<void> undo()
    {
        logging = false;
        run.most = std::numeric_limits<uint64_t>::max();
        const Runner::Deaf deaf(run);
        has.each_own([](size_t, RelHas& r) {
            r.change.clear();
            r.agenda.clear();
            r.queued.reset();
            r.turns = false;
        });
        read_has.each_own([](size_t, ReadHas& g) { g.held.clear(); });
        pat_has.each_own([](size_t, PatHas& p) {
            p.held.clear();
            p.passing.clear();
            p.new_edges.clear();
            p.new_kids.clear();
        });
        agg_has.each_own([](size_t, AggHas& a) {
            a.change.clear();
            a.touched.clear();
        });
        grp_has.each_own([](size_t, GrpHas& g) {
            g.change.clear();
            g.touched.clear();
        });
        for (auto& t: new_tokens) {
            t.clear();
        }
        queue.clear();
        LOGOS_TRY_VOID(take_off(log, std::move(*kept), from, made_by_consts));
        forget_log();
        return {};
    }

    // What a step did to the tables goes, and what waited for it waits again; nothing waits now.
    Expected<void> take_off(const std::vector<Word>& log, Kept k, uint64_t from, const std::vector<size_t>& by_consts)
    {
        if (k.begun) {
            for (const size_t r: std::exchange(reported, {})) {
                has.change(r).delta.clear();
            }
        }
        done_rank.reset();
        forget_watched();
        for (const size_t g: std::exchange(budgeted, {})) {
            group_has.change(g).levels = 0;
        }
        LOGOS_TRY_VOID(each_packed(log, [&](const At& t, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
            if (t.kind == At::stock || (t.kind == At::order && has[t.of].orders[t.at].since >= from)) {
                return {};
            }
            Rows rows(columns);
            LOGOS_TRY_VOID(unpack(rows, n, columns, cells, weights, -1));
            LOGOS_TRY_VOID(add_to(arrangement(t), rows));
            // An order that was made since has had all the rows of then, from the relation's first.
            for (size_t i = 1; t.kind == At::order && t.at == 0 && i < rels[t.of].orders.size(); i++) {
                if (has[t.of].orders[i].since >= from) {
                    LOGOS_TRY(const auto sorted, in_order(t.of, i, rows));
                    LOGOS_TRY_VOID(add_to(has.change(t.of).orders[i].rows, sorted));
                }
            }
            return {};
        }));
        for (const size_t p: by_consts) {
            patterns.change(p).by_consts = false;
        }
        LOGOS_TRY_VOID(wait_for(k.rows, 1));
        for (auto& [r, rows]: k.deltas) {
            has.change(r).delta = std::move(rows);
            reported.push_back(r);
        }
        new_edges = std::move(k.new_edges);
        tails = std::move(k.tails);
        lost = std::move(k.lost);
        shaky_.reset();
        open = std::move(k.open);
        waits = std::move(k.waits);
        put_off = std::move(k.put_off);
        for (const size_t r: k.queued) {
            wake(r);
        }
        stats = k.stats;
        began = k.began;
        return {};
    }

    // Rows that wait, back in their places.
    Expected<void> wait_for(const std::vector<Word>& packed, int64_t sign)
    {
        return each_packed(packed, [&](const At& t, size_t n, size_t columns, const Word* cells, const Word* weights) {
            Rows* to{};
            switch (t.kind) {
                case At::change: to = &has.change(t.of).change; break;
                case At::new_edges: to = &pat_has.change(t.of).new_edges; break;
                case At::new_kids: to = &pat_has.change(t.of).new_kids; break;
                case At::agenda: to = &has.change(t.of).agenda.try_emplace(flow::word_of_int(int64_t(t.at)), columns).first->second; break;
                default:
                    to = &has.change(t.of).delta;
                    if (to->empty()) {
                        reported.push_back(t.of);
                    }
            }
            return unpack(*to, n, columns, cells, weights, sign);
        });
    }

    // Before the last step. What was given since it waits on, with what was given for it: the circuit's edges are
    // those that the rules make now, and the tables with all that waits come to the same.
    Expected<void> back()
    {
        if (!ok || logging) {
            return make_error(ErrorCode::CONFLICT, "the circuit goes back between steps only");
        }
        if (layers.empty()) {
            return make_error(ErrorCode::NOT_FOUND, "there is no step to go back over");
        }
        ok = false;
        run.most = std::numeric_limits<uint64_t>::max();
        const Runner::Deaf deaf(run);
        Layer l = std::move(layers.back());
        layers.pop_back();
        // Without what the step itself put off.
        LOGOS_TRY_VOID(wait_for(l.left, -1));
        const auto settled = [&](Rows& rows) -> Expected<void> {
            LOGOS_TRY(rows, run.sort(std::exchange(rows, Rows(rows.columns()))));
            return {};
        };
        LOGOS_TRY_VOID(each_packed(l.left, [&](const At& t, size_t, size_t, const Word*, const Word*) { return settled(has.change(t.of).change); }));
        const Kept now = waiting_now();
        drop_waiting();
        for (auto* of: {&l.kept.open, &l.kept.waits}) {
            std::set<size_t> nodes;
            for (const size_t r: *of) {
                nodes.insert(rels[r].node);
            }
            *of = std::move(nodes);
        }
        LOGOS_TRY_VOID(take_off(l.log, std::move(l.kept), l.from, l.made_by_consts));
        std::set<size_t> relations, edges_of;
        LOGOS_TRY_VOID(each_packed(now.rows, [&](const At& t, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
            if (t.kind == At::change) {
                relations.insert(t.of);
                return unpack(has.change(t.of).change, n, columns, cells, weights, 1);
            }
            if (t.kind == At::new_edges || t.kind == At::new_kids) {
                PatHas& p = pat_has.change(t.of);
                edges_of.insert(t.of);
                return unpack(t.kind == At::new_edges ? p.new_edges : p.new_kids, n, columns, cells, weights, 1);
            }
            return {};                              // an agenda is the step's
        }));
        for (const size_t r: relations) {
            LOGOS_TRY_VOID(settled(has.change(r).change));
            if (!has[r].change.empty()) {
                wake(r);
            }
        }
        for (const size_t p: edges_of) {
            LOGOS_TRY_VOID(settled(pat_has.change(p).new_edges));
            LOGOS_TRY_VOID(settled(pat_has.change(p).new_kids));
            std::erase(new_edges, p);
            if (!pat_has[p].new_edges.empty()) {
                new_edges.push_back(p);
            }
        }
        went = std::move(l.went);
        ok = true;
        return {};
    }

    // ---- The state kept elsewhere

    OverHashMap<size_t, std::string> keys;                  // of relations, those that have one

    static Name hash(std::string_view text) { return block_hash({reinterpret_cast<const uint8_t*>(text.data()), text.size()}); }

    // Whether all that a relation is made of has a key. An aggregate has: a body over what has none is refused with its rule.
    bool known(size_t r) const
    {
        const Rel& x = rels[r];
        return x.id ? keys.contains(r) : x.plain ? known(*x.plain) : x.cut ? known(x.cut->relation) : true;
    }

    // The names, each made once.
    class Naming {
    public:
        explicit Naming(const Impl& c): c_(c), names_{
            .relation = [this](size_t r) { return relation(r).to_string(); },
            .outside = [this](size_t id) { return relation(c_.outside[id]).to_string(); },
            .function = [this](uint32_t f) { return hash(c_.world.outside[f].key).to_string(); },
        } {}
        Naming(const Naming&) = delete;

        Name relation(size_t r)
        {
            if (const auto it = relations_.find(r); it != relations_.end()) {
                return it->second;
            }
            const Rel& x = c_.rels[r];
            std::string text;
            if (x.id) {
                const std::string* const key = c_.keys.get(r);
                text = key ? "relation " + *key : std::format("no key {}", r);
            }
            else if (x.plain) {
                text = "levels " + relation(*x.plain).to_string();
            }
            else if (x.cut) {
                text = (x.cut->at_once ? "cut now " : "cut ") + Pattern{.relation = x.cut->relation, .columns = x.cut->columns}.text(names_);
            }
            else {
                const size_t a = x.found_for ? *x.found_for : x.values_of ? *x.values_of : x.bare_for ? *x.bare_for : x.asked_by.at(0);
                text = (x.found_for ? "found " : x.values_of ? "values " : x.bare_for ? "groups " : "asked ") + aggregate(a).to_string();
            }
            return relations_.emplace(r, hash(text)).first->second;
        }
        Name aggregate(size_t a) { return hash("aggregate " + text_by(*c_.aggs[a].is, names_)); }
        Name pattern(const Pattern& p) { return hash("pattern " + p.text(names_)); }
        Name pattern(size_t id)
        {
            auto [it, fresh] = patterns_.try_emplace(id);
            if (fresh) {
                it->second = pattern(c_.patterns[id].is);
            }
            return it->second;
        }
        Name edge(size_t pattern_id, uint64_t b, std::span<const Word> consts)
        {
            const Name of[2] = {pattern(pattern_id), edge(b)};
            std::string text(reinterpret_cast<const char*>(of), sizeof(of));
            text.append(reinterpret_cast<const char*>(consts.data()), consts.size_bytes());
            return hash(text);
        }
        Name edge(uint64_t number)
        {
            std::vector<uint64_t> todo{number};             // a rule is long at times
            while (!todo.empty()) {
                const uint64_t n = todo.back();
                if (n == 0 || edges_.contains(n)) {
                    todo.pop_back();
                    continue;
                }
                const Edges::Edge e = *c_.edges.at(n);
                if (e.b != 0 && !edges_.contains(e.b)) {
                    todo.push_back(e.b);
                    continue;
                }
                todo.pop_back();
                edges_.emplace(n, edge(e.pattern, e.b, e.consts));
            }
            return number == 0 ? Name{} : edges_.at(number);
        }
        // An edge that goes has no name by its number.
        void gone(uint64_t number) { edges_.erase(number); }

    private:
        const Impl& c_;
        Names names_;
        std::unordered_map<size_t, Name> relations_, patterns_;
        std::unordered_map<uint64_t, Name> edges_;
    };

    // The numbers that names are to have, while the rules come; none is given twice.
    struct Expected_ {
        using Of = std::map<std::pair<uint64_t, uint64_t>, uint64_t>;
        Numbers numbers;
        Of patterns{}, edges{};
        std::unique_ptr<Naming> naming{};

        static std::optional<uint64_t> of(const Of& all, const Name& name)
        {
            const auto it = all.find({name.hi, name.lo});
            return it == all.end() ? std::nullopt : std::optional(it->second);
        }
    };
    std::unique_ptr<Expected_> expected;
    Naming& naming() { return *expected->naming; }

    Expected<void> expect(Numbers n)
    {
        if (edges.own_size() || patterns.size() > patterns.below()) {
            return make_error(ErrorCode::CONFLICT, "numbers are expected of a circuit that has no rules yet");
        }
        auto e = std::make_unique<Expected_>();
        for (const auto& [name, number]: n.patterns) {
            e->patterns.emplace(std::pair(name.hi, name.lo), number);
        }
        for (const auto& [name, number]: n.edges) {
            e->edges.emplace(std::pair(name.hi, name.lo), number);
        }
        e->naming = std::make_unique<Naming>(*this);
        // The places of those that are gone have a pattern that no edge has.
        while (patterns.size() < n.patterns_end) {
            patterns.push_back({.is = {}});
            pat_has.emplace_back(Pattern{});
        }
        last_b = std::max<uint64_t>(last_b, n.edges_end ? n.edges_end - 1 : 0);
        if (n.widths) {
            tokens(size_t(n.widths) - 1);
        }
        e->numbers = std::move(n);
        expected = std::move(e);
        return {};
    }

    // An edge of this number is there, and is not the base's to tell. A number of the base's may be another edge's here: the last one of a rule
    // that went and came another way keeps the rule's.
    bool own_edge(uint64_t number) const
    {
        const auto e = edges.at(number);
        const auto below = e && base && number <= base->last_b ? base->edges.find(e->pattern, e->b, e->consts) : std::nullopt;
        return e && !(below && below->to == number);
    }
    Numbers numbers(size_t piece = 0, std::optional<std::span<const uint64_t>> pieces = {}) const
    {
        Naming names(*this);
        Numbers n;
        for (size_t p = patterns.below(); p < patterns.size(); p++) {
            if (patterns[p].edges) {
                n.patterns.emplace_back(names.pattern(p), p);
            }
        }
        if (pieces) {
            for (const uint64_t p: *pieces) {
                for (uint64_t number = p * piece; number < (p + 1) * piece && number <= last_b; number++) {
                    if (own_edge(number)) {
                        n.edges.emplace_back(names.edge(number), number);
                    }
                }
            }
        }
        else {
            edges.each_own([&](const Edges::Edge& e) {
                if (own_edge(e.to)) {
                    n.edges.emplace_back(names.edge(e.to), e.to);
                }
            });
        }
        std::ranges::sort(n.edges, {}, &std::pair<Name, uint64_t>::second);
        n.patterns_end = patterns.size();
        n.edges_end = last_b + 1;
        n.widths = tokens_.size();
        return n;
    }
    std::optional<std::vector<uint64_t>> touched_edges;     // if somebody asked for them
    std::vector<std::pair<uint64_t, uint64_t>> renumbered;

    bool as_expected() const
    {
        const Numbers now = numbers();
        return expected && now.patterns == expected->numbers.patterns && now.edges == expected->numbers.edges;
    }

    static uint64_t place_of(const At& t) { return uint64_t(t.kind) << 56 | uint64_t(t.at) << 32 | t.of; }
    static At at_place(uint64_t p) { return {typename At::Kind(uint32_t(p >> 56)), uint32_t(p), uint32_t(p >> 32 & 0xffffff)}; }

    // A table that does not follow from the others: the rows with their levels do not, for each has its least.
    bool in_state(const At& t) const
    {
        switch (t.kind) {
            case At::tokens:
            case At::group: return true;
            case At::counts: return known(t.of);
            case At::given: return known(t.of) && !rels[t.of].rules.empty();     // else they are the counts
            case At::order: return t.at == 0 && rels[t.of].plain && known(t.of);
            case At::parts:
            case At::extreme: return known(grps[t.of].values);
            case At::waiting: return known(readings[t.of].relation);
            default: return false;
        }
    }

    // Tables with their names: `whole`, or those that are not the base's.
    template <typename Fn>
    void each_table(bool whole, Fn&& table) const
    {
        Naming names(*this);
        const auto of = [&](const auto& v) {
            std::vector<size_t> n;
            if (whole) {
                for (size_t i = 0; i < v.size(); i++) {
                    n.push_back(i);
                }
            }
            else {
                n = v.own_numbers();
            }
            return n;
        };
        for (const size_t w: of(tokens_)) {
            table(At{At::tokens, uint32_t(w)}, tokens_[w], [&] { return std::format("tokens {}", w); });
        }
        for (const size_t n: of(has)) {
            const auto r = uint32_t(n);
            table(At{At::counts, r}, has[r].counts, [&] { return "counts " + names.relation(r).to_string(); });
            if (has[r].given) {
                table(At{At::given, r}, *has[r].given, [&] { return "given " + names.relation(r).to_string(); });
            }
            table(At{At::order, r}, rows_of(r), [&] { return "rows " + names.relation(r).to_string(); });
        }
        for (const size_t n: of(read_has)) {
            const auto i = uint32_t(n);
            const Reading& g = readings[i];
            table(At{At::waiting, i}, read_has[i].waiting, [&] {
                std::string s = std::format("waiting {} {}:", names.relation(g.relation).to_string(), g.width);
                for (const uint32_t c: g.key) {
                    s += std::format(" {}", c);
                }
                return s;
            });
        }
        for (const size_t n: of(agg_has)) {
            table(At{At::group, uint32_t(n)}, agg_has[n].table, [&] { return "groups " + names.aggregate(n).to_string(); });
        }
        for (const size_t n: of(grp_has)) {
            const auto i = uint32_t(n);
            const std::string values = names.relation(grps[i].values).to_string();
            table(At{At::parts, i}, grp_has[i].table, [&] { return "parts " + values; });
            for (uint32_t e = 0; e < grp_has[i].extremes.size(); e++) {
                table(At{At::extreme, i, e}, grp_has[i].extremes[e], [&] { return std::format("extreme {} {}", e, values); });
            }
        }
    }
    std::vector<StateTable> state() const
    {
        std::vector<StateTable> out;
        each_table(false, [&](const At& t, const Arrangement& a, const auto& name) {
            // One of the base's with no rows here has a place there.
            if (in_state(t) && !(base && a.own().empty())) {
                out.push_back({hash(name()), place_of(t), &a});
            }
        });
        return out;
    }

    // The base's tables by their names, once for all that stand on it.
    using ByName = std::unordered_map<std::string, std::pair<uint64_t, size_t>>;
    mutable std::once_flag placed, numbered;
    mutable ByName its_places;
    mutable Name its_numbers;
    static std::string key_of(const Name& n) { return {reinterpret_cast<const char*>(&n), sizeof(n)}; }
    void put_places(ByName& to, bool whole) const
    {
        each_table(whole, [&](const At& t, const Arrangement& a, const auto& name) { to.emplace(key_of(hash(name())), std::pair{place_of(t), a.columns()}); });
    }
    std::function<std::optional<std::pair<uint64_t, size_t>>(const Name&)> places() const
    {
        ByName own;
        put_places(own, false);
        if (base) {
            std::call_once(base->placed, [&] { base->put_places(base->its_places, true); });
        }
        return [this, own = std::move(own)](const Name& name) -> std::optional<std::pair<uint64_t, size_t>> {
            const std::string key = key_of(name);
            const ByName* const below = base ? &base->its_places : nullptr;
            for (const ByName* const p: {static_cast<const ByName*>(&own), below}) {
                if (const auto it = p ? p->find(key) : ByName::const_iterator{}; p && it != p->end()) {
                    return in_state(at_place(it->second.first)) ? std::optional(it->second) : std::nullopt;
                }
            }
            return std::nullopt;
        };
    }
    const Name& numbering() const
    {
        std::call_once(numbered, [&] {
            const Numbers n = numbers();
            std::string all = std::format("{} {} {}", n.patterns_end, n.edges_end, n.widths);
            for (const auto* const of: {&n.patterns, &n.edges}) {
                for (const auto& [name, number]: *of) {
                    all += key_of(name);
                    all += std::format(" {}", number);
                }
            }
            its_numbers = hash(all);
        });
        return its_numbers;
    }

    Expected<void> added(const TakeRows& fn) const
    {
        for (const Layer& l: layers) {
            LOGOS_TRY_VOID(each_packed(l.log, [&](const At& t, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
                return in_state(t) ? fn(place_of(t), n, columns, cells, weights) : Expected<void>{};
            }));
        }
        return {};
    }

    // What take_back leaves is changes that come to nothing: they are not of it.
    std::vector<StateWaiting> waiting() const
    {
        Naming names(*this);
        std::vector<StateWaiting> out;
        const auto rows = [&](StateWaiting::Kind is, size_t r, int64_t level, const Rows& of) {
            for (const auto& f: of.frames()) {
                const BatchView v = f.view();
                if (v.rows() == 0) {
                    continue;
                }
                auto& w = out.emplace_back(names.relation(r), is, level, v.rows(), v.columns());
                w.cells.reserve(v.rows() * (v.columns() + 1));
                for (size_t c = 0; c < v.columns(); c++) {
                    w.cells.insert(w.cells.end(), v.column(c), v.column(c) + v.rows());
                }
                for (size_t i = 0; i < v.rows(); i++) {
                    w.cells.push_back(std::bit_cast<Word>(v.weights()[i]));
                }
            }
        };
        for (const size_t l: tails) {
            out.push_back({names.relation(l), StateWaiting::tail});
            for (const auto& [level, waits]: has[l].agenda) {
                rows(StateWaiting::agenda, l, flow::int_of_word(level), waits);
            }
        }
        for (const size_t l: lost) {
            out.push_back({names.relation(l), StateWaiting::lost});
        }
        for (const size_t r: put_off) {
            out.push_back({names.relation(r), StateWaiting::put_off});
            rows(StateWaiting::put_off, r, 0, has[r].change);
        }
        return out;
    }

    Expected<void> wait_again(const std::vector<StateWaiting>& waiting)
    {
        if (waiting.empty()) {
            return {};
        }
        Naming names(*this);
        std::map<std::pair<uint64_t, uint64_t>, size_t> named;
        for (size_t r = 0; r < rels.size(); r++) {
            const Name n = names.relation(r);
            named.emplace(std::pair(n.hi, n.lo), r);
        }
        std::set<size_t> later;
        for (const auto& w: waiting) {
            const auto it = named.find({w.relation.hi, w.relation.lo});
            if (it == named.end()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "changes wait for a relation that there is not");
            }
            const size_t r = it->second;
            if (w.is == StateWaiting::put_off) {
                later.insert(r);
            }
            else if (!rels[r].plain) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "a recursion was cut at a relation that is in none");
            }
            else {
                (w.is == StateWaiting::lost ? lost : tails).insert(r);
            }
            if (w.rows == 0) {
                continue;
            }
            Rows& to = w.is == StateWaiting::put_off ? has.change(r).change
                                                     : has.change(r).agenda.try_emplace(flow::word_of_int(w.level), w.columns).first->second;
            if (to.columns() != w.columns || w.cells.size() != w.rows * (w.columns + 1)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "changes of {} columns wait for a relation of {}", w.columns, to.columns());
            }
            LOGOS_TRY_VOID(unpack(to, w.rows, w.columns, w.cells.data(), w.cells.data() + w.rows * w.columns, 1));
        }
        mark();
        put_off = std::move(later);
        return {};
    }

    Expected<void> restore(std::vector<std::pair<uint64_t, Arrangement>> tables, const std::function<Expected<void>(const TakeRows&)>& more,
                           const std::vector<StateWaiting>& waiting)
    {
        if (!ok || logging || !queue.empty() || !new_edges.empty() || !layers.empty() || !tails.empty() || !put_off.empty()) {
            return make_error(ErrorCode::CONFLICT, "a state is put back between steps, into a circuit with nothing that waits");
        }
        ok = false;
        const auto empty = [&](Arrangement& a) { a.clear_own(); };          // the base's rows stay
        tokens_.each_own([&](size_t, Arrangement& a) { empty(a); });
        std::vector<size_t> all;
        has.each_own([&](size_t id, RelHas& r) {
            empty(r.counts);
            if (rels[id].rules.empty()) {
                r.given.reset();
            }
            if (r.given) {
                empty(*r.given);
            }
            for (auto& o: r.orders) {
                empty(o.rows);
            }
            r.delta.clear();
        });
        reported.clear();
        read_has.each_own([&](size_t, ReadHas& g) { empty(g.waiting); });
        agg_has.each_own([&](size_t, AggHas& a) { empty(a.table); });
        grp_has.each_own([&](size_t, GrpHas& g) {
            empty(g.table);
            std::ranges::for_each(g.extremes, empty);
        });
        const auto there = [&](uint64_t place, size_t columns) -> Expected<Arrangement*> {
            Arrangement& a = arrangement(at_place(place));
            return a.columns() == columns ? Expected<Arrangement*>(&a)
                                          : make_error(ErrorCode::INVALID_ARGUMENT, "a table of {} columns gets rows of {}", a.columns(), columns);
        };
        for (auto& [place, rows]: tables) {
            LOGOS_TRY(Arrangement* const a, there(place, rows.columns()));
            LOGOS_TRY_VOID(a->replace_own(std::move(rows)));
        }
        LOGOS_TRY_VOID(more([&](uint64_t place, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
            LOGOS_TRY(Arrangement* const a, there(place, columns));
            Rows rows(columns);
            LOGOS_TRY_VOID(unpack(rows, n, columns, cells, weights, 1));
            return add_to(*a, rows);
        }));
        // What follows from the counts.
        all = has.own_numbers();
        for (const size_t id: all) {
            RelHas& r = has.change(id);
            const RelHas* const below = id < has.below() ? &base->has[id] : nullptr;
            if (!rels[id].plain) {
                Rows counts(r.counts.columns());
                for (const auto& of: r.counts.own()) {
                    LOGOS_TRY_VOID(counts.append(of.rows, 0, of.rows.rows()));
                }
                if (r.counts.own().size() > 1) {
                    LOGOS_TRY(counts, run.sort(std::move(counts)));
                }
                const Arrangement none = table(counts.columns());
                LOGOS_TRY(const Rows rows, run.distinct(counts, below ? below->counts : none));
                LOGOS_TRY_VOID(add_to(r.orders[0].rows, rows));
            }
            for (size_t i = 1; i < r.orders.size(); i++) {
                if (!below || i >= below->orders.size()) {
                    LOGOS_TRY_VOID(fill(id, i));                // the base has no such order
                    continue;
                }
                Rows rows(r.orders[0].rows.columns());
                for (const auto& of: r.orders[0].rows.own()) {
                    LOGOS_TRY_VOID(rows.append(of.rows, 0, of.rows.rows()));
                }
                if (!rows.empty()) {
                    LOGOS_TRY(const auto s, in_order(id, i, rows));
                    LOGOS_TRY_VOID(add_to(r.orders[i].rows, s));
                }
            }
        }
        LOGOS_TRY_VOID(wait_again(waiting));
        let_go();
        expected.reset();
        left_ = symbols.size() + world.records.size();
        sweep_at = 0;
        ok = true;
        return {};
    }

    size_t bytes() const noexcept
    {
        size_t n = 0;
        const auto table = [&](const Arrangement& a) {
            for (const auto& r: a.own()) {
                n += r.rows.rows() * (a.columns() + 1);
            }
        };
        const auto numbered = [&](size_t, const Arrangement& a) { table(a); };
        for (const auto* tables: {&tokens_, &net_, &net_by_consts_}) {
            tables->each_own(numbered);
        }
        if (kids_) {
            table(*kids_);
        }
        has.each_own([&](size_t, const RelHas& r) {
            table(r.counts);
            if (r.given) {
                table(*r.given);
            }
            for (const auto& o: r.orders) {
                table(o.rows);
            }
        });
        read_has.each_own([&](size_t, const ReadHas& g) { table(g.waiting); });
        agg_has.each_own([&](size_t, const AggHas& a) {
            table(a.table);
            n += a.sums.bytes() / sizeof(Word);
        });
        grp_has.each_own([&](size_t, const GrpHas& g) {
            table(g.table);
            std::ranges::for_each(g.extremes, table);
        });
        for (const auto& l: layers) {
            n += words_of(l);
        }
        return (n + log.capacity()) * sizeof(Word) + symbols.bytes() + world.records.bytes();
    }

    void clear(size_t relation)
    {
        RelHas& r = has.change(relation);
        r.counts = table(r.counts.columns());
        for (auto& o: r.orders) {
            o.rows = table(o.rows.columns());
        }
        if (r.given) {
            r.given = table(r.given->columns());
        }
        r.delta.clear();
        std::erase(reported, relation);
    }

    static size_t words_of(const Layer& l) { return l.log.capacity() + l.kept.rows.capacity() + l.left.capacity(); }

    // An error in a step: with a log all is undone, and the error is told all the same.
    Expected<void> refused(Expected<void> e)
    {
        if (e) {
            return e;
        }
        auto undone = take_back(e);
        give_back();
        return undone ? std::move(e) : std::move(undone);
    }
    Expected<void> take_back(const Expected<void>& e)
    {
        if (!logging) {
            return {};
        }
        if (error_code(e.error()) == ErrorCode::REFUSED) {
            diagnose();
        }
        LOGOS_TRY_VOID(undo());
        ok = true;
        return {};
    }

    // The rules that have a pattern the circuit was at, the first few.
    std::vector<uint64_t> at_work() const
    {
        std::vector<uint64_t> out;
        std::set<size_t> of;
        if (doing) {
            of.insert(*doing);
        }
        else if (reading) {
            of.insert(readings[*reading].patterns.begin(), readings[*reading].patterns.end());
        }
        std::vector<uint64_t> all;
        edges.each([&](const Edges::Edge& e) {
            if (patterns[e.pattern].is.kind == Pattern::head) {
                all.push_back(e.to);
            }
        });
        std::ranges::sort(all);
        for (const uint64_t rule: all) {
            if (of.empty() || out.size() == 8) {
                break;
            }
            for (const auto& s: steps_of(rule)) {
                const size_t* const p = pattern_of.get(s.pattern.text());
                if (p && of.contains(*p)) {
                    out.push_back(rule);
                    break;
                }
            }
        }
        return out;
    }

    void diagnose()
    {
        Diagnosis d;
        d.rows = run.rows;
        d.limit = run.rows > run.most ? Diagnosis::work : Diagnosis::levels;
        d.at = d.limit == Diagnosis::work ? *limits.work : limits.levels.value_or(options.rounds);
        run.most = std::numeric_limits<uint64_t>::max();
        std::vector<size_t> members;
        if (turn && rels[*turn].plain) {
            for (const size_t m: groups[rels[*turn].group].members) {
                members.push_back(*rels[m].plain);
            }
        }
        else if (turn) {
            members.push_back(*turn);
        }
        for (const size_t m: members) {
            if (!rels[m].id) {
                continue;
            }
            // A recursion's rows are those with levels: the plain ones follow.
            const size_t r = rels[m].recursive ? *rels[m].leveled : m;
            int64_t now = 0, by = 0;
            for (const auto& run: rows_of(r).runs()) {
                now += std::accumulate(run.rows.weights(), run.rows.weights() + run.rows.rows(), int64_t{0});
            }
            (void)each_logged([&](const At& t, size_t n, size_t, const Word*, const Word* weights) -> Expected<void> {
                if (t.kind == At::order && t.of == r && t.at == 0) {
                    by += std::accumulate(weights, weights + n, int64_t{0}, [](int64_t s, Word w) { return s + int64_t(w); });
                }
                return {};
            });
            d.relations.push_back({*rels[m].id, uint64_t(now - by), uint64_t(now)});
        }
        if (turn && rels[*turn].plain) {
            the_way(members, d);
        }
        if (d.rules.empty()) {
            d.rules = at_work();
        }
        diagnosis = std::move(d);
    }

    // The rows of a recursion's relation as far as it came, which wait for its end: for the diagnosis, undone with the rest.
    Expected<void> catch_up(size_t relation)
    {
        if (has[relation].change.empty()) {
            return {};
        }
        RelHas& r = has.change(relation);
        LOGOS_TRY(const auto change, run.sort(std::exchange(r.change, Rows(r.change.columns()))));
        LOGOS_TRY(const auto delta, run.distinct(change, r.counts));
        std::vector<Rows> ordered;
        for (size_t i = 1; i < r.orders.size() && !delta.empty(); i++) {
            LOGOS_TRY(auto o, in_order(relation, i, delta));
            ordered.push_back(std::move(o));
        }
        LOGOS_TRY_VOID(add_to(At{At::counts, uint32_t(relation)}, change));
        LOGOS_TRY_VOID(add_to(At{At::order, uint32_t(relation)}, delta));
        for (size_t i = 0; i < ordered.size(); i++) {
            LOGOS_TRY_VOID(add_to(At{At::order, uint32_t(relation), uint32_t(i + 1)}, ordered[i]));
        }
        return {};
    }

    // Of a recursion that goes on: a row of its last level, what it is there by, and what grows on that way.
    void the_way(const std::vector<size_t>& members, Diagnosis& d)
    {
        std::optional<std::pair<Word, std::pair<size_t, Row>>> last;
        for (const size_t m: members) {
            if (!catch_up(m)) {
                return;
            }
            rows_with(rows_of(*rels[m].leveled), {}, [&](std::span<const Word> row, int64_t) {
                if (!last || flow::int_of_word(row.back()) > flow::int_of_word(last->first)) {
                    last.emplace(row.back(), std::pair(m, Row(row.begin(), row.end() - 1)));
                }
                return true;
            });
        }
        if (!last) {
            return;
        }
        d.level = uint64_t(flow::int_of_word(last->first));
        auto way = explain(last->second.first, last->second.second, {.nodes = 64});
        if (!way) {
            return;                                 // a deletion was on its way down: rows are there without what held them
        }
        // Down from row to row of the recursion, each the first of its rule's.
        std::map<size_t, std::vector<const Cells*>> of;
        std::set<uint64_t> rules;
        for (size_t at = 0;;) {
            const Reason& n = way->nodes[at];
            of[*n.relation].push_back(&n.cells);
            if (n.kind != Reason::derived) {
                break;
            }
            size_t next = 0;
            for (size_t i = at + 1; i < way->nodes.size() && !next; i++) {
                const Reason& k = way->nodes[i];
                if (k.parent == at && k.relation && (k.kind == Reason::derived || k.kind == Reason::deeper || k.kind == Reason::given) &&
                    std::ranges::any_of(members, [&](size_t m) { return rels[m].id == *k.relation; })) {
                    next = i;
                }
            }
            if (!next) {
                break;
            }
            rules.insert(n.rule);
            at = next;
        }
        d.rules.assign(rules.begin(), rules.end());
        for (const auto& [r, rows]: of) {
            for (size_t c = 0; rows.size() > 2 && c < rows[0]->size(); c++) {
                // From the last level down: less with each, or more.
                bool less = true, more = true;
                for (size_t i = 1; i < rows.size(); i++) {
                    const Word a = *(*rows[i - 1])[c], b = *(*rows[i])[c];
                    const auto by = rels[outside[r]].is.kinds[c] == ee::Kind::symbol ? symbols.text(a).size() <=> symbols.text(b).size()
                                                                                    : flow::int_of_word(a) <=> flow::int_of_word(b);
                    more &= by > 0;
                    less &= by < 0 && rels[outside[r]].is.kinds[c] != ee::Kind::symbol;
                }
                if (less || more) {
                    d.grows.push_back({r, c, less});
                }
            }
        }
        d.way = std::move(*way);
    }

    // ---- Patterns

    // The relation's order that begins with these columns, made if there is none.
    Expected<size_t> order_of(size_t relation, const Places& first)
    {
        Places all = first;
        const size_t n = rels[relation].is.kinds.size(), i = rels[relation].orders.size();
        for (uint32_t c = 0; c < n; c++) {
            if (std::ranges::find(first, c) == first.end()) {
                all.push_back(c);
            }
        }
        if (const auto& orders = rels[relation].orders; std::ranges::contains(orders, all)) {
            return size_t(std::ranges::find(orders, all) - orders.begin());
        }
        rels.change(relation).orders.push_back(std::move(all));
        has.change(relation).orders.push_back({table(n), tick});
        if (auto filled = fill(relation, i); !filled) {
            rels.change(relation).orders.pop_back();
            has.change(relation).orders.pop_back();
            return std::unexpected(std::move(filled.error()));
        }
        return i;
    }

    // Rows of the relation, in its order `i`.
    Expected<Rows> in_order(size_t relation, size_t i, const Rows& rows)
    {
        const Places& columns = rels[relation].orders[i];
        const bool its = relation < rels.below() && i < base->rels[relation].orders.size();
        NodePtr& permute = Runner::at((its ? *lent : crew).permutes[relation], i);
        if (!permute) [[unlikely]] {
            LOGOS_TRY_VOID(Runner::describe(permute, flow::describe_select(columns.size(), {}, {}, {}, columns)));
        }
        LOGOS_TRY(auto p, run.select(permute, rows));
        return run.sort(std::move(p));
    }

    // Another order's rows, from the first's.
    Expected<void> fill(size_t relation, size_t i)
    {
        const size_t n = rels[relation].is.kinds.size();
        has.change(relation).orders[i].rows = table(n);
        Rows rows(n);
        for (const auto& run: rows_of(relation).runs()) {
            LOGOS_TRY_VOID(rows.append(run.rows, 0, run.rows.rows()));
        }
        if (rows.empty()) {
            return {};
        }
        LOGOS_TRY(const auto s, in_order(relation, i, rows));
        return add_to(has.change(relation).orders[i].rows, s);
    }

    Expected<size_t> pattern(const Pattern& p)
    {
        std::string text = p.text();
        if (const size_t* const known = pattern_of.get(text)) {
            return *known;
        }
        // The widest row that its nodes make is refused with the rule, not in a step.
        if (const size_t most = 8 + 2 * (p.width + p.edge_consts() + p.columns.size() + p.computed.size()); most > flow::MAX_COLUMNS) {
            return make_error(ErrorCode::UNSUPPORTED, "a literal or a head with {} values and {} variables before it: more than a rule may have",
                              p.columns.size(), p.width);
        }
        const size_t id = expected ? expected->of(expected->patterns, naming().pattern(p)).value_or(patterns.size()) : patterns.size();
        pattern_of.emplace(text, id);
        if (id == patterns.size()) {
            patterns.push_back({.is = p});
            pat_has.emplace_back(p);
        }
        else {
            patterns.change(id) = Pat{.is = p};
            pat_has.change(id) = PatHas(p);
        }
        if (!p.reads()) {
            return id;
        }
        if (p.kind == Pattern::absent) {
            rels.change(p.relation).absences.push_back(id);
        }
        const Places key = columns_of(p, Column::key);
        if (key.empty()) {
            LOGOS_TRY(const size_t order, order_of(p.relation, columns_of(p, Column::constant)));
            rels.change(p.relation).keyless.push_back(id);
            Pat& t = patterns.change(id);
            t.order = order;
            t.by_consts = true;
            t.exact = order;
            return id;
        }

        const size_t w = p.width, k = key.size();
        LOGOS_TRY(const size_t order, order_of(p.relation, key));
        size_t reading = readings.size();
        for (const size_t i: rels[p.relation].readings) {
            if (readings[i].key == key && readings[i].width == w) {
                reading = i;
            }
        }
        if (reading == readings.size()) {
            readings.push_back({p.relation, key, w, order, {}});
            read_has.push_back({table(2 + w), Rows(2 + w)});
            rels.change(p.relation).readings.push_back(reading);
        }
        Reading& g = readings.change(reading);
        g.patterns.push_back(id);
        g.constants = g.constants || p.consts > 0;
        // The token's values: those of the key in the relation's order, then the others.
        std::vector<uint32_t> place(w, ~0u);            // of each value: among key and others
        for (size_t i = 0; i < k; i++) {
            place[p.columns[key[i]].at] = uint32_t(i);
        }
        Places others;
        for (uint32_t v = 0; v < w; v++) {
            if (place[v] == ~0u) {
                place[v] = uint32_t(k + others.size());
                others.push_back(v);
            }
        }
        Pat& t = patterns.change(id);
        t.order = order;
        t.reading = reading;
        t.place = std::move(place);
        for (uint32_t c: key) {
            t.wait.push_back(2 + p.columns[c].at);
        }
        t.wait.push_back(0);
        t.wait.push_back(1);
        for (uint32_t v: others) {
            t.wait.push_back(2 + v);
        }
        return id;
    }

    // ---- The nodes of a pattern, each described when it is first run.

    using Equal = std::vector<std::pair<uint32_t, uint32_t>>;
    // With the relation's column c at `where[c]`: what must be equal, and where the new values are.
    static void fact_columns(const Pattern& p, const Places& where, Equal& equal, Places& fresh)
    {
        for (uint32_t c = 0; c < p.columns.size(); c++) {
            if (p.columns[c].kind == Column::fresh) {
                fresh.push_back(where[c]);
            }
            if (p.columns[c].kind == Column::same) {
                equal.emplace_back(where[p.columns[c].at], where[c]);
            }
        }
    }
    // Where the relation's columns are, of rows in the pattern's order: those of the key from `key_at`, the others from `rest_at`.
    Places places_of_facts(const Pat& t, uint32_t key_at, size_t rest_at) const
    {
        const Places& columns = rels[t.is.relation].orders[t.order];
        const size_t k = t.is.key_columns();
        Places where(columns.size());
        for (uint32_t i = 0; i < columns.size(); i++) {
            where[columns[i]] = i < k ? key_at + i : uint32_t(rest_at + i - k);
        }
        return where;
    }

    // Without a key, from a fact: (pattern, constants, new values).
    Expected<void> describe_facts(size_t id, NodePtr& node) const
    {
        const Pattern& p = patterns[id].is;
        const size_t n = p.columns.size();
        Equal equal;
        Places out{uint32_t(n)};
        Places fresh;
        fact_columns(p, range(0, n), equal, fresh);
        add(out, columns_of(p, Column::constant));
        add(out, fresh);
        std::vector<SelectOp> code;
        std::optional<uint32_t> keep;
        for (const auto& [a, b]: equal) {
            code.push_back({Op::eq, a, b});
            const auto reg = uint32_t(n + 1 + code.size() - 1);
            if (keep) {
                code.push_back({Op::band, *keep, reg});
                keep = reg + 1;
            }
            else {
                keep = reg;
            }
        }
        const Word self[1] = {id};
        return Runner::describe(node, flow::describe_select(n, self, code, keep, out));
    }

    // (pattern, b, values) as it waits.
    Expected<void> describe_wait(size_t id, NodePtr& node) const
    {
        const Pat& t = patterns[id];
        return Runner::describe(node, flow::describe_select(2 + t.is.width, {}, {}, {}, t.wait));
    }
    // (b, values) with the pattern put before it, as it waits: register 1 + width is the constant.
    Expected<void> describe_kid_wait(size_t id, NodePtr& node) const
    {
        const Pat& t = patterns[id];
        const Word self[1] = {id};
        Places kid;
        for (const uint32_t c: t.wait) {
            kid.push_back(c == 0 ? uint32_t(1 + t.is.width) : c - 1);
        }
        return Runner::describe(node, flow::describe_select(1 + t.is.width, self, {}, {}, kid));
    }

    // From what a join by the key gives, (pattern, b, key, others, the relation's columns after the key), to
    // (pattern, b, constants, values, new values).
    Expected<void> describe_met(size_t id, NodePtr& node) const
    {
        const Pat& t = patterns[id];
        const Pattern& p = t.is;
        const size_t w = p.width;
        const Places where = places_of_facts(t, 2, 2 + w);
        Equal equal;
        Places fresh, out{0, 1};
        fact_columns(p, where, equal, fresh);
        for (const uint32_t c: columns_of(p, Column::constant)) {
            out.push_back(where[c]);
        }
        for (uint32_t v = 0; v < w; v++) {
            out.push_back(2 + t.place[v]);
        }
        add(out, fresh);
        return Runner::describe(node, describe_equal(2 + w + p.columns.size() - p.key_columns(), equal, out));
    }

    // From an edge's facts, (b', values, constants, the others, the relation's columns after the key), to
    // (b', values, new values, the others).
    Expected<void> describe_edge_out(size_t id, NodePtr& node) const
    {
        const Pat& t = patterns[id];
        const Pattern& p = t.is;
        const size_t w = p.width, m = p.consts, others = p.others;
        Places where = places_of_facts(t, 0, 1 + w + m + others);
        for (const uint32_t c: columns_of(p, Column::key)) {
            where[c] = 1 + p.columns[c].at;
        }
        Equal equal;
        Places fresh, out = range(0, 1 + w);
        fact_columns(p, where, equal, fresh);
        const Places constant = columns_of(p, Column::constant);
        for (size_t i = 0; i < m; i++) {
            equal.emplace_back(uint32_t(1 + w + i), where[constant[i]]);
        }
        add(out, fresh);
        add(out, range(1 + w + m, 1 + w + m + others));
        return Runner::describe(node, describe_equal(1 + w + m + others + p.columns.size() - p.key_columns(), equal, out));
    }

    // The columns of the relation that the pattern has as `kind`, in the relation's order.
    static Places columns_of(const Pattern& p, Column::Kind kind)
    {
        Places out;
        for (uint32_t c = 0; c < p.columns.size(); c++) {
            if (p.columns[c].kind == kind) {
                out.push_back(c);
            }
        }
        return out;
    }

    // What `exact` puts out: from (b', values, the other constants, the relation's columns after
    // key and constants) to (b', values, new values, the other constants).
    Expected<void> describe_exact(size_t id, NodePtr& node) const
    {
        const Pattern& p = patterns[id].is;
        const Places& order = rels[p.relation].orders[*patterns[id].exact];
        const size_t n = p.columns.size(), first = p.key_columns() + p.consts, w = p.width, others = p.others;
        Places where(n);
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t c = order[i];
            where[c] = p.columns[c].kind == Column::key ? 1 + p.columns[c].at : uint32_t(1 + w + others + i - first);
        }
        Equal equal;
        Places out = range(0, 1 + w);
        fact_columns(p, where, equal, out);
        add(out, range(1 + w, 1 + w + others));
        return Runner::describe(node, describe_equal(1 + w + others + n - first, equal, out));
    }

    // ---- Rules

    static std::string edge_key(size_t pattern, uint64_t b, std::span<const Word> consts)
    {
        std::string s((2 + consts.size()) * 8, '\0');
        const Word head[2] = {pattern, b};
        std::memcpy(s.data(), head, 16);
        if (!consts.empty()) {
            std::memcpy(s.data() + 16, consts.data(), consts.size() * 8);
        }
        return s;
    }

    size_t add_relation(Relation is, std::optional<size_t> id = {})
    {
        const size_t n = is.kinds.size(), r = rels.size(), node = ranks.add();
        rels.push_back({.is = std::move(is), .orders = {range(0, n)}, .readings = {}, .keyless = {}, .absences = {}, .asked_by = {}, .id = id,
                        .node = node});
        has.push_back({.orders = {}, .counts = table(n), .change = Rows(n), .delta = Rows(n)});
        has.change(r).orders.push_back({table(n)});
        with_node.grow_to(ranks.size());
        with_node.change(node).relation = r;
        if (id) {
            outside.push_back(r);
        }
        if (rels[r].is.best) {
            by_level(r);
            rels.change(r).recursive = true;
            enter(*rels[r].leveled, new_group());
            ranks.use(rels[r].node, rels[*rels[r].leveled].node);
        }
        return r;
    }
    // Its rows with levels.
    size_t by_level(size_t r)
    {
        if (!rels[r].leveled) {
            Relation with{rels[r].is.name + " by level", rels[r].is.kinds};
            with.kinds.push_back(ee::Kind::number);
            const size_t l = add_relation(std::move(with));
            rels.change(r).leveled = l;
            rels.change(l).stage = rels[r].stage;
            rels.change(l).plain = r;
        }
        return *rels[r].leveled;
    }

    // The relation an absence asks, and the rule that keeps it, changed as often as those that ask.
    // It reads one relation, so with the first stage its turn is right after that one's.
    bool whole(const Cut& c) const noexcept { return c.whole() && !budgets && !c.at_once; }
    Expected<size_t> cut(const Cut& c, int weight)
    {
        if (whole(c)) {
            return c.relation;
        }
        std::string text = c.text();
        const size_t* const known = cut_of.get(text);
        const size_t id = known ? *known : rels.size();
        if (!known) {
            cut_of.emplace(text, id);
            Relation r{name(c.relation) + " cut", {}};
            for (size_t i = 0; i < c.columns.size(); i++) {
                if (c.columns[i].kind == Column::fresh) {
                    r.kinds.push_back(rels[c.relation].is.kinds[i]);
                }
            }
            add_relation(std::move(r));
            if (!c.at_once) {
                asks(id);
            }
            rels.change(id).cut = c;
        }
        PlanStep read, head;
        read.pattern = Pattern{.kind = Pattern::match, .relation = c.relation, .columns = c.columns, .fresh = c.width};
        head.pattern = Pattern{.kind = Pattern::head, .width = c.width, .relation = id};
        for (uint32_t i = 0; i < c.width; i++) {
            head.pattern.columns.push_back({Column::key, i});
        }
        const PlanStep steps[] = {std::move(read), std::move(head)};
        LOGOS_TRY(const RuleChange change, change_steps(steps, id, weight));
        (void)change;
        return id;
    }

    // Counts that a relation's rules read another. Those in a group that read each other have one rank.
    void count_use(size_t relation, size_t read, int weight, bool negated = false)
    {
        const size_t head = rels[relation].node, from = rels[read].node;
        if (rels[relation].plain && head == from) {
            Group& g = groups.change(rels[relation].group);
            const std::pair use{relation, read};
            uint64_t& n = g.uses[use];
            n = uint64_t(int64_t(n) + weight);
            if (n == 0) {
                g.uses.erase(use);
                g.looser = true;
            }
            return;
        }
        for (int i = weight; i != 0; i -= weight > 0 ? 1 : -1) {
            weight > 0 ? ranks.use(head, from) : ranks.unuse(head, from);
        }
        if (negated) {
            const std::pair use{head, from};
            uint64_t& n = negative[use];
            n = uint64_t(int64_t(n) + weight);
            if (n == 0) {
                negative.erase(use);
            }
        }
        requeue();
    }

    // The ranks may have changed: what waits for its turn waits at its new one.
    void requeue()
    {
        const auto moved = ranks.moved();
        if (moved.empty() || queue.empty()) {
            return;
        }
        const auto again = [&](size_t r, size_t node) {
            if (rels[r].node == node && has[r].queued && *has[r].queued != rank_of(r)) {
                queue_again(r);
            }
        };
        for (const auto& [node, was]: moved) {
            if (with_node[node].relation) {
                again(*with_node[node].relation, node);
            }
            if (with_node[node].group) {
                for (const size_t r: groups[*with_node[node].group].members) {
                    again(r, node);
                }
            }
        }
    }
    // At the rank it has now.
    void queue_again(size_t relation)
    {
        auto& queued = has.change(relation).queued;
        queue.erase({*queued, relation});
        queued = rank_of(relation);
        queue.emplace(*queued, relation);
    }
    static constexpr size_t STAGE = Ranks::SPACE;
    size_t rank_of(size_t relation) const { return rels[relation].stage * STAGE + ranks[rels[relation].node]; }

    size_t relation_of(const PlanStep& s, const Agg& a) const { return s.pattern.kind == Pattern::head ? a.asked : a.values; }

    size_t add_grouping(size_t of, Grouping grouping)
    {
        const size_t found = outside[of], id = grps.size(), g = grouping.group;
        Relation values{grouping.name, {rels[found].is.kinds.begin(), rels[found].is.kinds.begin() + ptrdiff_t(g)}};
        values.kinds.append_range(grouping.values);
        const size_t v = add_relation(std::move(values), outside.size());
        GrpHas a{table(g + 2), {}, Rows(rels[found].is.kinds.size()), Rows(g)};
        for (size_t e = 0; e < grouping.extremes.size(); e++) {
            a.extremes.push_back(table(g + 1));
        }
        grps.push_back({std::move(grouping), found, v});
        grp_has.push_back(std::move(a));
        rels.change(found).grouped_for = id;
        rels.change(v).groups_of = id;
        asks(found);
        set_stage(v, rels[found].stage);
        count_use(v, found, 1, true);
        return outside.size() - 1;
    }

    // The aggregate, its rule changed as often as those that ask it.
    Expected<size_t> aggregate(const std::shared_ptr<const Aggregate>& a, int weight, size_t stage)
    {
        const size_t* const known = agg_of.get(a->text);
        const bool fresh = !known;
        const size_t id = known ? *known : aggs.size();
        if (fresh) {
            agg_of.emplace(a->text, id);
            const std::string name = std::format("{} {}", NAMES[size_t(a->fn)], id);
            const size_t g = a->group.size();
            const std::vector<ee::Kind> shared(a->group.begin(), a->group.begin() + ptrdiff_t(a->shared()));
            Relation asked{name + " asked", a->group}, found{name + " found", shared}, values{name, a->group};
            if (a->target) {
                found.kinds.push_back(*a->target);
            }
            values.kinds.push_back(a->result());
            for (Relation* r: {&found, &values}) {
                r->kinds.insert(r->kinds.end(), a->witnesses.begin(), a->witnesses.end());
            }
            const size_t columns = found.kinds.size(), k = add_relation(std::move(asked)), m = add_relation(std::move(found)),
                         v = add_relation(std::move(values));
            std::optional<size_t> bare;
            if (a->draws()) {
                bare = add_relation({name + " groups", shared});
                rels.change(*bare).bare_for = id;
            }
            ee::Rule rule = a->rule;
            rule.body[0].atom.rel_id = own_id(bare.value_or(k));
            rule.head.rel_id = own_id(m);
            aggs.push_back({a, std::move(rule), k, m, v, bare});
            agg_has.push_back({table(a->adds() ? g + 1 : columns), Rows(columns), Rows(g)});
            rels.change(k).asked_by.push_back(id);
            rels.change(m).found_for = id;
            asks(m);
            rels.change(v).values_of = id;
        }
        // Of the least stage that asks: later ones find it done, or give it another turn. So are the
        // aggregates inside it, by the rule that is applied.
        for (const size_t r: {aggs[id].asked, aggs[id].bare.value_or(aggs[id].asked), aggs[id].found, aggs[id].values}) {
            set_stage(r, fresh ? stage : std::min(stage, rels[r].stage));
        }
        if (const auto bare = aggs[id].bare) {
            ee::Rule groups = aggs[id].is->bare;
            groups.head.rel_id = own_id(*bare);
            groups.body[0].atom.rel_id = own_id(aggs[id].asked);
            LOGOS_TRY(const RuleChange change, apply(groups, weight));
            (void)change;
        }
        const ee::Rule rule = aggs[id].rule;
        LOGOS_TRY(const RuleChange change, apply(rule, weight));
        (void)change;
        count_use(aggs[id].values, aggs[id].asked, weight);
        count_use(aggs[id].values, aggs[id].found, weight, true);
        return id;
    }

    // A rule that closes a circle is taken back at once: its edges that come and go are none. If
    // the circle may be, the relations on it become a group, and the rule comes again.
    Expected<RuleChange> change_rule(const ee::Rule& rule, int weight)
    {
        circle.clear();
        const bool fresh = !reviving;
        LOGOS_TRY(const RuleChange change, apply(rule, weight, fresh));
        const size_t head = relation_by(rule.head.rel_id, outside);
        if (!ranks.circle()) {
            if (rels[head].recursive) {
                const size_t g = rels[*rels[head].leveled].group;
                if (groups[g].looser) {
                    groups.change(g).looser = false;
                    LOGOS_TRY_VOID(part(g));
                }
            }
            return change;
        }
        const auto nodes = ranks.on_circles_with(rels[rels[head].recursive ? *rels[head].leveled : head].node);
        const std::set<size_t> on(nodes.begin(), nodes.end());
        const bool refused = std::ranges::any_of(nodes, [&](size_t from) {
            return std::ranges::any_of(ranks.reads(from), [&](const auto& read) {
                return on.contains(read.first) && negative.contains(std::pair{from, read.first});
            });
        });
        std::set<size_t> members;
        for (const size_t node: nodes) {
            const auto [relation, group] = with_node[node];
            if (relation && rels[*relation].node == node && rels[*relation].id) {
                members.insert(*relation);
            }
            for (const size_t l: group && groups[*group].node == node ? groups[*group].members : std::vector<size_t>{}) {
                members.insert(*rels[l].plain);
            }
        }
        LOGOS_TRY(const RuleChange back, apply(rule, -weight));
        if (fresh && back.times == 0) {
            never(back.rule);
        }
        ranks.forget_circle();
        requeue();
        if (refused) {
            std::string text;
            for (const size_t r: members) {
                circle.push_back(*rels[r].id);
                text += (text.empty() ? "" : ", ") + name(r);
            }
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: the rule closes a circle through a negation or an aggregate, over {}",
                              rule.loc.line, rule.loc.column, text);
        }
        const auto keeps = [&](int best) { return std::ranges::find_if(members, [&](size_t r) { return rels[r].is.best == best; }); };
        if (const auto least = keeps(-1), greatest = keeps(1); least != members.end() && greatest != members.end()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: with this rule '{}', which keeps the least, and '{}', which keeps the greatest, rest on each other: "
                              "on a circle all that keep one of them keep the same", rule.loc.line, rule.loc.column, name(*least), name(*greatest));
        }
        LOGOS_TRY_VOID(regroup(members, {members}));
        return apply(rule, weight, fresh);
    }

    // The relation with levels that the rules of `head`'s group read for one of it.
    std::optional<size_t> level_in(size_t head, size_t relation) const
    {
        if (relation >= rels.size()) {
            return {};                              // a rule to take away that is not there, by what it asks: resolve()
        }
        const Rel &h = rels[head], &r = rels[relation];
        if (h.recursive && r.recursive && rels[*h.leveled].group == rels[*r.leveled].group) {
            return r.leveled;
        }
        return {};
    }
    // A rule's plain steps in the form it has while its head is in a group, or not.
    std::vector<PlanStep> form(std::vector<PlanStep> steps, size_t head) const
    {
        if (!rels[head].recursive) {
            return steps;
        }
        return with_levels(std::move(steps), [&](size_t r) { return level_in(head, r); }, groups[rels[*rels[head].leveled].group].best, rels[head].is.best);
    }

    // A rule's steps from the net, plain.
    std::vector<PlanStep> steps_of(uint64_t rule) const
    {
        std::vector<PlanStep> steps;
        for (uint64_t b = rule; b != 0;) {
            const Edges::Edge e = *edges.at(b);
            const Pattern& p = patterns[e.pattern].is;
            PlanStep s;
            s.pattern = p;
            s.consts.assign(e.consts.begin(), e.consts.end());
            b = e.b;
            // An aggregate's value was asked for, from the same token.
            std::optional<PlanStep> ask;
            if (p.kind == Pattern::match && rels[p.relation].values_of) {
                const Agg& a = aggs[*rels[p.relation].values_of];
                ask.emplace();
                ask->aside = true;
                ask->pattern.kind = Pattern::head;
                ask->pattern.width = p.width;
                ask->pattern.relation = a.asked;
                for (size_t c = 0; c < a.is->group.size(); c++) {
                    const Column& of = p.columns[c];
                    ask->pattern.columns.push_back(of.kind == Column::same ? p.columns[of.at] : of);
                    if (of.kind == Column::constant) {
                        ask->consts.push_back(s.consts[of.at]);
                    }
                }
                ask->pattern.consts = ask->consts.size();
            }
            steps.push_back(std::move(s));
            if (ask) {
                steps.push_back(std::move(*ask));
            }
        }
        std::ranges::reverse(steps);
        const size_t to = steps.back().pattern.relation;
        return without_levels(std::move(steps), [&](size_t r) { return rels[r].plain; }, rels[rels[to].plain.value_or(to)].is.best);
    }

    // Taken away was what may have held a group together.
    Expected<void> part(size_t group)
    {
        const Group& g = groups[group];
        // The components of its members by what they still read of each other.
        const auto reach = [&](size_t from, bool back) {
            std::set<size_t> seen;
            std::vector<size_t> todo{from};
            while (!todo.empty()) {
                const size_t x = todo.back();
                todo.pop_back();
                for (const auto& [use, n]: g.uses) {
                    const auto [a, b] = back ? std::pair{use.second, use.first} : use;
                    if (a == x && seen.insert(b).second) {
                        todo.push_back(b);
                    }
                }
            }
            return seen;
        };
        std::set<size_t> all, left(g.members.begin(), g.members.end());
        std::vector<std::set<size_t>> parts;
        while (!left.empty()) {
            const size_t x = *left.begin();
            left.erase(x);
            all.insert(*rels[x].plain);
            const auto reads = reach(x, false), read_by = reach(x, true);
            std::set<size_t> one;
            for (const size_t y: reads) {
                if (read_by.contains(y)) {
                    one.insert(*rels[y].plain);
                    all.insert(*rels[y].plain);
                    left.erase(y);
                }
            }
            if (one.empty() && rels[*rels[x].plain].is.best) {
                one.insert(*rels[x].plain);         // it has levels by itself
            }
            if (!one.empty()) {
                parts.push_back(std::move(one));
            }
        }
        if (parts.size() == 1 && parts[0].size() == g.members.size()) {
            return {};
        }
        return regroup(all, parts);
    }

    // The relations of `all` in new groups, one for each of `parts`, and the rest in none. Their
    // rules go from the form they have to the new one; both forms' edges change in one step.
    Expected<void> regroup(const std::set<size_t>& all, const std::vector<std::set<size_t>>& parts)
    {
        struct Moved {
            size_t head;
            uint64_t number;
            std::vector<PlanStep> plain, old;
        };
        std::vector<Moved> rules;
        for (const size_t r: all) {
            for (const uint64_t number: rels[r].rules) {
                auto plain = steps_of(number);
                auto old = form(plain, r);
                rules.push_back({r, number, std::move(plain), std::move(old)});
            }
        }
        const auto times = [&](const Moved& m) { return edges.at(m.number)->rules; };
        std::vector<uint64_t> n;
        for (const auto& m: rules) {
            n.push_back(times(m));
            uses(m.old, body_of(m.head), -int(n.back()));
        }
        // The relations' places.
        const std::vector<uint8_t> was = [&] {
            std::vector<uint8_t> v;
            for (const size_t r: all) {
                v.push_back(rels[r].recursive);
            }
            return v;
        }();
        for (const size_t r: all) {
            if (rels[r].leveled) {
                leave(*rels[r].leveled);
            }
            rels.change(r).recursive = false;
        }
        for (const auto& members: parts) {
            const size_t g = new_group();
            for (const size_t r: members) {
                by_level(r);
                rels.change(r).recursive = true;
                enter(*rels[r].leveled, g);
            }
        }
        for (const size_t r: all) {
            if (rels[r].leveled && !rels[r].recursive) {
                enter(*rels[r].leveled, new_group());       // it has rows to lose
            }
            if (rels[r].leveled) {
                ranks.use(rels[r].node, rels[*rels[r].leveled].node);
            }
        }
        // The facts given.
        size_t i = 0;
        for (const size_t r: all) {
            const bool before = was[i++], now = rels[r].recursive;
            if (before == now || !has[r].given) {
                continue;
            }
            for (const auto& run: has[r].given->runs()) {
                LOGOS_TRY_VOID(move_given(r, run.rows, now));
            }
        }
        const size_t others = renumbered.size();
        for (size_t i = 0; i < rules.size(); i++) {
            const Moved& m = rules[i];
            const auto steps = form(m.plain, m.head);
            const auto weight = int64_t(n[i]);
            uses(steps, body_of(m.head), int(weight));
            // The new ones first: a beginning that both have stays.
            LOGOS_TRY(const auto in, change_edges(steps, weight, m.number));
            LOGOS_TRY(const auto out, change_edges(m.old, -weight));
            (void)out;
            if (in.rule != m.number) {              // the number that its name is expected to have
                rels.change(m.head).rules.erase(m.number);
                renumbered.emplace_back(m.number, in.rule);
            }
        }
        // One may have the number that another had.
        for (size_t i = 0, n = others; i < rules.size() && n < renumbered.size(); i++) {
            if (rules[i].number == renumbered[n].first) {
                rels.change(rules[i].head).rules.insert(renumbered[n++].second);
            }
        }
        ranks.forget_circle();
        requeue();
        return {};
    }

    // ---- Why (docs/datalog-why-design.md)

    Table table_of(size_t relation) const
    {
        Table t;
        for (size_t i = 0; i < rels[relation].orders.size(); i++) {
            t.orders.push_back({rels[relation].orders[i], &has[relation].orders[i].rows});
        }
        return t;
    }

    std::optional<Word> level_of(size_t leveled, std::span<const Word> row) const
    {
        std::optional<Word> level;
        rows_with(rows_of(leveled), row, [&](auto r, int64_t) {
            level = r.back();
            return false;
        });
        return level;
    }

    bool was_given(size_t relation, std::span<const Word> row) const
    {
        const auto& given = has[relation].given;
        return !given || weight_of(*given, row) > 0;
    }

    // Whether the rule's head may be this row: by its constants, before its steps are looked for.
    bool may_give(uint64_t rule, std::span<const std::optional<Word>> row) const
    {
        const Edges::Edge e = *edges.at(rule);
        const Pattern& p = patterns[e.pattern].is;
        for (size_t c = 0; c < row.size(); c++) {
            if (row[c] && p.columns[c].kind == Column::constant && e.consts[p.columns[c].at] != *row[c]) {
                return false;
            }
        }
        return true;
    }

    std::function<ee::Kind(size_t, size_t)> kinds_of_columns() const
    {
        return [this](size_t relation, size_t column) {
            const auto& kinds = rels[relation].is.kinds;
            return column < kinds.size() ? kinds[column] : ee::Kind::number;
        };
    }

    struct Why {
        Explanation out;
        WhyLimits limits;
        std::map<std::pair<size_t, Row>, size_t> node_of;       // rows that have a node
        std::vector<size_t> relations;                          // of the nodes, the circuit's
        Indexes own;
        Indexes& indexes{limits.indexes ? *limits.indexes : own};

        explicit Why(const WhyLimits& l): limits(l), own{.few = l.few} {}
    };
    // The matches of a rule, for the question.
    Search search_of(Why& w, std::span<const PlanStep> steps)
    {
        Search s(steps, [this](size_t r) { return table_of(r); }, kinds_of_columns(), w.indexes, world, limits_left(w));
        if (w.limits.order) {
            s.set_order([this, &w](size_t r, size_t column, Word a, Word b) { return rels[r].id ? w.limits.order(*rels[r].id, column, a, b) : a <=> b; });
        }
        return s;
    }

    size_t add_reason(Why& w, Reason::Kind kind, size_t parent, size_t relation, Cells cells) const
    {
        const auto& r = rels[relation];
        w.out.nodes.push_back({.kind = kind, .parent = parent, .relation = r.id, .cells = std::move(cells), .equal = {}, .what = {}, .kinds = {}});
        if (!r.id) {
            const auto& all = kind == Reason::member ? rels[aggs[*r.values_of].found].is.kinds : r.is.kinds;
            w.out.nodes.back().kinds.assign(all.end() - ptrdiff_t(w.out.nodes.back().cells.size()), all.end());
        }
        w.relations.push_back(relation);
        return w.out.nodes.size() - 1;
    }

    // An absence's relation and cells, as the rule has them.
    std::pair<size_t, Cells> asked_of(size_t relation, Cells cells) const
    {
        const auto& cut = rels[relation].cut;
        if (!cut) {
            return {relation, std::move(cells)};
        }
        Cells of;
        size_t at = 0;
        for (const Column& c: cut->columns) {
            of.push_back(c.kind == Column::fresh ? cells[at++] : c.kind == Column::same ? of[c.at] : std::nullopt);
        }
        return {cut->relation, std::move(of)};
    }

    // Some rows with these cells, by the order that has the longest beginning of them.
    std::vector<Row> rows_like(Why& w, size_t relation, const Cells& cells, size_t most) const
    {
        const auto& orders = rels[relation].orders;
        size_t best = 0, key = 0;
        for (size_t i = 0; i < orders.size(); i++) {
            size_t n = 0;
            while (n < orders[i].size() && cells[orders[i][n]]) {
                n++;
            }
            if (n > key) {
                best = i;
                key = n;
            }
        }
        const Places& columns = orders[best];
        Row prefix;
        for (size_t i = 0; i < key; i++) {
            prefix.push_back(*cells[columns[i]]);
        }
        std::vector<Row> out;
        rows_with(has[relation].orders[best].rows, prefix, [&](std::span<const Word> in, int64_t) {
            if (out.size() == most || w.out.looked == w.limits.rows) {
                return false;
            }
            w.out.looked++;
            Row row(in.size());
            for (size_t i = 0; i < in.size(); i++) {
                row[columns[i]] = in[i];
            }
            if (std::ranges::equal(cells, row, [](const auto& c, Word x) { return !c || *c == x; })) {
                out.push_back(std::move(row));
            }
            return true;
        });
        return out;
    }

    // It is of a recursion that was cut, or rests on one.
    bool unfinished(size_t relation) const
    {
        const auto& r = rels[relation];
        return open.contains(r.node) || waits.contains(r.node) || (r.recursive && open.contains(rels[*r.leveled].node));
    }

    // It asks for one row of the relation, which is not there.
    bool in_vain(Why& w, const PlanStep& s, size_t relation) const
    {
        if (s.pattern.kind != Pattern::match || rels[s.pattern.relation].id != relation) {
            return false;
        }
        Cells row;
        for (const Column& c: s.pattern.columns) {
            if (c.kind != Column::constant) {
                return false;
            }
            row.push_back(s.consts[c.at]);
        }
        return rows_like(w, s.pattern.relation, row, 1).empty();
    }

    Expected<Explanation> why_not(size_t relation, const Cells& cells, const WhyLimits& limits)
    {
        LOGOS_TRY(const bool some, trusted ? Expected<bool>(false) : something_waits());
        if (some) {
            return make_error(ErrorCode::CONFLICT, "something was given or a rule changed since the last step: a step first");
        }
        Why w(limits);
        if (const auto is = rows_like(w, relation, cells, 1); !is.empty()) {
            return why(relation, is[0], limits);
        }
        add_reason(w, Reason::missing, 0, relation, cells);
        struct Near {
            uint64_t rule;
            std::vector<PlanStep> steps;
            Search::Miss miss;
        };
        std::vector<Near> found;
        bool cut = false;
        for (const uint64_t rule: rels[relation].rules) {
            if (!may_give(rule, cells)) {
                w.out.unfit++;
                continue;
            }
            auto steps = steps_of(rule);
            if (limits.unless && std::ranges::any_of(steps, [&](const PlanStep& s) { return in_vain(w, s, *limits.unless); })) {
                continue;
            }
            Search search(steps, [&](size_t r) { return table_of(r); }, kinds_of_columns(), w.indexes, world, limits_left(w));
            LOGOS_TRY(auto miss, search.miss(cells));
            w.out.looked += search.looked();
            cut |= search.cut();
            if (miss) {
                found.push_back({rule, std::move(steps), std::move(*miss)});
            }
            else if (!search.cut()) {
                w.out.unfit++;                  // one variable is asked to be two values
            }
        }
        std::ranges::sort(found, [](const Near& a, const Near& b) {
            return std::tuple(!a.miss.only, b.miss.conditions, a.rule) < std::tuple(!b.miss.only, a.miss.conditions, b.rule);
        });
        w.out.nodes[0].more = found.size() > limits.rules || cut;
        w.out.whole = !cut;
        w.out.nodes[0].what = rels[relation].rules.empty() ? "no rules" : unfinished(relation) ? "unfinished" : "";
        for (const Near& near: std::span(found).first(std::min(found.size(), limits.rules))) {
            const size_t n = add_reason(w, Reason::nearly, 0, relation, cells);
            w.out.nodes[n].rule = near.rule;
            w.out.nodes[n].more = !near.miss.only;
            add_met(w, n, near.steps, near.miss.met, &near.miss.holds);
            add_miss(w, n, near.steps[near.miss.step].pattern, near.miss);
        }
        return std::move(w.out);
    }

    void add_miss(Why& w, size_t parent, const Pattern& p, const Search::Miss& miss) const
    {
        if (miss.computes) {
            w.out.nodes.push_back({.kind = Reason::fails, .parent = parent, .relation = {}, .cells = miss.wanted, .equal = {}, .what = miss.what, .kinds = miss.kinds});
            w.relations.push_back(p.relation);
            return;
        }
        if (p.kind == Pattern::absent) {
            const auto [relation, cells] = asked_of(p.relation, miss.wanted);
            for (const Row& row: rows_like(w, relation, cells, 1)) {
                add_reason(w, Reason::against, parent, relation, Cells(row.begin(), row.end()));
            }
            return;
        }
        const Rel& r = rels[p.relation];
        const size_t n = add_reason(w, Reason::lacks, parent, p.relation, miss.wanted);
        for (size_t c = 0; c < p.columns.size(); c++) {
            if (p.columns[c].kind == Column::same && !miss.wanted[c]) {
                w.out.nodes[n].equal.emplace_back(p.columns[c].at, c);
            }
        }
        size_t from = 0;
        if (r.values_of) {
            w.out.nodes[n].what = NAMES[size_t(aggs[*r.values_of].is->fn)];
            w.out.nodes[n].witnesses = aggs[*r.values_of].is->witnesses.size();
            from = aggs[*r.values_of].is->group.size();         // the group's value is near, not another group's
        }
        const auto known = std::ranges::count_if(miss.wanted, [](const auto& c) { return bool(c); });
        size_t shown = 0;
        for (size_t c = from; c < miss.wanted.size() && shown < w.limits.members && (known > 1 || r.values_of); c++) {
            if (!miss.wanted[c]) {
                continue;
            }
            Cells but = miss.wanted;
            but[c].reset();
            for (const Row& row: rows_like(w, p.relation, but, w.limits.members - shown)) {
                const size_t x = add_reason(w, Reason::near, n, p.relation, Cells(row.begin(), row.end()));
                w.out.nodes[x].what = w.out.nodes[n].what;
                w.out.nodes[x].witnesses = w.out.nodes[n].witnesses;
                shown++;
            }
        }
    }
    static constexpr const char* NAMES[] = {"count", "sum", "mean", "min", "max", "pick"};

    // What a rule's body met, as children of `parent`; of those that hold only.
    void add_met(Why& w, size_t parent, std::span<const PlanStep> steps, const Search::Met& met, const std::vector<uint8_t>* holds = nullptr) const
    {
        for (size_t i = 0; i < steps.size(); i++) {
            const Pattern& p = steps[i].pattern;
            if (steps[i].aside || !p.reads() || (holds && !(*holds)[i])) {
                continue;
            }
            const Rel& r = rels[p.relation];
            if (!r.asked_by.empty() || r.bare_for) {
                continue;                               // the group that an aggregate's body is asked for
            }
            if (p.kind == Pattern::absent) {
                auto [relation, cells] = asked_of(p.relation, Cells(met[i].begin(), met[i].end()));
                add_reason(w, Reason::absent, parent, relation, std::move(cells));
                continue;
            }
            Cells cells(met[i].begin(), met[i].end());
            if (r.values_of) {
                const size_t n = add_reason(w, Reason::aggregate, parent, p.relation, std::move(cells));
                w.out.nodes[n].what = NAMES[size_t(aggs[*r.values_of].is->fn)];
                w.out.nodes[n].witnesses = aggs[*r.values_of].is->witnesses.size();
                continue;
            }
            if (holds) {
                add_reason(w, Reason::holds, parent, p.relation, std::move(cells));
                continue;
            }
            const auto [known, fresh] = w.node_of.emplace(std::pair{p.relation, met[i]}, w.out.nodes.size());
            const size_t n = add_reason(w, fresh ? Reason::deeper : Reason::again, parent, p.relation, std::move(cells));
            w.out.nodes[n].same = fresh ? 0 : known->second;
        }
    }

    // Given or changed since the last step, and not taken back since. `came`: edges that did, which are then not counted.
    Expected<bool> something_waits(std::vector<uint64_t>* came = nullptr)
    {
        if (!began) {
            return true;
        }
        const auto some = [&](const Rows& rows) -> Expected<bool> {
            if (rows.empty()) {
                return false;
            }
            LOGOS_TRY(auto c, copy_of(rows));
            LOGOS_TRY(const auto s, run.sort(std::move(c)));
            return !s.empty();
        };
        for (const auto& [rank, r]: queue) {
            LOGOS_TRY(const bool is, some(has[r].change));
            if (is) {
                return true;
            }
        }
        for (const size_t p: new_edges) {
            if (!came) {
                LOGOS_TRY(const bool is, some(pat_has[p].new_edges));
                if (is) {
                    return true;
                }
                continue;
            }
            LOGOS_TRY(auto c, copy_of(pat_has[p].new_edges));
            LOGOS_TRY(const auto edges, run.sort(std::move(c)));
            for (const auto& f: edges.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    if (v.weights()[i] < 0) {
                        return true;
                    }
                    came->push_back(v.column(v.columns() - 1)[i]);
                }
            }
        }
        return false;
    }

    // Edges that the first step is not to take, for they came after the rows that are to be put back.
    struct Held {
        size_t pattern;
        Rows edges, kids;
    };
    std::vector<Held> held;

    Expected<void> hold(std::span<const uint64_t> numbers)
    {
        const std::unordered_set<uint64_t> those(numbers.begin(), numbers.end());
        for (const size_t id: those.empty() ? std::vector<size_t>() : new_edges) {
            PatHas& p = pat_has.change(id);
            Held h{id, Rows(p.new_edges.columns()), Rows(1)};
            const Rows edges = std::exchange(p.new_edges, Rows(p.new_edges.columns())), kids = std::exchange(p.new_kids, Rows(1));
            std::unordered_set<uint64_t> stay;          // that have an edge which is taken
            for (const auto& f: edges.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    const bool it = those.contains(v.column(v.columns() - 1)[i]);
                    LOGOS_TRY_VOID((it ? h.edges : p.new_edges).append(v, i, i + 1));
                    if (!it) {
                        stay.insert(v.column(0)[i]);
                    }
                }
            }
            for (const auto& f: kids.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    LOGOS_TRY_VOID((stay.contains(v.column(0)[i]) ? p.new_kids : h.kids).append(v, i, i + 1));
                }
            }
            held.push_back(std::move(h));
        }
        std::erase_if(new_edges, [&](size_t id) { return pat_has[id].new_edges.empty(); });
        return {};
    }
    void let_go()
    {
        for (Held& h: held) {
            if (!h.edges.empty()) {
                PatHas& p = pat_has.change(h.pattern);
                if (p.new_edges.empty()) {
                    new_edges.push_back(h.pattern);
                }
                p.new_edges.take(std::move(h.edges));
                p.new_kids.take(std::move(h.kids));
            }
        }
        held.clear();
    }

    Expected<Explanation> why(size_t relation, std::span<const Word> row, const WhyLimits& limits)
    {
        LOGOS_TRY(const bool some, trusted ? Expected<bool>(false) : something_waits());
        if (some) {
            return make_error(ErrorCode::CONFLICT, "something was given or a rule changed since the last step: a step first");
        }
        if (weight_of(rows_of(relation), row) == 0) {
            return make_error(ErrorCode::NOT_FOUND, "no such row in {}", name(relation));
        }
        return explain(relation, row, limits);
    }

    Expected<Explanation> explain(size_t relation, std::span<const Word> row, const WhyLimits& limits)
    {
        Why w(limits);
        w.node_of.emplace(std::pair{relation, Row(row.begin(), row.end())}, 0);
        add_reason(w, Reason::deeper, 0, relation, Cells(row.begin(), row.end()));
        std::vector<uint8_t> below;                 // a row by a rule that ends it
        for (size_t n = 0; n < w.out.nodes.size() && n < limits.nodes; n++) {
            if (limits.ends) {
                const size_t p = w.out.nodes[n].parent;
                below.push_back(n && (below[p] || (w.out.nodes[p].kind == Reason::derived && limits.ends(w.out.nodes[p].rule))));
                if (below[n] && w.out.nodes[n].kind == Reason::deeper && w.out.nodes[n].relation && limits.tells(*w.out.nodes[n].relation)) {
                    continue;
                }
            }
            if (w.out.nodes[n].kind == Reason::deeper) {
                LOGOS_TRY_VOID(why_row(w, n));
            }
            else if (w.out.nodes[n].kind == Reason::aggregate && rels[w.relations[n]].values_of) {
                LOGOS_TRY_VOID(why_value(w, n));
            }
        }
        for (size_t n = 0; n < w.out.nodes.size(); n++) {
            Reason& r = w.out.nodes[n];
            r.more |= r.kind == Reason::aggregate && n >= limits.nodes;
            w.out.whole &= r.kind != Reason::deeper;
        }
        return std::move(w.out);
    }

    Expected<void> why_row(Why& w, size_t node)
    {
        const size_t relation = w.relations[node];
        if (rels[relation].groups_of) {
            return why_group(w, node);
        }
        const Cells cells = w.out.nodes[node].cells;
        Row row;
        for (const auto& c: cells) {
            row.push_back(*c);
        }
        if (was_given(relation, row)) {
            w.out.nodes[node].kind = Reason::given;
            return {};
        }
        // Of the group only rows of lower levels: that is what holds this one up.
        const std::optional<Word> level = rels[relation].recursive ? level_of(*rels[relation].leveled, row) : std::nullopt;
        for (const uint64_t rule: rels[relation].rules) {
            if (!may_give(rule, cells)) {
                continue;
            }
            const auto steps = steps_of(rule);
            std::vector<std::optional<size_t>> lower;
            for (const auto& s: steps) {
                lower.push_back(s.pattern.kind == Pattern::match ? level_in(relation, s.pattern.relation) : std::nullopt);
            }
            Search search = search_of(w, steps);
            bool found = false;
            LOGOS_TRY_VOID(search.run(cells,
                [&](size_t s, std::span<const Word> of) { return !lower[s] || flow::int_of_word(*level_of(*lower[s], of)) < flow::int_of_word(*level); },
                [&](const Search::Met& met, const Row&) {
                    found = true;
                    w.out.nodes[node].kind = Reason::derived;
                    w.out.nodes[node].rule = rule;
                    add_met(w, node, steps, met);
                    return false;
                }));
            w.out.looked += search.looked();
            if (found || search.cut()) {
                return {};
            }
        }
        if (unfinished(relation)) {
            w.out.nodes[node].kind = Reason::left;      // the recursion goes on over what was taken away, and is not there yet
            return {};
        }
        return make_error(ErrorCode::INTERNAL, "no rule gives a row of {} that is there", name(relation));
    }

    uint64_t limits_left(const Why& w) const { return w.limits.rows - std::min(w.limits.rows, w.out.looked); }

    // Some of the rows that an aggregate's value is of; of a min or a max one that has it.
    Expected<void> why_value(Why& w, size_t node)
    {
        const size_t agg = *rels[w.relations[node]].values_of;
        const Aggregate& is = *aggs[agg].is;
        const size_t group = is.shared();
        LOGOS_TRY(auto steps, plan(aggs[agg].rule, symbols, outside));
        resolve(steps);
        Cells head = w.out.nodes[node].cells;
        if (is.adds()) {
            head.assign(rels[aggs[agg].found].is.kinds.size(), {});
            std::copy_n(w.out.nodes[node].cells.begin(), group, head.begin());
        }
        if (is.draws()) {
            // The rows of what was drawn, whatever each weighs.
            head.erase(head.begin() + ptrdiff_t(group));
            head[group].reset();
        }
        // Each match counts, also those that give the same values.
        const bool all = is.adds() || is.draws();
        const size_t most = all ? w.limits.members : 1;
        size_t shown = 0;
        Search search = search_of(w, steps);
        LOGOS_TRY_VOID(search.run(head, [](size_t, auto) { return true; }, [&](const Search::Met& met, const Row& found) {
            if (shown++ == most) {
                w.out.nodes[node].more = true;
                return false;
            }
            const size_t n = add_reason(w, Reason::member, node, w.relations[node], Cells(found.begin() + ptrdiff_t(group), found.end()));
            add_met(w, n, steps, met);
            return all;
        }));
        w.out.nodes[node].more |= search.cut();
        w.out.looked += search.looked();
        return {};
    }

    // Some of the rows that a group's row is of.
    Expected<void> why_group(Why& w, size_t node)
    {
        const Grp& of = grps[*rels[w.relations[node]].groups_of];
        w.out.nodes[node].kind = Reason::aggregate;
        w.out.nodes[node].what = of.is.name;
        Cells head = w.out.nodes[node].cells;
        head.resize(of.is.group);
        head.resize(rels[of.found].is.kinds.size());
        size_t shown = 0;
        for (const uint64_t rule: rels[of.found].rules) {
            const auto steps = steps_of(rule);
            Search search = search_of(w, steps);
            LOGOS_TRY_VOID(search.run(head, [](size_t, auto) { return true; }, [&](const Search::Met& met, const Row& found) {
                if (shown++ >= w.limits.members) {
                    w.out.nodes[node].more = true;
                    return false;
                }
                const size_t n = add_reason(w, Reason::member, node, of.found, Cells(found.begin(), found.end()));
                w.out.nodes[n].rule = rule;
                add_met(w, n, steps, met);
                return true;
            }));
            w.out.nodes[node].more |= search.cut();
            w.out.looked += search.looked();
        }
        return {};
    }

    // The relation that a rule of `head` fills.
    size_t body_of(size_t head) const { return rels[head].recursive ? *rels[head].leveled : head; }

    size_t new_group()
    {
        size_t node;
        if (free_nodes.empty()) {
            node = ranks.add();
        }
        else {
            node = free_nodes.back();
            free_nodes.pop_back();
        }
        size_t g = groups.size();
        if (free_groups.empty()) {
            groups.push_back({node, {}});
            group_has.push_back({});
        }
        else {
            g = free_groups.back();
            free_groups.pop_back();
            groups.change(g) = Group{node, {}};
            group_has.change(g) = {};
        }
        with_node.grow_to(ranks.size());
        with_node.change(node).group = g;
        return g;
    }
    void enter(size_t leveled, size_t group)
    {
        Rel& l = rels.change(leveled);
        l.group = group;
        l.node = groups[group].node;
        Group& g = groups.change(group);
        g.members.push_back(leveled);
        g.best = rels[*l.plain].is.best ? rels[*l.plain].is.best : g.best;
        if (has[leveled].queued) {
            queue_again(leveled);
        }
    }
    void leave(size_t leveled)
    {
        const Rel& l = rels[leveled];
        Group& g = groups.change(l.group);
        ranks.unuse(rels[*l.plain].node, l.node);
        std::erase(g.members, leveled);
        if (g.members.empty()) {
            free_nodes.push_back(g.node);
            free_groups.push_back(l.group);
        }
    }

    // Facts given to a relation, from its own counts to those with levels, or back.
    Expected<void> move_given(size_t relation, BatchView rows, bool to_levels)
    {
        const size_t leveled = *rels[relation].leveled;
        RelHas& r = has.change(relation);
        RelHas& l = has.change(leveled);
        std::vector<Word> row(rows.columns() + 1, flow::word_of_int(0));
        for (size_t i = 0; i < rows.rows(); i++) {
            for (size_t c = 0; c < rows.columns(); c++) {
                row[c] = rows.column(c)[i];
            }
            const int64_t w = to_levels ? rows.weights()[i] : -rows.weights()[i];
            LOGOS_TRY_VOID(l.change.append(row, w));
            LOGOS_TRY_VOID(r.change.append(std::span(row).first(rows.columns()), -w));
        }
        wake(relation);
        wake(leveled);
        return {};
    }

    // `fresh`: if the same went before the step, this is another all the same. What it asks for by rules of our own is not.
    Expected<RuleChange> apply(const ee::Rule& rule, int weight, bool fresh = false)
    {
        LOGOS_TRY(auto steps, plan(rule, symbols, outside));
        resolve(steps);
        if (weight < 0) {
            LOGOS_TRY_VOID(find(form(steps, relation_by(rule.head.rel_id, outside)), rule.loc));
        }
        for (auto& s: steps) {
            if (s.cut) {
                LOGOS_TRY(s.pattern.relation, cut(*s.cut, weight));
            }
            if (s.aggregate && s.aside) {
                LOGOS_TRY_VOID(aggregate(s.aggregate, weight, rels[relation_by(rule.head.rel_id, outside)].stage));
            }
            if (s.aggregate) {
                s.pattern.relation = relation_of(s, aggs[agg_of.at(s.aggregate->text)]);
            }
        }
        const size_t head = relation_by(rule.head.rel_id, outside);
        // A rule that comes again has its number, though its recursion is not closed yet, and so its form another.
        std::optional<uint64_t> number;
        std::string is;
        if (weight < 0 || (!fresh && !went.rules.empty())) {
            is = text_of(steps);
            if (weight > 0) {
                number = had(went.rules, is);
            }
        }
        LOGOS_TRY(const RuleChange change, change_steps(form(std::move(steps), head), head, weight, number, fresh));
        if (weight < 0 && change.times == 0) {
            went.rules[std::move(is)].push_back(change.rule);
        }
        return change;
    }

    void never(uint64_t number)
    {
        went.never.insert(number);
    }

    static std::string text_of(const std::vector<PlanStep>& steps)
    {
        std::string s;
        for (const auto& step: steps) {
            s += step.pattern.text();
            s.append(reinterpret_cast<const char*>(step.consts.data()), step.consts.size() * sizeof(Word));
            s += '\n';
        }
        return s;
    }

    // The relations of a plan's absences and aggregates; those not made yet: no relation's number.
    void resolve(std::vector<PlanStep>& steps) const
    {
        for (auto& s: steps) {
            if (s.aggregate) {
                const size_t* const known = agg_of.get(s.aggregate->text);
                s.pattern.relation = known ? relation_of(s, aggs[*known]) : rels.size();
            }
            if (s.cut) {
                const size_t* const known = cut_of.get(s.cut->text());
                s.pattern.relation = whole(*s.cut) ? s.cut->relation : known ? *known : rels.size();
            }
        }
    }

    // NOT_FOUND unless all the rule's edges are there.
    Expected<void> find(std::span<const PlanStep> steps, ee::Loc loc)
    {
        uint64_t b = 0;
        for (const auto& s: steps) {
            const size_t* const p = pattern_of.get(s.pattern.text());
            const auto e = p ? edges.find(*p, b, s.consts) : std::nullopt;
            if (!e) {
                return make_error(ErrorCode::NOT_FOUND, "{}:{}: there is no such rule to take away", loc.line, loc.column);
            }
            b = s.aside ? b : e->to;
        }
        return {};
    }

    // `head`: the rule's relation, plain.
    Expected<RuleChange> change_steps(std::span<const PlanStep> steps, size_t head, int weight, std::optional<uint64_t> number = {}, bool fresh = false)
    {
        LOGOS_TRY(const auto change, change_edges(steps, weight, number, fresh));
        if (rels[head].id && change.times == uint64_t(weight > 0)) {     // the first, or the last gone
            if (weight < 0) {
                rels.change(head).rules.erase(change.rule);
            }
            else {
                if (!has[head].given) {
                    LOGOS_TRY_VOID(keep_given(has.change(head)));
                }
                rels.change(head).rules.insert(change.rule);
            }
        }
        uses(steps, body_of(head), weight);
        return change;
    }

    // A relation gets its first rule: till now all it has was given.
    Expected<void> keep_given(RelHas& r)
    {
        r.given = table(r.counts.columns());
        for (const auto& run: r.counts.runs()) {
            LOGOS_TRY_VOID(r.given->add(run.rows));
        }
        LOGOS_TRY(auto more, copy_of(r.change));
        LOGOS_TRY(const auto s, run.sort(std::move(more)));
        return add_to(*r.given, s);
    }

    // What the relation with this rule reads by it.
    void uses(std::span<const PlanStep> steps, size_t relation, int weight)
    {
        for (const auto& s: steps) {
            // Who asks for a group is no use of its relation: a group's value depends on the
            // aggregate's body alone. So groups asked for late in a step give the
            // aggregate another turn, and rules of many strata share it.
            if (s.pattern.reads()) {
                count_use(relation, s.pattern.relation, weight, s.pattern.kind == Pattern::absent);
            }
        }
    }

    // One of the base's that went is it again when it comes, however late: an open finds it there.
    std::optional<uint64_t> had_or_based(size_t pattern, uint64_t b, std::span<const Word> consts) const
    {
        if (!went.edges.empty()) {
            if (const auto number = had(went.edges, edge_key(pattern, b, consts))) {
                return number;
            }
        }
        return based(pattern, b, consts);
    }
    std::optional<uint64_t> based(size_t pattern, uint64_t b, std::span<const Word> consts) const
    {
        const auto below = base ? base->edges.find(pattern, b, consts) : std::nullopt;
        return below && !edges.contains(below->to) && !went.never.contains(below->to) ? std::optional(below->to) : std::nullopt;
    }
    // The number that an edge is to have: one of its own, or the base's, where that went and came back.
    std::optional<uint64_t> expected_edge(size_t pattern, uint64_t b, std::span<const Word> consts)
    {
        if (const auto own = expected->of(expected->edges, naming().edge(pattern, b, consts))) {
            return own;
        }
        return based(pattern, b, consts);
    }

    // The rule's edges, `weight` more of each. `number`: the rule's, if it has one already.
    Expected<RuleChange> change_edges(std::span<const PlanStep> steps, int64_t weight, std::optional<uint64_t> number = {}, bool fresh = false)
    {
        uint64_t b = 0;
        RuleChange change;
        for (const auto& s: steps) {
            LOGOS_TRY(const size_t id, pattern(s.pattern));
            auto e = edges.lay(id, b, s.consts);
            if (!e) {
                // What goes and comes before a step is what it was, though a rule of its own is another then, unless it is said not to be.
                const bool last = &s == &steps.back();
                const auto old = expected ? expected_edge(id, b, s.consts)
                               : last && number ? number : last && fresh ? std::nullopt : had_or_based(id, b, s.consts);
                e = edges.add(id, b, s.consts, old ? *old : ++last_b);
                if (touched_edges) {
                    touched_edges->push_back(edges.number(*e));
                }
            }
            const uint64_t to = edges.number(*e), were = edges.rules(*e), are = uint64_t(int64_t(were) + weight);
            edges.set_rules(*e, are);
            change = {to, are};
            if ((were > 0) != (are > 0)) {
                const bool is = are > 0;
                const int sign = is ? 1 : -1;
                std::vector<Word> row{b};
                row.insert(row.end(), s.consts.begin(), s.consts.end());
                row.push_back(to);
                Pat& p = patterns.change(id);
                PatHas& h = pat_has.change(id);
                if (h.new_edges.empty()) {
                    new_edges.push_back(id);
                }
                LOGOS_TRY_VOID(h.new_edges.append(row, sign));
                p.edges = uint64_t(int64_t(p.edges) + sign);
                uint64_t& kids = p.kids[b];
                kids = uint64_t(int64_t(kids) + sign);
                if (kids == uint64_t(is)) {            // the first, or the last gone
                    LOGOS_TRY_VOID(h.new_kids.append(std::span(row).first(1), sign));
                    if (!is) {
                        p.kids.erase(b);
                    }
                }
                if (!is) {
                    if (edges.erase(*e) && touched_edges) {
                        touched_edges->push_back(to);
                    }
                    went.edges[edge_key(id, b, s.consts)].push_back(to);
                    if (expected) {
                        naming().gone(to);
                    }
                }
            }
            if (!s.aside) {
                b = to;
            }
        }
        return change;
    }

    // What a pattern computes. `named`: a head's row with b' before it.
    static Expected<void> make_code(const Pattern& p, bool named, NodePtr& node, std::optional<Function>& function)
    {
        const size_t values = p.values(), m = p.consts, columns = 1 + values + (p.kind == Pattern::head ? m : 0) + p.others;
        Places out = range(0, 1 + values);
        add(out, p.computed);
        std::vector<Call> code = p.code;
        auto keep = p.keep;
        if (p.kind == Pattern::head) {
            // From the net: b', the values, the columns' constants, the others.
            const auto place = [&](uint32_t r) { return r > values ? r + uint32_t(m) : r; };
            for (auto& c: code) {
                std::ranges::transform(c.args, c.args.begin(), place);
            }
            out.clear();
            if (named) {
                out.push_back(0);
            }
            for (const auto& c: p.columns) {
                out.push_back(uint32_t(c.kind == Column::key ? 1 + c.at : c.kind == Column::constant ? 1 + values + c.at
                                                                                                     : place(p.computed[c.at])));
            }
        }
        if (const auto ops = as_select(code)) {
            return Runner::describe(node, flow::describe_select(columns, {}, *ops, keep, out));
        }
        function.emplace(columns, std::move(code), keep, std::move(out));
        return {};
    }

    // ---- A step

    // What rules give a head, kept by the rule for whoever watches; the rows without it.
    Expected<Rows> named(size_t id, const Rows& rows)
    {
        const Pattern& p = patterns[id].is;
        PatNodes& nodes = this->nodes(id);
        if (!nodes.named_code && !nodes.named_function) {
            LOGOS_TRY_VOID(make_code(p, true, nodes.named_code, nodes.named_function));
        }
        Rows with(1);
        if (nodes.named_function) {
            LOGOS_TRY(with, nodes.named_function->run(rows, world, run));
        }
        else {
            LOGOS_TRY(with, run.select(nodes.named_code, rows));
        }
        const size_t n = with.columns();
        NodePtr& unnamed = Runner::at(any().unnamed, n);
        if (!unnamed) {
            LOGOS_TRY_VOID(Runner::describe(unnamed, flow::describe_select(n, {}, {}, {}, range(1, n))));
        }
        LOGOS_TRY(auto plain, run.select(unnamed, with));
        // A recursion's row without its level, which is no part of it.
        size_t head = p.relation, columns = n;
        if (rels[head].plain) {
            head = *rels[head].plain;
            columns--;
            NodePtr& unleveled = Runner::at(any().unleveled, n);
            if (!unleveled) {
                LOGOS_TRY_VOID(Runner::describe(unleveled, flow::describe_select(n, {}, {}, {}, range(0, columns))));
            }
            LOGOS_TRY(with, run.select(unleveled, with));
        }
        if (rels[head].id && !with.empty()) {
            gave.try_emplace(head, columns).first->second.take(std::move(with));
        }
        return plain;
    }

    // The relation's stage.
    void set_stage(size_t relation, size_t stage)
    {
        if (rels[relation].stage == stage) {
            return;
        }
        rels.change(relation).stage = stage;
        if (const auto leveled = rels[relation].leveled) {
            set_stage(*leveled, stage);
        }
        if (has[relation].queued) {
            queue_again(relation);
        }
    }

    void wake(size_t relation)
    {
        RelHas& r = has.change(relation);
        if (!r.queued) {
            r.queued = rank_of(relation);
            queue.emplace(*r.queued, relation);
        }
    }

    bool complete(size_t relation) const { return done_rank && rank_of(relation) <= *done_rank; }

    Rows& fresh_tokens(size_t width)
    {
        while (new_tokens.size() <= width) {
            new_tokens.emplace_back(new_tokens.size() + 1);
        }
        return new_tokens[width];
    }

    // The parts of sorted rows that begin with one pattern.
    template <typename Fn>
    Expected<void> each_pattern(const Rows& sorted, Fn&& fn)
    {
        std::optional<size_t> id;
        Rows part(sorted.columns());
        for (const auto& f: sorted.frames()) {
            const BatchView v = f.view();
            const Word* p = v.column(0);
            for (size_t i = 0; i < v.rows();) {
                size_t j = i + 1;
                while (j < v.rows() && p[j] == p[i]) {
                    j++;
                }
                if (id && *id != p[i]) {
                    LOGOS_TRY_VOID(fn(*id, part));
                    part.clear();
                }
                id = size_t(p[i]);
                LOGOS_TRY_VOID(part.append(v, i, j));
                i = j;
            }
        }
        if (id) {
            LOGOS_TRY_VOID(fn(*id, part));
        }
        return {};
    }

    // Tokens and facts that met by the key: (pattern, b, key, others, the facts' other columns).
    Expected<void> meet(Rows met)
    {
        LOGOS_TRY(auto sorted, run.sort(std::move(met)));
        return each_pattern(sorted, [&](size_t id, const Rows& part) -> Expected<void> {
            doing = id;
            NodePtr& met = nodes(id).met;
            if (!met) [[unlikely]] {
                LOGOS_TRY_VOID(describe_met(id, met));
            }
            LOGOS_TRY(auto rows, run.select(met, part));
            return by_net(id, std::move(rows));
        });
    }

    // (pattern, b, constants, values, new values) by the net.
    Expected<void> by_net(size_t id, Rows rows)
    {
        const Pattern& p = patterns[id].is;
        const size_t m = p.consts, all = p.edge_consts(), values = p.values(), left = 2 + m + values;
        LOGOS_TRY(auto s, run.sort(std::move(rows)));
        Places out{uint32_t(left + 2 + all)};
        add(out, range(2 + m, left));
        add(out, range(left + 2 + m, left + 2 + all));
        LOGOS_TRY(auto t, run.join(nodes(id).met_net, s, net(all), 2 + m, out));
        return finish(id, std::move(t));
    }

    // (b', values, new values, the other constants): what the pattern computes, and where it goes.
    Expected<void> finish(size_t id, Rows rows)
    {
        if (rows.empty()) {
            return {};
        }
        const Pattern& p = patterns[id].is;
        if (watching && p.kind == Pattern::head) {
            LOGOS_TRY(rows, named(id, rows));
        }
        else {
            PatNodes& nodes = this->nodes(id);
            if (!nodes.coded) [[unlikely]] {
                if (!p.code.empty() || !p.computed.empty() || p.keep || p.kind == Pattern::head) {
                    LOGOS_TRY_VOID(make_code(p, false, nodes.code, nodes.function));
                }
                nodes.coded = true;
            }
            if (nodes.function) {
                LOGOS_TRY(rows, nodes.function->run(rows, world, run));
            }
            else if (nodes.code) {
                LOGOS_TRY(rows, run.select(nodes.code, rows));
            }
        }
        if (p.kind == Pattern::head) {
            if (!rows.empty()) {
                has.change(p.relation).change.take(std::move(rows));
                wake(p.relation);
            }
            return {};
        }
        if (p.kind == Pattern::absent) {
            rows.negate();              // where a fact is there, the token is taken back
        }
        fresh_tokens(p.values_out()).take(std::move(rows));
        return {};
    }

    // The tokens of an absence whose relation is complete go on; `finish` takes some back.
    Expected<void> pass(size_t id)
    {
        if (pat_has[id].passing.empty()) {
            return {};
        }
        const Pattern& p = patterns[id].is;
        const size_t w = p.width, m = p.consts;
        LOGOS_TRY(auto rows, run.sort(std::exchange(pat_has.change(id).passing, Rows(2 + w))));
        Places out{uint32_t(2 + w + 2 + m)};
        add(out, range(2, 2 + w));
        LOGOS_TRY(auto t, run.join(nodes(id).pass_net, rows, net(m), 2, out));
        fresh_tokens(w).take(std::move(t));
        return {};
    }

    // Whether the table has many rows of some key of these sorted ones: seldom, so asked first.
    bool many_of(const Rows& rows, const Arrangement& table, size_t key) const noexcept
    {
        if (table.rows() <= options.many) {
            return false;
        }
        for (const auto& f: rows.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                if ((i == 0 || !equal(v, i - 1, i, key)) && table.more(v, i, key, options.many)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Sorted rows by whether the table has many of their key.
    Expected<std::pair<Rows, Rows>> split(const Rows& rows, const Arrangement& table, size_t key)
    {
        std::pair<Rows, Rows> out(Rows(rows.columns()), Rows(rows.columns()));
        for (const auto& f: rows.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows();) {
                size_t j = i + 1;
                while (j < v.rows() && equal(v, i, j, key)) {
                    j++;
                }
                LOGOS_TRY_VOID((table.more(v, i, key, options.many) ? out.second : out.first).append(v, i, j));
                i = j;
            }
        }
        return out;
    }

    static bool equal(BatchView v, size_t i, size_t j, size_t key) noexcept
    {
        for (size_t c = 0; c < key; c++) {
            if (v.column(c)[i] != v.column(c)[j]) {
                return false;
            }
        }
        return true;
    }

    // The tokens held for a reading, its relation complete.
    Expected<void> take_waiting(size_t id)
    {
        if (read_has[id].held.empty()) {
            return {};
        }
        const Reading& g = readings[id];
        LOGOS_TRY(auto held, run.sort(std::exchange(read_has.change(id).held, Rows(2 + g.width))));
        doing.reset();
        reading = id;
        LOGOS_TRY_VOID(add_to(At{At::waiting, uint32_t(id)}, held));
        const size_t k = g.key.size(), n = rels[g.relation].is.kinds.size();
        Rows few(2 + g.width), many(2 + g.width);
        if (const Arrangement& facts = facts_of(g); g.constants && many_of(held, facts, k)) {
            LOGOS_TRY(auto parts, split(held, facts, k));
            few = std::move(parts.first);
            many = std::move(parts.second);
        }
        else {
            few = std::move(held);
        }
        if (!many.empty()) {
            LOGOS_TRY_VOID(tokens_by_edges(g, many, few));
            LOGOS_TRY(few, run.sort(std::move(few)));
        }
        Places out{uint32_t(k), uint32_t(k + 1)};
        add(out, range(0, k));
        add(out, range(k + 2, 2 + g.width));
        add(out, range(2 + g.width + k, 2 + g.width + n));
        LOGOS_TRY(auto met, run.join(read_nodes(id).tokens, few, facts_of(g), k, out));
        return meet(std::move(met));
    }
    // Its relation's rows by its key. No reference outlives a new order of the relation.
    const Arrangement& facts_of(const Reading& g) const { return has[g.relation].orders[g.order].rows; }

    // Tokens (key, pattern, b, others) whose key has many facts: those with fewer edges go by the
    // edges' constants, the others to `rest`.
    Expected<void> tokens_by_edges(const Reading& g, const Rows& many, Rows& rest)
    {
        const size_t k = g.key.size(), w = g.width;
        const Arrangement& facts = facts_of(g);
        std::map<size_t, Rows> far;             // by pattern: (pattern, b, values)
        LOGOS_TRY(auto one, flow::take_frame(2 + w, 1));
        one.frame().set_rows(1);
        for (const auto& f: many.frames()) {
            const BatchView v = f.view();
            size_t of_key = 0;
            for (size_t i = 0; i < v.rows(); i++) {
                if (i == 0 || !equal(v, i - 1, i, k)) {
                    of_key = facts.count(v, i, k);
                }
                const size_t id = size_t(v.column(k)[i]);
                const Pat& p = patterns[id];
                std::vector<Word> row(2 + w);
                row[0] = id;
                row[1] = v.column(k + 1)[i];
                for (size_t x = 0; x < w; x++) {
                    row[2 + x] = v.column(p.place[x] < k ? p.place[x] : p.place[x] + 2)[i];
                }
                for (size_t c = 0; c < 2; c++) {
                    one.frame().column(c)[0] = row[c];
                }
                if (p.is.consts == 0 || net(p.is.edge_consts()).count(one.view(), 0, 2) >= of_key) {
                    LOGOS_TRY_VOID(rest.append(v, i, i + 1));
                    continue;
                }
                LOGOS_TRY_VOID(far.try_emplace(id, 2 + w).first->second.append(row, v.weights()[i]));
            }
        }
        flow::give_frame(std::move(one));
        for (auto& [id, rows]: far) {
            LOGOS_TRY(auto sorted, run.sort(std::move(rows)));
            LOGOS_TRY_VOID(by_edges(id, sorted));
        }
        return {};
    }

    // The tokens held for a pattern without a key, with the relation as it is now.
    Expected<void> take_held(size_t id)
    {
        if (pat_has[id].held.empty()) {
            return {};
        }
        LOGOS_TRY(auto held, run.sort(std::exchange(pat_has.change(id).held, Rows(2 + patterns[id].is.width))));
        return by_edges(id, held);
    }

    // Tokens (pattern, b, values) by their edges, then the facts.
    Expected<void> by_edges(size_t id, const Rows& sorted)
    {
        const Pattern& p = patterns[id].is;
        const size_t w = p.width, m = p.consts, all = p.edge_consts(), left = 2 + w;
        doing = id;
        Places out;
        for (const uint32_t c: columns_of(p, Column::key)) {
            out.push_back(2 + p.columns[c].at);
        }
        add(out, range(left + 2, left + 2 + m));
        out.push_back(uint32_t(left + 2 + all));
        add(out, range(2, left));
        add(out, range(left + 2 + m, left + 2 + all));
        LOGOS_TRY(auto rows, run.join(nodes(id).held_net, sorted, net(all), 2, out));
        return exact(id, std::move(rows));
    }

    // (key, constants, b', values, the other constants) with the facts of that key and constants.
    Expected<void> exact(size_t id, Rows rows)
    {
        if (rows.empty()) {
            return {};
        }
        if (!patterns[id].exact) {
            const Pattern& p = patterns[id].is;
            Places first = columns_of(p, Column::key);
            add(first, columns_of(p, Column::constant));
            LOGOS_TRY(const size_t order, order_of(p.relation, first));
            patterns.change(id).exact = order;
        }
        const Pattern& p = patterns[id].is;
        PatNodes& nodes = this->nodes(id);
        const size_t first = p.key_columns() + p.consts, left = rows.columns(), n = p.columns.size();
        LOGOS_TRY(auto s, run.sort(std::move(rows)));
        Places out = range(first, left);
        add(out, range(left + first, left + n));
        LOGOS_TRY(auto met, run.join(nodes.exact_facts, s, has[p.relation].orders[*patterns[id].exact].rows, first, out));
        if (met.empty()) {
            return {};
        }
        if (!nodes.exact_out) [[unlikely]] {
            LOGOS_TRY_VOID(describe_exact(id, nodes.exact_out));
        }
        LOGOS_TRY(auto t, run.select(nodes.exact_out, met));
        return finish(id, std::move(t));
    }

    // Changed facts, in the reading's order, whose key has many tokens waiting: for each pattern
    // the tokens by the key, or those of the edges of the fact's constants.
    Expected<void> facts_by_edges(size_t reading, const Rows& many)
    {
        const Reading& g = readings[reading];
        const Arrangement& waiting_ = read_has[reading].waiting;
        const size_t k = g.key.size(), n = rels[g.relation].is.kinds.size();
        for (const size_t id: g.patterns) {
            const Pat& p = patterns[id];
            if (p.edges == 0) {
                continue;
            }
            PatNodes& nodes = this->nodes(id);
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), fresh = p.is.fresh;
            if (!nodes.far) {
                // (pattern, constants, key, new values).
                const Places constant = columns_of(p.is, Column::constant);
                const Places& columns = rels[g.relation].orders[g.order];
                Places where(n), out;
                for (uint32_t i = 0; i < n; i++) {
                    where[columns[i]] = i;
                }
                for (const uint32_t c: constant) {
                    out.push_back(where[c]);
                }
                add(out, range(0, k));
                Equal equal;
                fact_columns(p.is, where, equal, out);
                LOGOS_TRY_VOID(Runner::describe(nodes.far, describe_equal(n, equal, out)));
            }
            LOGOS_TRY(const auto facts, run.select(nodes.far, many));
            if (facts.empty()) {
                continue;
            }
            LOGOS_TRY_VOID(want_by_consts(id));
            Rows by_key(k + 1 + m + fresh), by_consts(1 + m + k + fresh);
            LOGOS_TRY(auto a, flow::take_frame(by_key.columns(), 1));
            LOGOS_TRY(auto b, flow::take_frame(by_consts.columns(), 1));
            a.frame().set_rows(1);
            b.frame().set_rows(1);
            for (const auto& f: facts.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    const auto put = [&](size_t in_a, size_t in_b, Word x) {
                        a.frame().column(in_a)[0] = x;
                        b.frame().column(in_b)[0] = x;
                    };
                    put(k, 0, id);
                    for (size_t c = 0; c < m; c++) {
                        put(k + 1 + c, 1 + c, v.column(c)[i]);
                    }
                    for (size_t c = 0; c < k; c++) {
                        put(c, 1 + m + c, v.column(m + c)[i]);
                    }
                    for (size_t c = 0; c < fresh; c++) {
                        put(k + 1 + m + c, 1 + m + k + c, v.column(m + k + c)[i]);
                    }
                    a.frame().weights()[0] = b.frame().weights()[0] = v.weights()[i];
                    const size_t waiting = waiting_.count(a.view(), 0, k + 1);
                    if (waiting == 0) {
                        continue;
                    }
                    if (m > 0 && net_by_consts(all).count(b.view(), 0, 1 + m) < waiting) {
                        LOGOS_TRY_VOID(by_consts.append(b.view(), 0, 1));
                    }
                    else {
                        LOGOS_TRY_VOID(by_key.append(a.view(), 0, 1));
                    }
                }
            }
            flow::give_frame(std::move(a));
            flow::give_frame(std::move(b));
            if (!by_key.empty()) {
                const size_t left = by_key.columns();
                LOGOS_TRY(auto s, run.sort(std::move(by_key)));
                Places out{uint32_t(k), uint32_t(left + k + 1)};
                add(out, range(k + 1, k + 1 + m));
                for (size_t x = 0; x < w; x++) {
                    out.push_back(uint32_t(left + (p.place[x] < k ? p.place[x] : p.place[x] + 2)));
                }
                add(out, range(k + 1 + m, left));
                LOGOS_TRY(auto met, run.join(nodes.far_waiting, s, waiting_, k + 1, out));
                LOGOS_TRY_VOID(by_net(id, std::move(met)));
            }
            if (!by_consts.empty()) {
                // The edges: (key, pattern, b, b', new values, the other constants).
                const size_t left = by_consts.columns();
                LOGOS_TRY(auto s, run.sort(std::move(by_consts)));
                Places out = range(1 + m, 1 + m + k);
                out.push_back(0);
                out.push_back(uint32_t(left + 1 + m));
                out.push_back(uint32_t(left + 2 + m));
                add(out, range(1 + m + k, left));
                add(out, range(left + 3 + m, left + 3 + all));
                LOGOS_TRY(auto hit, run.join(nodes.far_net, s, net_by_consts(all), 1 + m, out));
                LOGOS_TRY(auto sorted, run.sort(std::move(hit)));
                const size_t l = k + 3 + fresh + p.is.others;
                Places token{uint32_t(k + 2)};
                for (size_t x = 0; x < w; x++) {
                    token.push_back(uint32_t(l + (p.place[x] < k ? p.place[x] : p.place[x] + 2)));
                }
                add(token, range(k + 3, l));
                LOGOS_TRY(auto t, run.join(nodes.far_tokens, sorted, waiting_, k + 2, token));
                LOGOS_TRY_VOID(finish(id, std::move(t)));
            }
        }
        return {};
    }

    // The pattern's edges in net_by_consts, from now on.
    Expected<void> want_by_consts(size_t id)
    {
        if (patterns[id].by_consts) {
            return {};
        }
        patterns.change(id).by_consts = true;
        if (logging) {
            made_by_consts.push_back(id);
        }
        const size_t m = patterns[id].is.consts, all = patterns[id].is.edge_consts();
        Rows self(1);
        const Word one[1] = {id};
        LOGOS_TRY_VOID(self.append(one, 1));
        Places out{1};
        add(out, range(3, 3 + m));
        out.push_back(2);
        out.push_back(uint32_t(3 + all));
        add(out, range(3 + m, 3 + all));
        NodePtr join;
        LOGOS_TRY(auto rows, run.join(join, self, net(all), 1, out));
        LOGOS_TRY(auto sorted, run.sort(std::move(rows)));
        return add_to(At{At::net_by_consts, uint32_t(all)}, sorted);
    }

    // The changed tokens to their tables and to the patterns that continue them, until there
    // are none: those that wait for a relation not yet complete are held.
    Expected<void> settle()
    {
        for (bool some = true; some;) {
            some = false;
            for (size_t w = 0; w < new_tokens.size(); w++) {
                if (new_tokens[w].empty()) {
                    continue;
                }
                some = true;
                LOGOS_TRY(auto t, run.sort(std::exchange(new_tokens[w], Rows(1 + w))));
                stats.tokens += t.size();
                LOGOS_TRY_VOID(add_to(At{At::tokens, uint32_t(w)}, t));
                Places out{uint32_t(1 + w + 1), 0};
                add(out, range(1, 1 + w));
                LOGOS_TRY(auto routed, run.join(Runner::at(any().token_kids, w), t, kids(), 1, out));
                LOGOS_TRY(auto sorted, run.sort(std::move(routed)));
                LOGOS_TRY_VOID(each_pattern(sorted, [&](size_t id, const Rows& part) { return route(id, part); }));
            }
        }
        return {};
    }

    // Changed tokens (pattern, b, values) of one pattern.
    Expected<void> route(size_t id, const Rows& part)
    {
        const Pattern& p = patterns[id].is;
        PatNodes& nodes = this->nodes(id);
        const size_t w = p.width, all = p.edge_consts();
        if (!p.reads()) {
            Places out{uint32_t(2 + w + 2 + all)};
            add(out, range(2, 2 + w));
            add(out, range(2 + w + 2, 2 + w + 2 + all));
            LOGOS_TRY(auto rows, run.join(nodes.token_net, part, net(all), 2, out));
            return finish(id, std::move(rows));
        }
        const bool now = complete(p.relation);
        const auto keep = [&](Rows& in) -> Expected<void> {
            for (const auto& f: part.frames()) {
                LOGOS_TRY_VOID(in.append(f.view(), 0, f.rows()));
            }
            return {};
        };
        if (p.kind == Pattern::absent) {
            LOGOS_TRY_VOID(keep(pat_has.change(id).passing));
            if (now) {
                LOGOS_TRY_VOID(pass(id));
            }
        }
        if (p.key_columns() == 0) {
            LOGOS_TRY_VOID(keep(pat_has.change(id).held));
            if (now) {
                return take_held(id);
            }
        }
        else {
            if (!nodes.to_wait) [[unlikely]] {
                LOGOS_TRY_VOID(describe_wait(id, nodes.to_wait));
            }
            LOGOS_TRY(auto rows, run.select(nodes.to_wait, part));
            const size_t reading = patterns[id].reading;
            read_has.change(reading).held.take(std::move(rows));
            if (now) {
                return take_waiting(reading);
            }
        }
        wake(p.relation);
        return {};
    }

    // The edges that come and go meet the state before the step.
    Expected<void> take_edges()
    {
        std::vector<size_t> all_patterns = std::exchange(new_edges, {});
        if (!began) {
            const std::set<size_t> own(all_patterns.begin(), all_patterns.end());
            for (const auto& [id, edges]: base->first) {
                if (!own.contains(id)) {
                    all_patterns.push_back(id);
                }
            }
        }
        for (const size_t id: all_patterns) {
            const Pat& p = patterns[id];
            PatNodes& nodes = this->nodes(id);
            doing = id;
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), n = p.is.columns.size();
            LOGOS_TRY(auto kid_rows, run.sort(std::exchange(pat_has.change(id).new_kids, Rows(1))));
            LOGOS_TRY(const auto own_rows, run.sort(std::exchange(pat_has.change(id).new_edges, Rows(2 + all))));
            // The base's are in the net, and of them only these find anything: one that was taken away since is none.
            Rows both(2 + all);
            const Rows* const its = began ? nullptr : of(base->first, id);
            if (its) {
                LOGOS_TRY(both, copy_of(own_rows));
                LOGOS_TRY(auto more, copy_of(*its));
                both.take(std::move(more));
                LOGOS_TRY(both, run.sort(std::move(both)));
            }
            const Rows& rows = its ? both : own_rows;
            // (b, constants, the others, b') with the tokens (b, values).
            const Places consts = range(1, 1 + m), others = range(1 + m, 1 + all), values = range(2 + all + 1, 2 + all + 1 + w),
                         to{uint32_t(1 + all)};
            if (p.is.kind == Pattern::absent) {
                Places out = to;
                add(out, values);
                LOGOS_TRY(auto t, run.join(nodes.pass_edges, rows, tokens(w), 1, out));
                fresh_tokens(w).take(std::move(t));
            }
            if (!p.is.reads()) {
                Places out = to;
                add(out, values);
                add(out, consts);
                add(out, others);
                LOGOS_TRY(auto t, run.join(nodes.edge_tokens, rows, tokens(w), 1, out));
                LOGOS_TRY_VOID(finish(id, std::move(t)));
            }
            else {
                // (key, constants, b', values, the others).
                Places out;
                for (const uint32_t c: columns_of(p.is, Column::key)) {
                    out.push_back(values[p.is.columns[c].at]);
                }
                const size_t k = out.size();
                add(out, consts);
                add(out, to);
                add(out, values);
                add(out, others);
                LOGOS_TRY(auto t, run.join(nodes.edge_tokens, rows, tokens(w), 1, out));
                if (k > 0) {
                    const Reading& g = readings[p.reading];
                    LOGOS_TRY(auto s, run.sort(std::move(t)));
                    Rows few(s.columns());
                    t = Rows(s.columns());
                    if (const Arrangement& facts = facts_of(g); m > 0 && many_of(s, facts, k)) {
                        LOGOS_TRY(auto parts, split(s, facts, k));
                        few = std::move(parts.first);
                        t = std::move(parts.second);
                    }
                    else {
                        few = std::move(s);
                    }
                    const size_t left = few.columns(), after = k + m;
                    Places met = range(after, after + 1 + w);
                    add(met, range(k, after));
                    add(met, range(after + 1 + w, left));
                    add(met, range(left + k, left + n));
                    LOGOS_TRY(auto f, run.join(nodes.edge_facts, few, facts_of(g), k, met));
                    if (!f.empty()) {
                        if (!nodes.edge_out) {
                            LOGOS_TRY_VOID(describe_edge_out(id, nodes.edge_out));
                        }
                        LOGOS_TRY(auto r, run.select(nodes.edge_out, f));
                        LOGOS_TRY_VOID(finish(id, std::move(r)));
                    }
                }
                LOGOS_TRY_VOID(exact(id, std::move(t)));
                if (k > 0) {
                    // The tokens of a first or last edge begin or cease to wait.
                    Places kid{0};
                    add(kid, range(2, 2 + w));
                    LOGOS_TRY(auto waits, run.join(nodes.kid_tokens, kid_rows, tokens(w), 1, kid));
                    if (!waits.empty()) {
                        if (!nodes.kid_wait) {
                            LOGOS_TRY_VOID(describe_kid_wait(id, nodes.kid_wait));
                        }
                        LOGOS_TRY(auto r, run.select(nodes.kid_wait, waits));
                        LOGOS_TRY(auto sorted, run.sort(std::move(r)));
                        LOGOS_TRY_VOID(add_to(At{At::waiting, uint32_t(patterns[id].reading)}, sorted));
                    }
                }
            }
            LOGOS_TRY_VOID(enter_net(id, own_rows, kid_rows));
        }
        return {};
    }
    static const Rows* of(const std::map<size_t, Rows>& rows, size_t id)
    {
        const auto it = rows.find(id);
        return it == rows.end() ? nullptr : &it->second;
    }

    // A pattern's edges (b, constants, the others, b') that come and go, and the tokens that get their first or lose their last one,
    // in the tables of the net.
    Expected<void> enter_net(size_t id, const Rows& rows, const Rows& kid_rows)
    {
        const size_t m = patterns[id].is.consts, all = patterns[id].is.edge_consts();
        const bool by_consts_too = patterns[id].by_consts;
        Rows by_b(3 + all), by_consts(3 + all), new_kids(2);
        std::vector<Word> row(3 + all);
        for (const auto& f: rows.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                row[0] = id;
                for (size_t c = 0; c < 2 + all; c++) {
                    row[1 + c] = v.column(c)[i];
                }
                LOGOS_TRY_VOID(by_b.append(row, v.weights()[i]));
                if (by_consts_too) {
                    for (size_t c = 0; c < m; c++) {
                        row[1 + c] = v.column(1 + c)[i];
                    }
                    row[1 + m] = v.column(0)[i];
                    row[2 + m] = v.column(1 + all)[i];
                    for (size_t c = m; c < all; c++) {
                        row[3 + c] = v.column(1 + c)[i];
                    }
                    LOGOS_TRY_VOID(by_consts.append(row, v.weights()[i]));
                }
            }
        }
        for (const auto& f: kid_rows.frames()) {
            for (size_t i = 0; i < f.rows(); i++) {
                const Word kid[2] = {f.view().column(0)[i], id};
                LOGOS_TRY_VOID(new_kids.append(kid, f.view().weights()[i]));
            }
        }
        LOGOS_TRY(const auto a, run.sort(std::move(by_b)));
        LOGOS_TRY_VOID(add_to(At{At::net, uint32_t(all)}, a));
        LOGOS_TRY(const auto b, run.sort(std::move(by_consts)));
        LOGOS_TRY_VOID(add_to(At{At::net_by_consts, uint32_t(all)}, b));
        LOGOS_TRY(const auto c, run.sort(std::move(new_kids)));
        return add_to(At{At::kids}, c);
    }

    // The first `g` columns of the rows, that are sorted, each once more.
    static Expected<void> groups_in(const Rows& change, size_t g, Rows& touched)
    {
        std::vector<Word> group(g);
        bool any = false;
        for (const auto& f: change.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                bool same = any;
                for (size_t c = 0; c < g; c++) {
                    same = same && group[c] == v.column(c)[i];
                    group[c] = v.column(c)[i];
                }
                any = true;
                if (!same) {
                    LOGOS_TRY_VOID(touched.append(group, 1));
                }
            }
        }
        return {};
    }

    // The values of the groups that a step touched, the old ones taken back.
    Expected<void> reduce(size_t id, size_t relation)
    {
        const Agg& a = aggs[id];
        if (a.is->draws()) {
            return draw(id, relation);
        }
        AggHas& h = agg_has.change(id);
        RelHas& values = has.change(relation);
        AggNodes& nodes = agg_nodes(id);
        const size_t g = a.is->group.size(), n = rels[relation].is.kinds.size();
        const Rows change = std::exchange(h.change, Rows(h.change.columns()));
        Rows touched = std::exchange(h.touched, Rows(g));
        std::vector<Word> row(h.table.columns());
        LOGOS_TRY_VOID(groups_in(change, g, touched));
        LOGOS_TRY(touched, run.sort(std::move(touched)));
        touched.once();
        LOGOS_TRY(auto old, run.join(nodes.before, touched, values.orders[0].rows, g, range(g, g + n)));
        old.negate();
        values.change.take(std::move(old));

        if (a.is->adds()) {
            Rows parts(g + 1);
            for (const auto& f: change.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    for (size_t c = 0; c < g; c++) {
                        row[c] = v.column(c)[i];
                    }
                    Expected<void> r;
                    Total::parts(*a.is, a.is->target ? v.column(g)[i] : 0, v.weights()[i], [&](Word part, int64_t w) {
                        row[g] = part;
                        if (r) {
                            r = parts.append(row, w);
                        }
                    });
                    LOGOS_TRY_VOID(std::move(r));
                }
            }
            LOGOS_TRY(auto sorted, run.sort(std::move(parts)));
            LOGOS_TRY_VOID(add_to(At{At::group, uint32_t(id)}, sorted));
        }
        else {
            LOGOS_TRY_VOID(add_to(At{At::group, uint32_t(id)}, change));
        }

        LOGOS_TRY(auto met, run.join(nodes.there, touched, rows_of(a.asked), g, range(0, g)));
        LOGOS_TRY(const auto there, run.sort(std::move(met)));
        if (there.empty()) {
            return {};
        }
        if (!a.is->adds() && a.is->target != ee::Kind::symbol) {
            LOGOS_TRY(auto best, run.extreme(nodes.extreme, there, h.table, g, a.is->fn == AggFn::max));
            // The least witnesses of equal ones: they stand first, unless a word's order is not its text's.
            const bool first = a.is->fn == AggFn::min && !std::ranges::contains(a.is->witnesses, ee::Kind::symbol);
            if (a.is->witnesses.empty() || first || best.empty()) {
                values.change.take(std::move(best));
                return {};
            }
            Rows of(g + 1);
            for (const auto& f: best.frames()) {
                for (size_t i = 0; i < f.rows(); i++) {
                    for (size_t c = 0; c <= g; c++) {
                        row[c] = f.view().column(c)[i];
                    }
                    LOGOS_TRY_VOID(of.append(std::span(row).first(g + 1), 1));
                }
            }
            LOGOS_TRY(auto ties, run.join(nodes.parts, of, h.table, g + 1, range(g + 1, g + 1 + h.table.columns())));
            LOGOS_TRY(const auto equal, run.sort(std::move(ties)));
            return by_text(a, equal, values);
        }
        LOGOS_TRY(auto all, run.join(nodes.parts, there, h.table, g, range(g, g + h.table.columns())));
        LOGOS_TRY(const auto rows, run.sort(std::move(all)));
        return a.is->adds() ? totals(a, there, rows, values) : by_text(a, rows, values);
    }

    // A pick's values: for the groups whose rows changed what each number draws, and what the numbers that are new draw. The table's rows are
    // (group, hash, witnesses), the weights to draw by their weights, which add up as a relation's do (docs/deem-pick-design.md, 3).
    Expected<void> draw(size_t id, size_t relation)
    {
        const Agg& a = aggs[id];
        AggHas& h = agg_has.change(id);
        RelHas& values = has.change(relation);
        AggNodes& nodes = agg_nodes(id);
        const size_t g = a.is->shared(), n = rels[relation].is.kinds.size(), own = a.is->witnesses.size();
        const Rows change = std::exchange(h.change, Rows(h.change.columns()));
        Rows touched = std::exchange(h.touched, Rows(g + 1)), groups(g);
        LOGOS_TRY_VOID(groups_in(change, g, groups));
        LOGOS_TRY(auto numbers, run.join(nodes.parts, groups, rows_of(a.asked), g, range(g, g + g + 1)));
        touched.take(std::move(numbers));
        LOGOS_TRY(touched, run.sort(std::move(touched)));
        touched.once();
        LOGOS_TRY(auto old, run.join(nodes.before, touched, values.orders[0].rows, g + 1, range(g + 1, g + 1 + n)));
        old.negate();
        values.change.take(std::move(old));

        Rows more(h.table.columns());
        std::vector<Word> row(h.table.columns());
        for (const auto& f: change.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                const int64_t weight = flow::int_of_word(v.column(g)[i]);
                if (!ee::pick_weighs(weight)) {
                    continue;
                }
                for (size_t c = 0; c < g; c++) {
                    row[c] = v.column(c)[i];
                }
                ee::Lot lot;
                for (size_t c = 0; c < own; c++) {
                    const Word w = row[g + 1 + c] = v.column(g + 1 + c)[i];
                    switch (a.is->witnesses[c]) {
                        case ee::Kind::symbol: lot.text(symbols.text(w)); break;
                        case ee::Kind::float_: lot.real(flow::real_of_word(w)); break;
                        case ee::Kind::unsigned_: lot.unsigned_(w); break;
                        default: lot.number(flow::int_of_word(w));
                    }
                }
                row[g] = lot.hash();
                LOGOS_TRY_VOID(more.append(row, weight * v.weights()[i]));
            }
        }
        LOGOS_TRY(const auto sorted, run.sort(std::move(more)));
        LOGOS_TRY_VOID(add_to(At{At::group, uint32_t(id)}, sorted));

        LOGOS_TRY(auto met, run.join(nodes.there, touched, rows_of(a.asked), g + 1, range(0, g + 1)));
        LOGOS_TRY(const auto there, run.sort(std::move(met)));
        if (there.empty()) {
            return {};
        }
        h.sums.take(h.table);
        std::vector<Word> group(g + 1), value(n);       // and the number
        for (const auto& f: there.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                for (size_t c = 0; c <= g; c++) {
                    group[c] = v.column(c)[i];
                }
                const uint64_t sum = h.sums.group(std::span(group).first(g));
                if (!sum) {
                    continue;
                }
                const auto found = h.sums.at(ee::pick_below(flow::int_of_word(group[g]), sum));
                std::ranges::copy(group, value.begin());
                value[g + 1] = flow::word_of_int(found.weight);
                std::copy_n(found.cells.begin() + 1, own, value.begin() + ptrdiff_t(g + 2));
                LOGOS_TRY_VOID(values.change.append(value, 1));
            }
        }
        return {};
    }

    // The groups' values from their parts, both in the groups' order.
    Expected<void> totals(const Agg& a, const Rows& groups, const Rows& parts, RelHas& values)
    {
        const size_t g = a.is->group.size();
        std::vector<Word> row(g + 1);
        Total total;
        size_t frame = 0, at = 0;
        for (const auto& f: groups.frames()) {
            for (size_t i = 0; i < f.rows(); i++) {
                total.clear();
                for (size_t c = 0; c < g; c++) {
                    row[c] = f.view().column(c)[i];
                }
                for (; frame < parts.frames().size(); frame++, at = 0) {
                    const BatchView v = parts.frames()[frame].view();
                    bool same = true;
                    for (; at < v.rows(); at++) {
                        for (size_t c = 0; same && c < g; c++) {
                            same = v.column(c)[at] == row[c];
                        }
                        if (!same) {
                            break;
                        }
                        total.add(v.column(g)[at], v.weights()[at]);
                    }
                    if (!same) {
                        break;
                    }
                }
                if (const auto value = total.value(*a.is)) {
                    row[g] = *value;
                    LOGOS_TRY_VOID(values.change.append(row, 1));
                }
            }
        }
        return {};
    }

    // What rows add to their groups, times their weights.
    struct PartsOf final: Grouping::Parts {
        Rows& parts;
        std::vector<Rows>& extremes;
        std::vector<Word> row;          // the group, which, part
        size_t g;
        int64_t weight{};
        Expected<void> result;

        PartsOf(Rows& p, std::vector<Rows>& e, size_t group): parts(p), extremes(e), row(group + 2), g(group) {}
        void add(Word which, Word part, int64_t times) override
        {
            row[g] = which;
            row[g + 1] = part;
            if (result && times) {
                result = parts.append(row, times * weight);
            }
        }
        void extreme(size_t number, Word value) override
        {
            row[g] = value;
            if (result) {
                result = extremes[number].append(std::span(row).first(g + 1), weight);
            }
        }
    };
    struct RowsOf final: Grouping::Rows {
        circuit::Rows& to;
        std::vector<Word> cells;
        size_t g;
        Expected<void> result;

        RowsOf(circuit::Rows& t, size_t group): to(t), cells(t.columns()), g(group) {}
        void row(std::span<const Word> values) override
        {
            std::ranges::copy(values, cells.begin() + ptrdiff_t(g));
            if (result) {
                result = to.append(cells, 1);
            }
        }
    };

    // The rows of the groups that changed, and no more those that they had.
    Expected<void> regroup(size_t id, size_t relation)
    {
        const Grp& a = grps[id];
        GrpHas& h = grp_has.change(id);
        RelHas& values = has.change(relation);
        GrpNodes& nodes = grp_nodes(id);
        const size_t g = a.is.group, n = rels[relation].is.kinds.size(), k = h.extremes.size();
        const Rows change = std::exchange(h.change, Rows(h.change.columns()));
        Rows touched = std::exchange(h.touched, Rows(g));
        const bool asked = !touched.empty();
        LOGOS_TRY_VOID(groups_in(change, g, touched));
        if (touched.empty()) {
            return {};
        }
        if (asked) {
            LOGOS_TRY(touched, run.sort(std::move(touched)));
            touched.once();
        }
        LOGOS_TRY(auto old, run.join(nodes.before, touched, values.orders[0].rows, g, range(g, g + n)));
        old.negate();
        values.change.take(std::move(old));

        Rows parts(g + 2);
        std::vector<Rows> extremes;
        for (size_t e = 0; e < k; e++) {
            extremes.emplace_back(g + 1);
        }
        {
            PartsOf to(parts, extremes, g);
            std::vector<Word> row(change.columns());
            for (const auto& f: change.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    for (size_t c = 0; c < row.size(); c++) {
                        row[c] = v.column(c)[i];
                    }
                    std::copy_n(row.begin(), g, to.row.begin());
                    to.weight = v.weights()[i];
                    LOGOS_TRY_VOID(a.is.parts(row, to));
                    LOGOS_TRY_VOID(std::exchange(to.result, {}));
                }
            }
        }
        LOGOS_TRY(parts, run.sort(std::move(parts)));
        LOGOS_TRY_VOID(add_to(At{At::parts, uint32_t(id)}, parts));
        for (size_t e = 0; e < k; e++) {
            LOGOS_TRY(extremes[e], run.sort(std::move(extremes[e])));
            LOGOS_TRY_VOID(add_to(At{At::extreme, uint32_t(id), uint32_t(e)}, extremes[e]));
        }

        LOGOS_TRY(auto all, run.join(nodes.parts, touched, h.table, g, range(g, g + h.table.columns())));
        LOGOS_TRY(const auto there, run.sort(std::move(all)));
        for (size_t e = 0; e < k; e++) {
            LOGOS_TRY(extremes[e], run.extreme(Runner::at(nodes.extreme, e), touched, h.extremes[e], g, a.is.extremes[e]));
        }
        // All of them are in the groups' order.
        struct Reader {
            const Rows& rows;
            size_t frame{}, at{};
            // Whether the next row is of this group.
            bool is(std::span<const Word> group)
            {
                while (frame < rows.frames().size() && at == rows.frames()[frame].rows()) {
                    frame++;
                    at = 0;
                }
                if (frame == rows.frames().size()) {
                    return false;
                }
                const BatchView v = rows.frames()[frame].view();
                for (size_t c = 0; c < group.size(); c++) {
                    if (v.column(c)[at] != group[c]) {
                        return false;
                    }
                }
                return true;
            }
            Word cell(size_t c) const { return rows.frames()[frame].view().column(c)[at]; }
            int64_t weight() const { return rows.frames()[frame].view().weights()[at]; }
        };
        Reader next{there};
        std::vector<Reader> ends;
        for (const Rows& e: extremes) {
            ends.push_back({e});
        }
        std::vector<Word> group(g);
        std::vector<Grouping::Part> of;
        std::vector<std::optional<Word>> best(k);
        RowsOf to(values.change, g);
        for (const auto& f: touched.frames()) {
            for (size_t i = 0; i < f.rows(); i++) {
                for (size_t c = 0; c < g; c++) {
                    group[c] = f.view().column(c)[i];
                }
                of.clear();
                for (; next.is(group); next.at++) {
                    of.push_back({next.cell(g), next.cell(g + 1), next.weight()});
                }
                bool some = !of.empty();
                for (size_t e = 0; e < k; e++) {
                    best[e].reset();
                    if (ends[e].is(group)) {
                        best[e] = ends[e].cell(g);
                        ends[e].at++;
                        some = true;
                    }
                }
                if (!some) {
                    continue;
                }
                std::ranges::copy(group, to.cells.begin());
                LOGOS_TRY_VOID(a.is.rows(group, of, best, to));
                LOGOS_TRY_VOID(std::exchange(to.result, {}));
            }
        }
        return {};
    }

    // The least or the greatest row of each group, its witnesses the least of equal ones; a word's order is not its text's,
    // so of texts the group is read whole.
    Expected<void> by_text(const Agg& a, const Rows& rows, RelHas& values)
    {
        const size_t g = a.is->group.size(), n = rows.columns();
        std::vector<Word> best, row(n);
        const auto compare = [&](size_t c, ee::Kind kind) {
            return kind == ee::Kind::symbol ? symbols.text(row[c]).compare(symbols.text(best[c])) : row[c] < best[c] ? -1 : int(row[c] > best[c]);
        };
        for (const auto& f: rows.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                for (size_t c = 0; c < n; c++) {
                    row[c] = v.column(c)[i];
                }
                if (best.empty() || !std::equal(best.begin(), best.begin() + ptrdiff_t(g), row.begin())) {
                    if (!best.empty()) {
                        LOGOS_TRY_VOID(values.change.append(best, 1));
                    }
                    best = row;
                    continue;
                }
                int d = compare(g, *a.is->target);
                d = a.is->fn == AggFn::max ? -d : d;
                for (size_t c = g + 1; d == 0 && c < n; c++) {
                    d = compare(c, a.is->witnesses[c - g - 1]);
                }
                if (d < 0) {
                    best = row;
                }
            }
        }
        return best.empty() ? Expected<void>{} : values.change.append(best, 1);
    }

    // A relation's turn: all that derives it is done.
    Expected<void> take(size_t relation)
    {
        const Rel& is = rels[relation];
        RelHas& r = has.change(relation);
        const size_t n = is.is.kinds.size();
        stats.relations++;
        turn = relation;
        if (is.asks && open.contains(is.node)) {
            // Asked now, it says what it did when what it reads was finished; its changes wait.
            put_off.insert(relation);
            if (is.found_for || is.grouped_for) {
                done_rank = rank_of(relation);
                return {};
            }
            return spread(relation, Rows(n));
        }
        if (is.found_for) {
            AggHas& a = agg_has.change(*is.found_for);
            // More than one turn may come before the groups': what is asked for has no place in the order.
            a.change.take(std::exchange(r.change, Rows(n)));
            LOGOS_TRY(a.change, run.sort(std::exchange(a.change, Rows(n))));
            wake(aggs[*is.found_for].values);
            done_rank = rank_of(relation);
            return {};
        }
        if (is.grouped_for) {
            GrpHas& g = grp_has.change(*is.grouped_for);
            g.change.take(std::exchange(r.change, Rows(n)));
            LOGOS_TRY(g.change, run.sort(std::exchange(g.change, Rows(n))));
            wake(grps[*is.grouped_for].values);
            done_rank = rank_of(relation);
            return {};
        }
        if (is.values_of) {
            LOGOS_TRY_VOID(reduce(*is.values_of, relation));
        }
        if (is.groups_of) {
            LOGOS_TRY_VOID(regroup(*is.groups_of, relation));
        }
        Rows delta(n);
        if (!r.change.empty()) {
            LOGOS_TRY(auto change, run.sort(std::exchange(r.change, Rows(n))));
            LOGOS_TRY(delta, run.distinct(change, r.counts));
            LOGOS_TRY_VOID(add_to(At{At::counts, uint32_t(relation)}, change));
        }
        return spread(relation, std::move(delta));
    }

    // A fact given.
    Expected<void> give(size_t relation, std::span<const Word> row, int64_t weight)
    {
        RelHas& r = has.change(relation);
        if (r.given) {
            Rows one(row.size());
            LOGOS_TRY_VOID(one.append(row, weight));
            LOGOS_TRY_VOID(add_to(At{At::given, uint32_t(relation)}, one));
        }
        if (rels[relation].recursive) {
            const size_t leveled = *rels[relation].leveled;
            std::vector<Word> with(row.begin(), row.end());
            const int best = rels[relation].is.best;
            const int64_t level = best ? level_of_best(best, 0, flow::int_of_word(row.back())) : 0;
            with.push_back(flow::word_of_int(level));
            wake(leveled);
            return has.change(leveled).change.append(with, weight);
        }
        wake(relation);
        return r.change.append(row, weight);
    }

    // The least level at which a group has something to do.
    static constexpr size_t LAST = (size_t{1} << 20) - 1;
    static_assert(LAST + 1 <= ~size_t{0} / STAGE);
    Expected<void> take_group(size_t group)
    {
        const std::vector<size_t> members = groups[group].members;
        const int best = groups[group].best;
        stats.relations++;
        stats.rounds++;
        turn = members[0];
        done_rank = rank_of(members[0]);
        for (const size_t m: members) {
            if (has[m].queued) {
                auto& queued = has.change(m).queued;
                queue.erase({*queued, m});
                queued.reset();
            }
            for (const size_t id: rels[m].keyless) {
                LOGOS_TRY_VOID(take_held(id));
            }
            for (const size_t i: rels[m].readings) {
                LOGOS_TRY_VOID(take_waiting(i));
            }
        }
        LOGOS_TRY_VOID(settle());
        // Derivations count from now on; what they mean for their rows is asked at their level.
        std::optional<Word> level;
        for (const size_t m: members) {
            if (has[m].change.empty() && has[m].agenda.empty()) {
                continue;
            }
            RelHas& l = has.change(m);
            const size_t n = l.counts.columns() - 1;
            if (!l.change.empty()) {
                LOGOS_TRY(auto change, run.sort(std::exchange(l.change, Rows(n + 1))));
                if (best) {
                    LOGOS_TRY(change, without_worst(m, std::move(change)));
                    if (budgets && lost.insert(m).second) {
                        shaky_.reset();             // whatever is there can go for a better one
                    }
                }
                LOGOS_TRY_VOID(add_to(At{At::counts, uint32_t(m)}, change));
                std::vector<Word> row(n + 1);
                // A row that has as many derivations as it had up to each of the levels stays, or comes earlier.
                std::vector<Word> before;
                int64_t more = 0;
                bool less = !budgets || lost.contains(m);
                for (const auto& f: change.frames()) {
                    const BatchView v = f.view();
                    for (size_t i = 0; i < v.rows(); i++) {
                        for (size_t c = 0; c <= n; c++) {
                            row[c] = v.column(c)[i];
                        }
                        if (!less) {
                            if (before.empty() || !std::equal(row.begin(), row.end() - 1, before.begin())) {
                                before = row;
                                more = 0;
                            }
                            more += v.weights()[i];
                            if (more < 0) {
                                less = true;
                                if (lost.insert(m).second) {
                                    shaky_.reset();     // an earlier phase may have asked
                                }
                            }
                        }
                        LOGOS_TRY_VOID(look_at(l, std::span(row).first(n), row[n]));
                    }
                }
            }
            if (!l.agenda.empty() && (!level || l.agenda.begin()->first < *level)) {
                level = l.agenda.begin()->first;
            }
        }
        if (!level) {
            finish(members);
            return {};
        }
        if (budgets && !spend(group)) {
            const size_t were = tails.size();
            for (const size_t m: members) {
                if (!has[m].agenda.empty()) {
                    tails.insert(m);
                }
            }
            if (tails.size() != were) {
                mark();
            }
            return {};
        }
        if (const uint64_t most = limits.levels.value_or(options.rounds); (limits.levels ? one_more(group) : stats.rounds) > most) {
            return make_error(ErrorCode::REFUSED, "a recursion went on for more than {} levels, over {}", most,
                              name(*rels[members[0]].plain));
        }
        if (watching && group_has.change(group).rounds++ == 0) {
            went_round.push_back(group);
        }
        for (const size_t m: members) {
            if (has[m].agenda.empty() || has[m].agenda.begin()->first != *level) {
                continue;
            }
            auto& agenda = has.change(m).agenda;
            Rows rows = std::move(agenda.begin()->second);
            agenda.erase(agenda.begin());
            LOGOS_TRY(auto delta, best ? at_number(m, std::move(rows), *level) : at_level(m, std::move(rows), *level));
            if (delta.empty()) {
                continue;
            }
            NodePtr& drop = level_nodes(m).drop;
            if (!drop) [[unlikely]] {
                const size_t n = delta.columns();
                LOGOS_TRY_VOID(Runner::describe(drop, flow::describe_select(n, {}, {}, {}, range(0, n - 1))));
            }
            LOGOS_TRY(auto plain, run.select(drop, delta));
            const size_t of = *rels[m].plain;
            has.change(of).change.take(std::move(plain));
            wake(of);
            LOGOS_TRY_VOID(spread(m, std::move(delta)));
        }
        bool more = false;
        for (const size_t m: members) {
            if (!has[m].agenda.empty() || !has[m].change.empty()) {
                wake(m);
                more = true;
            }
        }
        if (!more) {
            finish(members);
        }
        return {};
    }

    // How many levels it took in this step, with this one.
    uint64_t one_more(size_t group)
    {
        const uint64_t n = ++group_has.change(group).taken;
        if (n == 1) {
            limited.push_back(group);
        }
        return n;
    }

    Expected<void> look_at(RelHas& l, std::span<const Word> row, Word level)
    {
        return l.agenda.try_emplace(level, row.size()).first->second.append(row, 1);
    }

    // One row after the other of sorted ones, with a level after the row's own columns.
    struct Along {
        std::span<const flow::Batch> frames;
        size_t frame{}, row{};
        bool end() const { return frame == frames.size(); }
        void next()
        {
            if (++row == frames[frame].rows()) {
                frame++;
                row = 0;
            }
        }
        bool is(std::span<const Word> r) const
        {
            for (size_t c = 0; c < r.size(); c++) {
                if (frames[frame].view().column(c)[row] != r[c]) {
                    return false;
                }
            }
            return true;
        }
        Word level(size_t n) const { return frames[frame].view().column(n)[row]; }
        int64_t weight() const { return frames[frame].view().weights()[row]; }
    };

    // The rows of `rows` that come and go at a level (section 3 of the recursion's design).
    Expected<Rows> at_level(size_t leveled, Rows rows, Word level)
    {
        RelHas& l = has.change(leveled);
        LevelNodes& nodes = level_nodes(leveled);
        const size_t n = l.counts.columns() - 1;
        LOGOS_TRY(auto asked, run.sort(std::move(rows)));
        asked.once();
        Places out = range(0, n);
        out.push_back(uint32_t(2 * n));
        // (row, level) with weights: the derivations there are, and the level it has.
        LOGOS_TRY(auto d, run.join(nodes.derivations, asked, l.counts, n, out));
        LOGOS_TRY(const auto derivations, run.sort(std::move(d)));
        LOGOS_TRY(auto t, run.join(nodes.there, asked, l.orders[0].rows, n, out));
        LOGOS_TRY(const auto there, run.sort(std::move(t)));
        Along of{derivations.frames()}, at{there.frames()};
        Rows delta(n + 1);
        std::vector<Word> row(n + 1);
        for (const auto& f: asked.frames()) {
            for (size_t i = 0; i < f.rows(); i++) {
                for (size_t c = 0; c < n; c++) {
                    row[c] = f.view().column(c)[i];
                }
                const std::span<const Word> key = std::span(row).first(n);
                std::optional<Word> has;
                for (; !at.end() && at.is(key); at.next()) {
                    has = at.level(n);
                }
                // The support up to the level asked for, and the first level after it with any.
                const Word up_to = has ? std::max(*has, level) : level;
                int64_t support = 0, all = 0;
                std::optional<Word> later;
                for (; !of.end() && of.is(key); of.next()) {
                    all += of.weight();
                    if (of.level(n) <= up_to) {
                        support = all;
                    }
                    else if (all > 0 && !later) {
                        later = of.level(n);
                    }
                }
                if (has && *has > level) {
                    if (support <= 0) {
                        LOGOS_TRY_VOID(look_at(l, key, *has));
                    }
                }
                else if (has && *has == level && support <= 0) {
                    row[n] = level;
                    LOGOS_TRY_VOID(delta.append(row, -1));
                    if (later) {
                        LOGOS_TRY_VOID(look_at(l, key, *later));
                    }
                }
                else if (!has && support > 0) {
                    row[n] = level;
                    LOGOS_TRY_VOID(delta.append(row, 1));
                }
                else if (!has && later) {
                    LOGOS_TRY_VOID(look_at(l, key, *later));
                }
            }
        }
        return delta;
    }

    // Of a group in which numbers are kept: the changes without those that would make something better than what it rests on, or that go too far.
    Expected<Rows> without_worst(size_t leveled, Rows change)
    {
        const size_t n = change.columns() - 1, plain = *rels[leveled].plain;
        if (std::ranges::none_of(change.frames(), [&](const auto& f) {
                const BatchView v = f.view();
                return std::ranges::any_of(std::span(v.column(n), v.rows()), [](Word w) { return flow::int_of_word(w) >= BETTER; });
            })) {
            return change;
        }
        Rows out(n + 1);
        std::vector<Word> row(n + 1);
        for (const auto& f: change.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                for (size_t c = 0; c <= n; c++) {
                    row[c] = v.column(c)[i];
                }
                if (const int64_t level = flow::int_of_word(row[n]); level < BETTER) {
                    LOGOS_TRY_VOID(out.append(row, v.weights()[i]));
                }
                else {
                    left_out[{*rels[plain].id, {row.begin(), row.end() - 1}, level == BETTER ? LeftOut::better : level == TOO_FAR ? LeftOut::too_far : LeftOut::too_many}] += v.weights()[i];
                }
            }
        }
        return out;
    }

    // As at_level(), in a group in which numbers are kept: at most one row of those that are equal but in the number is there, and none stays with a
    // greater number part than it can have. Of a relation without a number of its own the row stays and the part goes down.
    Expected<Rows> at_number(size_t leveled, Rows rows, Word level)
    {
        RelHas& l = has.change(leveled);
        LevelNodes& nodes = level_nodes(leveled);
        const int best = rels[*rels[leveled].plain].is.best;
        const size_t n = l.counts.columns() - 1, key = best ? n - 1 : n;
        LOGOS_TRY(auto asked, run.sort(std::move(rows)));
        asked.once();
        Places out = range(0, n);
        out.push_back(uint32_t(2 * n));
        LOGOS_TRY(auto d, run.join(nodes.derivations, asked, l.counts, n, out));
        LOGOS_TRY(const auto derivations, run.sort(std::move(d)));
        LOGOS_TRY(auto t, run.join(nodes.there, asked, l.orders[0].rows, key, out));
        LOGOS_TRY(const auto there, run.sort(std::move(t)));
        Along of{derivations.frames()}, at{there.frames()};
        const auto part = [](Word w) { return number_part(flow::int_of_word(w)); };
        Rows delta(n + 1), next(key);
        std::vector<Word> row(n + 1);
        const auto put = [&](Word at, int64_t weight) -> Expected<void> {
            const Word own = row[n - 1];
            if (best) {
                row[n - 1] = flow::word_of_int(number_of(best, flow::int_of_word(at)));
            }
            row[n] = at;
            LOGOS_TRY_VOID(delta.append(row, weight));
            row[n - 1] = own;
            return {};
        };
        for (const auto& f: asked.frames()) {
            for (size_t i = 0; i < f.rows(); i++) {
                for (size_t c = 0; c < n; c++) {
                    row[c] = f.view().column(c)[i];
                }
                const std::span<const Word> is = std::span(row).first(n);
                std::optional<Word> has;
                for (; !at.end() && at.is(is); at.next()) {
                    has = at.level(n);
                }
                const bool other = has && part(*has) != part(level);
                // The support up to the level asked for, and the first level after it with any.
                int64_t support = 0, all = 0;
                std::optional<Word> later;
                for (; !of.end() && of.is(is); of.next()) {
                    all += of.weight();
                    if (of.level(n) <= level) {
                        support = all;
                    }
                    else if (all > 0 && !later) {
                        later = of.level(n);
                    }
                }
                if (other && *has < level) {
                    continue;                       // there is a better one
                }
                const bool gone = has && !other && support <= 0;
                if (gone && *has > level) {
                    LOGOS_TRY_VOID(look_at(l, is, *has));       // it may have what it needs by then
                    continue;
                }
                if (gone) {
                    LOGOS_TRY_VOID(put(level, -1));
                    has.reset();
                }
                else if (support > 0 && (!has || other)) {
                    if (other) {
                        LOGOS_TRY_VOID(put(*has, -1));
                    }
                    LOGOS_TRY_VOID(put(level, 1));
                    continue;
                }
                if (has && !other) {
                    continue;
                }
                if (later) {
                    LOGOS_TRY_VOID(look_at(l, is, *later));
                }
                else if (!has && best) {
                    LOGOS_TRY_VOID(next.append(is.first(key), 1));
                }
            }
        }
        if (!next.empty()) {
            // The next best, which is the first or the last row of those with derivations.
            LOGOS_TRY(const auto found, run.extreme(nodes.best, next, l.counts, key, best > 0));
            for (const auto& f: found.frames()) {
                for (size_t i = 0; i < f.rows(); i++) {
                    for (size_t c = 0; c < n; c++) {
                        row[c] = f.view().column(c)[i];
                    }
                    LOGOS_TRY_VOID(look_at(l, std::span(row).first(n), flow::word_of_int(first_level(best, flow::int_of_word(row[n - 1])))));
                }
            }
        }
        return run.sort(std::move(delta));
    }

    // What a relation's change, `delta`, leads to.
    Expected<void> spread(size_t relation, Rows delta)
    {
        const Rel& is = rels[relation];
        const size_t n = is.is.kinds.size();
        std::vector<Rows> ordered;
        if (!delta.empty()) {
            for (size_t i = 0; i < is.orders.size(); i++) {
                Rows o(n);
                if (i) {
                    LOGOS_TRY(o, in_order(relation, i, delta));
                }
                ordered.push_back(std::move(o));
            }
            // The waiting tokens as they were before the step.
            for (const size_t i: is.readings) {
                const Arrangement& waiting = read_has[i].waiting;
                if (waiting.runs().empty()) {
                    continue;
                }
                const Reading& g = readings[i];
                stats.readings++;
                doing.reset();
                reading = i;
                const size_t k = g.key.size();
                const Rows& facts = g.order ? ordered[g.order] : delta;
                Places out{uint32_t(n + k), uint32_t(n + k + 1)};
                add(out, range(0, k));
                add(out, range(n + k + 2, n + 2 + g.width));
                add(out, range(k, n));
                std::optional<std::pair<Rows, Rows>> parts;
                if (g.constants && many_of(facts, waiting, k)) {
                    LOGOS_TRY(parts, split(facts, waiting, k));
                }
                LOGOS_TRY(auto met, run.join(read_nodes(i).facts, parts ? parts->first : facts, waiting, k, out));
                LOGOS_TRY_VOID(meet(std::move(met)));
                if (parts && !parts->second.empty()) {
                    LOGOS_TRY_VOID(facts_by_edges(i, parts->second));
                }
            }
        }
        // Without a key: the tokens as they are now with the changed facts, and those held
        // with the facts before.
        for (const size_t id: is.keyless) {
            LOGOS_TRY_VOID(take_held(id));
            const Pat& p = patterns[id];
            if (delta.empty() || p.edges == 0) {
                continue;
            }
            doing = id;
            PatNodes& nodes = this->nodes(id);
            if (!nodes.facts) [[unlikely]] {
                LOGOS_TRY_VOID(describe_facts(id, nodes.facts));
            }
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), fresh = p.is.fresh;
            LOGOS_TRY(auto facts, run.select(nodes.facts, delta));
            LOGOS_TRY(auto s, run.sort(std::move(facts)));
            const auto left = uint32_t(1 + m + fresh);
            Places out{uint32_t(left + 1 + m), uint32_t(left + 2 + m)};
            add(out, range(1 + m, left));
            add(out, range(left + 3 + m, left + 3 + all));
            LOGOS_TRY(auto hit, run.join(nodes.facts_net, s, net_by_consts(all), 1 + m, out));
            LOGOS_TRY(auto by_b, run.sort(std::move(hit)));
            // (b, b', new values, the other constants) with the tokens (b, values).
            const size_t l = 2 + fresh + p.is.others;
            Places token{1};
            add(token, range(l + 1, l + 1 + w));
            add(token, range(2, l));
            LOGOS_TRY(auto t, run.join(nodes.facts_tokens, by_b, tokens(w), 1, token));
            LOGOS_TRY_VOID(finish(id, std::move(t)));
        }
        for (size_t i = 0; i < ordered.size(); i++) {
            LOGOS_TRY_VOID(add_to(At{At::order, uint32_t(relation), uint32_t(i)}, i ? ordered[i] : delta));
        }
        for (const size_t id: is.absences) {
            LOGOS_TRY_VOID(pass(id));
        }
        done_rank = rank_of(relation);
        for (const size_t i: is.readings) {
            LOGOS_TRY_VOID(take_waiting(i));
        }
        if (!delta.empty()) {
            for (const size_t i: is.asked_by) {
                Rows& touched = agg_has.change(i).touched;
                for (const auto& f: delta.frames()) {
                    LOGOS_TRY_VOID(touched.append(f.view(), 0, f.rows()));
                }
                touched.once();         // a group that came and went is touched all the same
                wake(aggs[i].values);
            }
        }
        // A relation may have several turns in a step: what they came to together is found at its end.
        if (is.id && !delta.empty()) {
            RelHas& r = has.change(relation);
            if (r.delta.empty()) {
                reported.push_back(relation);
            }
            else {
                r.turns = true;
            }
            r.delta.take(std::move(delta));
        }
        return settle();
    }

    // Frees the symbols and the records that no table holds, once as many came as were left
    // before, and an eighth of the tables' rows: a constant for each that came.
    void sweep()
    {
        const size_t now = symbols.size() + world.records.size();
        if (now < sweep_at || !(symbols.sweep_due() || world.records.sweep_due())) {
            return;
        }
        std::vector<std::pair<const Arrangement*, size_t>> tables;     // and the first column of values
        size_t rows = 0;
        auto table = [&](const Arrangement& a, size_t from) {
            if (!a.own().empty()) {
                tables.emplace_back(&a, from);
                for (const auto& r: a.own()) {
                    rows += r.rows.rows();
                }
            }
        };
        const auto& of = *this;
        of.tokens_.each_own([&](size_t, const Arrangement& a) { table(a, 1); });
        of.net_.each_own([&](size_t, const Arrangement& a) { table(a, 2); });
        of.has.each_own([&](size_t, const RelHas& r) { table(r.counts, 0); });
        of.agg_has.each_own([&](size_t, const AggHas& a) { table(a.table, 0); });
        of.grp_has.each_own([&](size_t, const GrpHas& g) {
            table(g.table, 0);
            for (const auto& e: g.extremes) {
                table(e, 0);
            }
        });
        for (const auto& l: layers) {
            rows += words_of(l) / 4;
        }
        if (now < left_ + rows / 8) {
            sweep_at = left_ + rows / 8;
            return;
        }
        // Whatever the column's kind is: the words of numbers are far from the symbols', and the
        // other way round, so what is kept by mistake is little.
        auto mark = [&](BatchView v, size_t from) {
            for (size_t c = from; c < v.columns(); c++) {
                symbols.mark({v.column(c), v.rows()});
                world.records.mark({v.column(c), v.rows()}, symbols);
            }
        };
        for (const auto& [a, from]: tables) {
            for (const auto& r: a->own()) {
                mark(r.rows, from);
            }
        }
        for (const size_t r: reported) {
            for (const auto& f: has[r].delta.frames()) {
                mark(f.view(), 0);
            }
        }
        // What waits for another step.
        for (const size_t l: this->tails) {
            for (const auto& [level, waiting]: has[l].agenda) {
                for (const auto& f: waiting.frames()) {
                    mark(f.view(), 0);
                }
            }
        }
        for (const size_t r: put_off) {
            for (const auto& f: has[r].change.frames()) {
                mark(f.view(), 0);
            }
        }
        const auto mark_words = [&](std::span<const Word> words) {
            symbols.mark(words);
            world.records.mark(words, symbols);
        };
        for (const auto& l: layers) {
            for (const auto* log: {&l.log, &l.kept.rows, &l.left}) {
                (void)each_packed(*log, [&](const At&, size_t n, size_t columns, const Word* cells, const Word*) -> Expected<void> {
                    mark_words({cells, n * columns});
                    return {};
                });
            }
        }
        if (holder) {
            holder(mark_words);
        }
        world.records.sweep();
        symbols.sweep();
        left_ = symbols.size() + world.records.size();
        sweep_at = 0;
    }
    size_t left_{};

    Expected<void> begin()
    {
        if (!ok) {
            return make_error(ErrorCode::CONFLICT, "the circuit failed in an earlier step and cannot go on");
        }
        if (frozen) {
            return make_error(ErrorCode::CONFLICT, "{}", FROZEN);
        }
        ok = false;
        stepped = true;
        borrow();
        diagnosis.reset();
        turn.reset();
        doing.reset();
        reading.reset();
        run.most = limits.work.value_or(std::numeric_limits<uint64_t>::max());
        if (keeps() && !logging) {
            keep();
        }
        if (logging && !kept->begun) {
            for (const size_t r: reported) {
                Rows& delta = has.change(r).delta;
                kept->deltas.emplace_back(r, std::exchange(delta, Rows(delta.columns())));
            }
            kept->begun = true;
        }
        for (const size_t g: std::exchange(limited, {})) {
            group_has.change(g).taken = 0;
        }
        for (const size_t r: std::exchange(reported, {})) {
            has.change(r).delta.clear();
        }
        stats = {};
        left_out.clear();
        run.begin();
        done_rank.reset();
        watching = watch_next;
        forget_watched();
        for (const size_t g: std::exchange(budgeted, {})) {
            group_has.change(g).levels = 0;
        }
        std::erase_if(tails, [&](size_t l) { return has[l].agenda.empty(); });     // one of a group that was finished
        for (const size_t l: tails) {
            wake(l);
        }
        if (!tails.empty() || !put_off.empty()) {
            mark();                     // the rules may have changed
        }
        for (const size_t r: began ? std::vector<size_t>{} : base->stocked) {
            Rows rows(rels[r].is.kinds.size());
            for (const auto& run: base->rows_of(r).runs()) {
                LOGOS_TRY_VOID(rows.append(run.rows, 0, run.rows.rows()));
            }
            if (logging) {
                pack(log, At{At::stock, uint32_t(r)}, rows);
            }
            if (rels[r].id) {
                reported.push_back(r);
                has.change(r).delta = std::move(rows);
            }
        }
        LOGOS_TRY_VOID(take_edges());
        began = true;
        return settle();
    }
    static constexpr std::string_view FROZEN = "others may stand on the circuit: it does not change any more";

    void forget_watched()
    {
        gave.clear();
        for (const size_t g: std::exchange(went_round, {})) {
            group_has.change(g).rounds = 0;
        }
    }

    Expected<void> run_stage(size_t stage)
    {
        while (!queue.empty() && queue.begin()->first < (stage + 1) * STAGE) {
            const size_t r = queue.begin()->second;
            queue.erase(queue.begin());
            has.change(r).queued.reset();
            LOGOS_TRY_VOID(rels[r].plain ? take_group(rels[r].group) : take(r));
        }
        for (const size_t i: reported) {
            RelHas& r = has.change(i);
            if (std::exchange(r.turns, false)) {
                LOGOS_TRY(r.delta, run.sort(std::exchange(r.delta, Rows(r.delta.columns()))));
            }
        }
        return {};
    }

    // What stays till the next step takes the room of its rows: a machine that waits holds no frame of an operator's.
    Expected<void> fit()
    {
        for (const size_t r: reported) {
            LOGOS_TRY_VOID(has.change(r).delta.fit());
        }
        for (const size_t r: put_off) {
            LOGOS_TRY_VOID(has.change(r).change.fit());
        }
        for (const size_t l: tails) {
            for (auto& [level, rows]: has.change(l).agenda) {
                LOGOS_TRY_VOID(rows.fit());
            }
        }
        return {};
    }

    Expected<void> end()
    {
        LOGOS_TRY_VOID(run_stage(LAST));
        LOGOS_TRY_VOID(run.told());
        // What a recursion that has ended lost is gone. Not before the step's end: a turn of it may be followed by more.
        std::erase_if(lost, [&](size_t l) { return std::ranges::none_of(tails, [&](size_t t) { return rels[t].group == rels[l].group; }); });
        LOGOS_TRY_VOID(fit());
        stats.rows = run.rows;
        run.most = std::numeric_limits<uint64_t>::max();
        if (!supposing) {
            if (history && logging) {
                to_history();
            }
            forget_log();
            if (!went.edges.empty() || !went.never.empty()) {
                went = {};
            }
            sweep();
        }
        give_back();
        ok = true;
        return {};
    }
};

Circuit::Circuit(std::vector<Relation> relations, const Options& options):
    impl_(std::make_unique<Impl>(std::move(relations), options))
{}
Circuit::Circuit(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
Expected<void> Circuit::freeze() { return impl_->freeze(); }
Circuit Circuit::on(const Circuit& base)
{
    if (!base.impl_->frozen) {
        panic("a circuit stands on one that is not frozen");
    }
    return Circuit(std::make_unique<Impl>(*base.impl_));
}
Circuit::Circuit(Circuit&&) noexcept = default;
Circuit& Circuit::operator=(Circuit&&) noexcept = default;
Circuit::~Circuit() noexcept = default;

flow::Symbols& Circuit::symbols() noexcept { return impl_->symbols; }
const flow::Symbols& Circuit::symbols() const noexcept { return impl_->symbols; }
Records& Circuit::records() noexcept { return impl_->world.records; }
const Records& Circuit::records() const noexcept { return impl_->world.records; }
const StepStats& Circuit::stats() const noexcept { return impl_->stats; }
std::vector<LeftOut> Circuit::left_out() const
{
    std::vector<LeftOut> out;
    for (const auto& [row, more]: impl_->left_out) {
        if (more > 0) {
            out.push_back(row);
        }
    }
    return out;
}
Expected<void> Circuit::step()
{
    LOGOS_TRY_VOID(begin());
    return end();
}
Expected<void> Circuit::begin() { return impl_->refused(impl_->begin()); }
Expected<void> Circuit::run(size_t stage) { return impl_->refused(impl_->run_stage(stage)); }
Expected<void> Circuit::end() { return impl_->refused(impl_->end()); }
void Circuit::set_limits(const Limits& limits) noexcept { impl_->limits = limits; }
void Circuit::set_poll(std::function<Expected<void>(size_t)> poll) { impl_->run.poll = std::move(poll); }
void Circuit::hold() { impl_->hold(); }
void Circuit::set_history(bool on) noexcept
{
    impl_->history = on;
    if (!on) {
        impl_->layers.clear();
    }
}
Expected<void> Circuit::back()
{
    const Impl::Lease lease(*impl_);
    return impl_->back();
}
size_t Circuit::history() const noexcept { return impl_->layers.size(); }
size_t Circuit::newest_bytes() const noexcept { return impl_->layers.empty() ? 0 : Impl::words_of(impl_->layers.back()) * sizeof(Word); }
void Circuit::forget_oldest() { impl_->layers.pop_front(); }
void Circuit::since(size_t steps, const std::function<void(size_t, std::span<const Word>, int64_t)>& fn) const
{
    const auto& layers = impl_->layers;
    std::map<std::pair<size_t, std::vector<Word>>, int64_t> sums;
    for (size_t i = layers.size() - std::min(steps, layers.size()); i < layers.size(); i++) {
        (void)Impl::each_packed(layers[i].log, [&](const Impl::At& t, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
            if ((t.kind != Impl::At::order && t.kind != Impl::At::stock) || t.at != 0 || !impl_->rels[t.of].id) {
                return {};
            }
            for (size_t row = 0; row < n; row++) {
                std::vector<Word> key(columns);
                for (size_t c = 0; c < columns; c++) {
                    key[c] = cells[c * n + row];
                }
                const auto at = sums.try_emplace({*impl_->rels[t.of].id, std::move(key)}).first;
                if ((at->second += int64_t(weights[row])) == 0) {
                    sums.erase(at);
                }
            }
            return {};
        });
    }
    for (const auto& [at, by]: sums) {
        fn(at.first, at.second, by);
    }
}
void Circuit::set_holder(Holder holder) { impl_->holder = std::move(holder); }
Expected<void> Circuit::drop()
{
    const Impl::Lease lease(*impl_);
    return impl_->drop();
}
Expected<void> Circuit::suppose() { return impl_->suppose(); }
void Circuit::trust(bool on) noexcept { impl_->trusted = on; }
void Circuit::never(uint64_t rule) { impl_->never(rule); }
void Circuit::revive(bool on) noexcept { impl_->reviving = on; }
const std::optional<Diagnosis>& Circuit::diagnosis() const noexcept { return impl_->diagnosis; }
void Circuit::set_stage(size_t relation, size_t stage) { impl_->set_stage(impl_->outside[relation], stage); }
size_t Circuit::stage(size_t relation) const noexcept { return impl_->rels[impl_->outside[relation]].stage; }
std::optional<size_t> Circuit::budget(size_t relation) const noexcept { return impl_->rels[impl_->outside[relation]].budget; }
Expected<void> Circuit::set_budget(size_t relation, std::optional<size_t> levels)
{
    if (levels) {
        LOGOS_TRY_VOID(have_budgets());
    }
    impl_->rels.change(impl_->outside[relation]).budget = levels;
    return {};
}
bool Circuit::budgeted() const noexcept { return impl_->budgets; }
Expected<void> Circuit::have_budgets()
{
    const Impl::Lease lease(*impl_);
    return impl_->budgets ? Expected<void>{} : impl_->ask_copies();
}
void Circuit::tails(const std::function<void(size_t, uint64_t, uint64_t)>& fn) const
{
    for (const size_t l: impl_->tails) {
        const auto& agenda = impl_->has[l].agenda;
        if (agenda.empty()) {
            continue;
        }
        uint64_t rows = 0;
        for (const auto& [level, waiting]: agenda) {
            rows += waiting.size();
        }
        fn(*impl_->rels[*impl_->rels[l].plain].id, uint64_t(flow::int_of_word(agenda.begin()->first)), rows);
    }
}
void Circuit::unfinished(const std::function<void(size_t, bool)>& fn) const
{
    if (impl_->open.empty()) {
        return;
    }
    for (const size_t r: impl_->outside) {
        const auto& is = impl_->rels[r];
        for (const bool old: {false, true}) {
            const auto& nodes = old ? impl_->waits : impl_->open;
            if (nodes.contains(is.node) || (is.recursive && nodes.contains(impl_->rels[*is.leveled].node))) {
                fn(*is.id, old);
            }
        }
    }
}
bool Circuit::finished() const noexcept { return impl_->tails.empty(); }
bool Circuit::certain(size_t relation) const
{
    const auto& c = *impl_;
    const auto& r = c.rels[c.outside[relation]];
    const auto either = [&](const std::set<size_t>& nodes) {
        return nodes.contains(r.node) || (r.recursive && nodes.contains(c.rels[*r.leveled].node));
    };
    return c.tails.empty() || (!either(c.waits) && !either(c.shaky()));
}
void Circuit::set_decided(size_t relation) { impl_->decided.insert(impl_->rels[impl_->outside[relation]].node); }
void Circuit::watch(bool on) noexcept { impl_->watch_next = on; }

Expected<void> Circuit::watched(size_t stage, const StageWatch& fn)
{
    std::vector<Word> row;
    for (auto it = impl_->gave.begin(); it != impl_->gave.end();) {
        auto& [head, rows] = *it;
        if (impl_->rels[head].stage > stage) {
            ++it;
            continue;
        }
        auto s = impl_->run.sort(std::move(rows));
        if (!s) {
            return impl_->refused(std::unexpected(std::move(s.error())));
        }
        const Rows& sorted = *s;
        row.resize(sorted.columns());
        for (const auto& f: sorted.frames()) {
            const BatchView v = f.view();
            for (size_t i = 0; i < v.rows(); i++) {
                for (size_t c = 0; c < row.size(); c++) {
                    row[c] = v.column(c)[i];
                }
                fn.gave(row[0], *impl_->rels[head].id, std::span(row).subspan(1), v.weights()[i]);
            }
        }
        it = impl_->gave.erase(it);
    }
    std::erase_if(impl_->went_round, [&](size_t g) {
        const auto& group = impl_->groups[g];
        uint64_t& rounds = impl_->group_has.change(g).rounds;
        if (group.members.empty() || impl_->rels[group.members[0]].stage > stage) {
            return group.members.empty();
        }
        for (const size_t m: group.members) {
            fn.went_round(*impl_->rels[*impl_->rels[m].plain].id, rounds);
        }
        rounds = 0;
        return true;
    });
    return {};
}

void Circuit::changed(const std::function<void(size_t)>& fn) const
{
    for (const size_t r: impl_->reported) {
        fn(*impl_->rels[r].id);
    }
}

size_t Circuit::add_grouping(size_t of, Grouping grouping) { return impl_->add_grouping(of, std::move(grouping)); }
void Circuit::set_grouping(size_t values, Grouping grouping)
{
    impl_->grps.change(*impl_->rels[impl_->outside[values]].groups_of).is = std::move(grouping);
}
Expected<void> Circuit::touch(size_t values, Word above, Word upto)
{
    if (impl_->frozen) {
        return make_error(ErrorCode::CONFLICT, "{}", Impl::FROZEN);
    }
    const size_t relation = impl_->outside[values], id = *impl_->rels[relation].groups_of;
    const size_t g = impl_->grps[id].is.group;
    Rows found(g);
    std::vector<Word> group(g);
    for (const auto& run: impl_->grp_has[id].table.runs()) {
        const Word* const first = run.rows.column(0);
        const size_t n = run.rows.rows();
        for (size_t i = size_t(std::upper_bound(first, first + n, above) - first); i < n && first[i] <= upto; i++) {
            bool same = !found.empty();
            for (size_t c = 0; c < g; c++) {
                same = same && group[c] == run.rows.column(c)[i];
                group[c] = run.rows.column(c)[i];
            }
            if (!same) {
                LOGOS_TRY_VOID(found.append(group, 1));
            }
        }
    }
    if (!found.empty()) {
        impl_->grp_has.change(id).touched.take(std::move(found));
        impl_->wake(relation);
    }
    return {};
}

std::optional<Word> Circuit::next_group(size_t values, Word above) const
{
    const size_t id = *impl_->rels[impl_->outside[values]].groups_of;
    const Arrangement& a = impl_->grp_has[id].table;
    while (true) {
        std::optional<Word> least;
        for (const auto& run: a.runs()) {
            const Word* const first = run.rows.column(0);
            const Word* const at = std::upper_bound(first, first + run.rows.rows(), above);
            if (at != first + run.rows.rows() && (!least || *at < *least)) {
                least = *at;
            }
        }
        if (!least) {
            return std::nullopt;
        }
        // Its parts may have gone since.
        std::map<std::vector<Word>, int64_t> sums;
        std::vector<Word> row(a.columns());
        for (const auto& run: a.runs()) {
            const Word* const first = run.rows.column(0);
            const size_t n = run.rows.rows();
            for (size_t i = size_t(std::lower_bound(first, first + n, *least) - first); i < n && first[i] == *least; i++) {
                for (size_t c = 0; c < row.size(); c++) {
                    row[c] = run.rows.column(c)[i];
                }
                sums[row] += run.rows.weights()[i];
            }
        }
        if (std::ranges::any_of(sums, [](const auto& x) { return x.second != 0; })) {
            return least;
        }
        above = *least;
    }
}

size_t Circuit::add_function(OutsideFunction function)
{
    impl_->world.outside.push_back(std::move(function));
    return impl_->world.outside.size() - 1;
}

void Circuit::set_key(size_t relation, std::string key)
{
    const size_t r = impl_->outside[relation];
    if (key.empty()) {
        impl_->keys.erase(r);
    }
    else {
        impl_->keys.insert_or_assign(r, std::move(key));
    }
}
Numbers Circuit::numbers() const { return impl_->numbers(); }
Numbers Circuit::numbers(size_t piece, std::span<const uint64_t> pieces) const { return impl_->numbers(piece, pieces); }
void Circuit::watch_edges() { impl_->touched_edges.emplace(); }
std::vector<uint64_t> Circuit::touched_edges()
{
    return impl_->touched_edges ? std::exchange(*impl_->touched_edges, {}) : std::vector<uint64_t>{};
}
Expected<bool> Circuit::something_waits(std::vector<uint64_t>* came)
{
    const Impl::Lease lease(*impl_);
    return impl_->something_waits(came);
}
std::vector<StateWaiting> Circuit::waiting() const { return impl_->waiting(); }
Name Circuit::facts_name(size_t relation) const
{
    const size_t r = impl_->outside[relation];
    Impl::Naming names(*impl_);
    return Impl::hash((impl_->rels[r].rules.empty() ? "counts " : "given ") + names.relation(r).to_string());
}
std::vector<StateTable> Circuit::state() const { return impl_->state(); }
std::function<std::optional<std::pair<uint64_t, size_t>>(const Name&)> Circuit::places() const { return impl_->places(); }
std::vector<size_t> Circuit::altered() const
{
    std::vector<size_t> out;
    for (const size_t r: impl_->rels.own_numbers()) {
        if (r < impl_->rels.below() && impl_->rels[r].id) {
            out.push_back(*impl_->rels[r].id);
        }
    }
    return out;
}
bool Circuit::stepped() const noexcept { return impl_->stepped && impl_->began; }
Name Circuit::numbering() const { return impl_->numbering(); }
Expected<void> Circuit::added(const TakeRows& fn) const { return impl_->added(fn); }
Expected<void> Circuit::expect(Numbers numbers) { return impl_->expect(std::move(numbers)); }
bool Circuit::as_expected() const { return impl_->as_expected(); }
void Circuit::expect_no_more()
{
    impl_->expected.reset();
    impl_->let_go();
}
std::vector<std::pair<uint64_t, uint64_t>> Circuit::renumbered() { return std::exchange(impl_->renumbered, {}); }
Expected<void> Circuit::hold_edges(std::span<const uint64_t> numbers) { return impl_->hold(numbers); }
Expected<void> Circuit::restore(std::vector<std::pair<uint64_t, flow::Arrangement>> tables, const std::function<Expected<void>(const TakeRows&)>& more,
                                std::vector<StateWaiting> waiting)
{
    const Impl::Lease lease(*impl_);
    return impl_->restore(std::move(tables), more, waiting);
}

size_t Circuit::add_relation(Relation relation)
{
    const size_t id = impl_->outside.size();
    impl_->add_relation(std::move(relation), id);
    return id;
}
std::span<const size_t> Circuit::circle() const noexcept { return impl_->circle; }
uint64_t Circuit::ordered() const noexcept { return impl_->ranks.looked_at(); }
Expected<RuleChange> Circuit::change_rule(const ee::Rule& rule, int weight)
{
    if (weight != 1 && weight != -1) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a rule's change is +1 or -1, not {}", weight);
    }
    if (impl_->frozen) {
        return make_error(ErrorCode::CONFLICT, "{}", Impl::FROZEN);
    }
    const auto fits = [&](const ee::Atom& a) -> Expected<void> {
        const auto r = size_t(a.rel_id);
        const bool there = a.rel_id >= 0 && r < impl_->outside.size();
        if (there && a.args.size() == impl_->rels[impl_->outside[r]].is.kinds.size()) {
            return {};
        }
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: {} arguments for relation {}", rule.loc.line, rule.loc.column, a.args.size(),
                          there ? impl_->name(impl_->outside[r]) : std::to_string(a.rel_id));
    };
    LOGOS_TRY_VOID(fits(rule.head));
    for (const auto& l: rule.body) {
        if (l.kind != ee::LitKind::constraint) {
            LOGOS_TRY_VOID(fits(l.atom));
        }
    }
    const Impl::Lease lease(*impl_);
    return impl_->change_rule(rule, weight);
}

Expected<void> Circuit::change(size_t relation, std::span<const Word> row, int64_t weight)
{
    const bool there = relation < impl_->outside.size();
    if (!there || row.size() != impl_->rels[impl_->outside[relation]].is.kinds.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a fact of {} values for relation {}", row.size(),
                          there ? impl_->name(impl_->outside[relation]) : std::to_string(relation));
    }
    if (impl_->frozen) {
        return make_error(ErrorCode::CONFLICT, "{}", Impl::FROZEN);
    }
    return impl_->give(impl_->outside[relation], row, weight);
}

void Circuit::changes(size_t relation, const std::function<void(std::span<const Word>, int64_t)>& fn) const
{
    const Rows& delta = impl_->has[impl_->outside[relation]].delta;
    std::vector<Word> row(delta.columns());
    for (const auto& f: delta.frames()) {
        const BatchView v = f.view();
        for (size_t i = 0; i < v.rows(); i++) {
            for (size_t c = 0; c < row.size(); c++) {
                row[c] = v.column(c)[i];
            }
            fn(row, v.weights()[i]);
        }
    }
}

void Circuit::rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const
{
    rows(relation, {}, fn);
}

void Circuit::rows(size_t relation, std::span<const std::optional<Word>> cells, const std::function<void(std::span<const Word>)>& fn) const
{
    if (!impl_->began) {
        return;                                     // the base's come with the first step
    }
    const auto& a = impl_->rows_of(impl_->outside[relation]);
    // Those before the first that is open are looked for, the others compared.
    std::vector<Word> first;
    while (first.size() < cells.size() && cells[first.size()]) {
        first.push_back(*cells[first.size()]);
    }
    std::vector<Word> found;                        // all of them before the first is told: `fn` may change the circuit
    size_t many = 0;                                // a relation may have no columns
    rows_with(a, first, [&](std::span<const Word> row, int64_t) {
        for (size_t c = first.size(); c < cells.size(); c++) {
            if (cells[c] && *cells[c] != row[c]) {
                return true;
            }
        }
        found.insert(found.end(), row.begin(), row.end());
        many++;
        return true;
    });
    for (size_t i = 0; i < many; i++) {
        fn(std::span<const Word>(found).subspan(i * a.columns(), a.columns()));
    }
}

namespace {

// A set's weights are 1 and the changes of it 1 and -1: their sum is its size.
size_t set_size(const Arrangement& a)
{
    int64_t n = 0;
    for (const auto& run: a.runs()) {
        n += std::accumulate(run.rows.weights(), run.rows.weights() + run.rows.rows(), int64_t{0});
    }
    return size_t(n);
}

// The rows present; each once.
uint64_t present(const Arrangement& a)
{
    int64_t n = 0;
    std::map<std::vector<Word>, int64_t> sums;
    std::vector<Word> row(a.columns());
    for (const auto& run: a.runs()) {
        for (size_t i = 0; i < run.rows.rows(); i++) {
            for (size_t c = 0; c < row.size(); c++) {
                row[c] = run.rows.column(c)[i];
            }
            sums[row] += run.rows.weights()[i];
        }
    }
    for (const auto& [r, w]: sums) {
        n += w != 0;
    }
    return uint64_t(n);
}

}

Expected<Explanation> Circuit::why(size_t relation, std::span<const Word> row, const WhyLimits& limits)
{
    const Impl::Lease lease(*impl_);
    return impl_->why(impl_->outside[relation], row, limits);
}
bool Circuit::rests_on(size_t relation, size_t other) const
{
    const auto node = [&](size_t r) {
        const auto& is = impl_->rels[impl_->outside[r]];
        return is.recursive ? impl_->rels[*is.leveled].node : is.node;
    };
    const size_t wanted = node(other);
    std::unordered_set<size_t> seen{node(relation)};
    std::vector<size_t> todo(seen.begin(), seen.end());
    while (!todo.empty()) {
        const size_t at = todo.back();
        todo.pop_back();
        if (at == wanted) {
            return true;
        }
        for (const auto& [read, times]: impl_->ranks.reads(at)) {
            if (seen.insert(read).second) {
                todo.push_back(read);
            }
        }
    }
    return false;
}
std::pair<uint64_t, uint64_t> Circuit::standing(size_t relation, std::span<const Word> row, std::map<size_t, uint64_t>& depths) const
{
    const auto& is = impl_->rels[impl_->outside[relation]];
    const size_t node = is.recursive ? impl_->rels[*is.leveled].node : is.node;
    // How deep the rules below it are: the longest way down.
    std::vector<size_t> way{node};
    while (!way.empty()) {
        const size_t at = way.back();
        if (depths.contains(at)) {
            way.pop_back();
            continue;
        }
        uint64_t deep = 0;
        bool all = true;
        for (const auto& [read, times]: impl_->ranks.reads(at)) {
            if (read == at) {
                continue;
            }
            if (const auto it = depths.find(read); it != depths.end()) {
                deep = std::max(deep, it->second + 1);
            }
            else {
                all = false;
                way.push_back(read);
            }
        }
        if (all) {
            depths.emplace(at, deep);
            way.pop_back();
        }
    }
    const auto level = is.recursive ? impl_->level_of(*is.leveled, row) : std::nullopt;
    return {depths.at(node), uint64_t(level ? flow::int_of_word(*level) : 0)};
}
std::shared_ptr<Indexes> Circuit::shared_indexes() { return std::make_shared<Indexes>(Indexes{.few = WhyLimits{}.few}); }

Expected<Explanation> Circuit::why_not(size_t relation, std::span<const std::optional<Word>> cells, const WhyLimits& limits)
{
    const Impl::Lease lease(*impl_);
    return impl_->why_not(impl_->outside[relation], Cells(cells.begin(), cells.end()), limits);
}
bool Circuit::contains(size_t relation, std::span<const Word> row) const
{
    if (!impl_->began) {
        return false;
    }
    const auto& a = impl_->rows_of(impl_->outside[relation]);
    int64_t sum = 0;
    for (const auto& run: a.runs()) {
        const auto less = [&](size_t i, bool or_equal) {
            for (size_t c = 0; c < row.size(); c++) {
                if (const Word w = run.rows.column(c)[i]; w != row[c]) {
                    return w < row[c];
                }
            }
            return or_equal;
        };
        size_t from = 0;
        for (size_t to = run.rows.rows(); from < to;) {
            const size_t mid = from + (to - from) / 2;
            less(mid, false) ? from = mid + 1 : to = mid;
        }
        if (from < run.rows.rows() && !less(from, false) && less(from, true)) {      // a run has a row once
            sum += run.rows.weights()[from];
        }
    }
    return sum != 0;
}

size_t Circuit::size(size_t relation) const { return impl_->began ? set_size(impl_->rows_of(impl_->outside[relation])) : 0; }

size_t Circuit::bytes() const noexcept { return impl_->bytes(); }
void Circuit::clear(size_t relation) { impl_->clear(impl_->outside[relation]); }

TableSizes Circuit::sizes() const
{
    TableSizes s;
    for (const auto& p: impl_->patterns) {
        s.patterns += p.edges > 0;
        s.edges += p.edges;
        s.kids += p.kids.size();
    }
    for (const auto& a: impl_->tokens_) {
        s.tokens += present(a);
    }
    for (const auto& g: impl_->read_has) {
        s.waiting += present(g.waiting);
    }
    for (size_t r = 0; r < impl_->rels.size(); r++) {
        s.facts += set_size(impl_->rows_of(r));
    }
    for (const auto& a: impl_->agg_has) {
        s.groups += present(a.table);
    }
    for (const auto& g: impl_->grp_has) {
        s.groups += present(g.table);
        for (const auto& e: g.extremes) {
            s.groups += present(e);
        }
    }
    return s;
}

}
