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

#include "pattern.hpp"
#include "ranks.hpp"
#include "rows.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>

namespace memoria::circuit {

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

struct Circuit::Impl {
    // A relation's rows in another order of its columns.
    struct Order {
        Places columns;
        Arrangement rows;
        NodePtr permute;
    };

    // The tokens that wait for a relation by the same columns of it, whatever the pattern:
    // key, pattern, b, the token's other values. One table for each width of tokens.
    struct Reading {
        size_t relation;
        Places key;                     // the relation's columns, in their order
        size_t width;
        size_t order;                   // the relation's, that begins with them
        Arrangement waiting;
        Rows held;                      // tokens of this step, till the relation is complete
        std::vector<size_t> patterns;
        bool constants{};               // some of them have: there is another way than by the key
        NodePtr facts, tokens;          // the joins of changed facts and of changed tokens
    };

    struct Rel {
        Relation is;
        std::vector<Order> orders;      // the first: as declared
        Arrangement counts;
        Rows change;                    // of the counts, in this step
        Rows delta;                     // of the set, in the last step
        std::vector<size_t> readings, keyless, absences;
        std::vector<size_t> asked_by;   // aggregates, whose groups they are
        std::optional<size_t> found_for, values_of;     // the aggregate whose rows, whose values they are
        std::optional<size_t> id;       // among those of `outside`; none: made here, for an absence or an aggregate
        bool queued{}, reported{};
    };

    // An aggregate (section 5). The groups asked for, a set; the rows found for them, which
    // are counted and kept nowhere but in `table`; the values, a set that the rules match.
    struct Agg {
        std::shared_ptr<const Aggregate> is;
        ee::Rule rule;                  // with the relations' ids
        size_t asked, found, values;
        Arrangement table;              // (group, part) of a Total, or the rows found
        Rows change;                    // of the rows found, in this step
        Rows touched;                   // the groups asked for, or no more, since the last turn
        NodePtr before, there, parts, extreme;
    };

    struct Pat {
        Pat(const Pattern& p, Pool& pool):
            is(p), held(pool, 2 + p.width), new_edges(pool, 2 + p.edge_consts()), new_kids(pool, 1),
            passing(pool, 2 + p.width)
        {}

        Pattern is;
        size_t reading{}, order{};
        uint64_t edges{};
        Places wait;                    // of (pattern, b, values), a waiting row's columns
        Places place;                   // of each value, among the key and the others of a waiting row
        Rows held;                      // without a key: (pattern, b, values)
        Rows new_edges;                 // b, constants, b'
        std::map<uint64_t, uint64_t> kids;   // b: its edges of this pattern
        Rows new_kids;                  // b
        NodePtr to_wait, kid_tokens, kid_wait;
        NodePtr met, met_net;           // what a join by the key gave: to (pattern, b, constants, values)
        NodePtr facts, facts_net, facts_tokens;         // without a key
        NodePtr edge_tokens, edge_facts, edge_out;      // an edge that comes or goes
        NodePtr token_net;
        Rows passing;                   // an absence's tokens (pattern, b, values): on, unless a fact is there
        NodePtr pass_net, pass_edges;

        // By the constants (section 4, "The other way round"); made when first taken.
        bool by_consts{};               // its edges are in net_by_consts
        std::optional<size_t> exact;    // the relation's order that begins with key and constants
        NodePtr exact_facts, exact_out, held_net;       // tokens and edges to the facts
        NodePtr far, far_waiting, far_net, far_tokens;  // facts to the edges

        // What it computes with (b', values, other constants): a node, or a function where
        // words do not do; neither if there is nothing.
        NodePtr code;
        std::optional<Function> function;
    };

    struct Edge {
        uint64_t to;
        uint64_t rules;
    };

    Impl(std::vector<Relation> relations, const Options& o): options(o), run(pool)
    {
        for (auto& r: relations) {
            add_relation(std::move(r), outside.size());
        }
        // The empty token, where every rule begins.
        const Word root[1] = {0};
        Rows r(pool, 1);
        if (ok) {
            check(r.append(root, 1));
        }
        check(add_to(tokens(0), r));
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
    Pool pool;
    Runner run;
    World world;
    flow::Symbols& symbols{world.symbols};
    size_t sweep_at{};                              // no sweep below so many symbols and records
    std::vector<std::string> names;
    std::vector<Rel> rels;
    std::vector<size_t> outside;                    // the relations that are not the circuit's own, by their ids
    Ranks ranks;                                    // of the relations: their order in a step
    std::vector<Reading> readings;
    std::vector<std::unique_ptr<Pat>> patterns;
    std::unordered_map<std::string, size_t> pattern_of;
    std::unordered_map<std::string, Edge> edges;    // (pattern, b, constants)
    uint64_t last_b{};
    std::unordered_map<std::string, size_t> cut_of; // the relations that absences ask
    std::unordered_map<std::string, size_t> agg_of;
    std::vector<Agg> aggs;
    std::vector<size_t> new_edges;                  // patterns that have some in this step

    std::vector<Arrangement> tokens_;               // by width: b, values
    std::vector<Rows> new_tokens;                   // changes not yet taken
    std::vector<NodePtr> token_kids;
    std::vector<Arrangement> net_, net_by_consts_;  // by the constants: (pattern, b, c.., b'), and
                                                    // (pattern, column constants, b, b', the others)
    std::optional<Arrangement> kids_;               // b, pattern

    std::set<std::pair<size_t, size_t>> queue;      // (rank, relation)
    std::vector<size_t> circle;                     // the last rule's that was refused for one
    std::optional<size_t> done_rank;                // of the last turn: relations up to it are as they should be
    bool ok{true};
    std::vector<size_t> reported;
    StepStats stats;

    Arrangement& at(std::vector<Arrangement>& v, size_t i, size_t extra)
    {
        while (v.size() <= i) {
            v.push_back(table(v.size() + extra));
        }
        return v[i];
    }
    Arrangement& tokens(size_t width) { return at(tokens_, width, 1); }
    Arrangement& net(size_t consts) { return at(net_, consts, 3); }
    Arrangement& net_by_consts(size_t consts) { return at(net_by_consts_, consts, 3); }
    Arrangement& kids()
    {
        if (!kids_) {
            kids_ = table(2);
        }
        return *kids_;
    }

    static Expected<void> add_to(Arrangement& a, const Rows& sorted)
    {
        for (const auto& f: sorted.frames()) {
            LOGOS_TRY_VOID(a.add(f.view()));
        }
        return {};
    }

    // ---- Patterns

    Expected<size_t> order_of(size_t relation, const Places& first)
    {
        Rel& r = rels[relation];
        Places all = first;
        for (uint32_t c = 0; c < r.is.kinds.size(); c++) {
            if (std::ranges::find(first, c) == first.end()) {
                all.push_back(c);
            }
        }
        for (size_t i = 0; i < r.orders.size(); i++) {
            if (r.orders[i].columns == all) {
                return i;
            }
        }
        Order o{all, table(all.size()), {}};
        LOGOS_TRY_VOID(Runner::describe(o.permute, flow::describe_select(all.size(), {}, {}, {}, all)));
        Rows rows(pool, all.size());
        for (const auto& run: r.orders[0].rows.runs()) {
            LOGOS_TRY_VOID(rows.append(run.rows, 0, run.rows.rows()));
        }
        if (!rows.empty()) {
            LOGOS_TRY(auto p, run.select(o.permute, rows));
            LOGOS_TRY(auto s, run.sort(std::move(p)));
            LOGOS_TRY_VOID(add_to(o.rows, s));
        }
        r.orders.push_back(std::move(o));
        return r.orders.size() - 1;
    }

    Expected<size_t> pattern(const Pattern& p)
    {
        auto [it, fresh] = pattern_of.emplace(p.text(), patterns.size());
        if (!fresh) {
            return it->second;
        }
        const size_t id = patterns.size(), w = p.width, m = p.consts, t_ = p.others;
        patterns.push_back(std::make_unique<Pat>(p, pool));
        Pat& t = *patterns.back();
        if (!p.code.empty() || !p.computed.empty() || p.keep || p.kind == Pattern::head) {
            const size_t values = p.values(), columns = 1 + values + (p.kind == Pattern::head ? m : 0) + t_;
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
                for (const auto& c: p.columns) {
                    out.push_back(uint32_t(c.kind == Column::key ? 1 + c.at : c.kind == Column::constant ? 1 + values + c.at
                                                                                                         : place(p.computed[c.at])));
                }
            }
            if (const auto ops = as_select(code)) {
                LOGOS_TRY_VOID(Runner::describe(t.code, flow::describe_select(columns, {}, *ops, keep, out)));
            }
            else {
                t.function.emplace(columns, std::move(code), keep, std::move(out));
            }
        }
        if (!p.reads()) {
            return id;
        }

        // The relation's columns by what they are, each in the relation's order.
        Rel& r = rels[p.relation];
        if (p.kind == Pattern::absent) {
            r.absences.push_back(id);
        }
        Places key, constant;
        for (uint32_t c = 0; c < p.columns.size(); c++) {
            if (p.columns[c].kind == Column::key) {
                key.push_back(c);
            }
            if (p.columns[c].kind == Column::constant) {
                constant.push_back(c);
            }
        }
        // Where the pattern's select finds the relation's column c, given where its order has it.
        using Equal = std::vector<std::pair<uint32_t, uint32_t>>;
        auto fact_columns = [&](const Places& where, Equal& equal, Places& fresh) {
            for (uint32_t c = 0; c < p.columns.size(); c++) {
                if (p.columns[c].kind == Column::fresh) {
                    fresh.push_back(where[c]);
                }
                if (p.columns[c].kind == Column::same) {
                    equal.emplace_back(where[p.columns[c].at], where[c]);
                }
            }
        };
        const size_t n = p.columns.size(), k = key.size();
        if (k == 0) {
            LOGOS_TRY(t.order, order_of(p.relation, constant));
            r.keyless.push_back(id);
            // A fact: (pattern, constants, new values).
            Equal equal;
            Places out{uint32_t(n)};
            Places fresh;
            fact_columns(range(0, n), equal, fresh);
            add(out, constant);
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
            LOGOS_TRY_VOID(Runner::describe(t.facts, flow::describe_select(n, self, code, keep, out)));
            t.by_consts = true;
            t.exact = t.order;
            LOGOS_TRY_VOID(describe_exact(t));
            return id;
        }

        LOGOS_TRY(t.order, order_of(p.relation, key));
        t.reading = readings.size();
        for (size_t i = 0; i < readings.size(); i++) {
            if (readings[i].relation == p.relation && readings[i].key == key && readings[i].width == w) {
                t.reading = i;
            }
        }
        if (t.reading == readings.size()) {
            readings.push_back(Reading{p.relation, key, w, t.order, table(2 + w), Rows(pool, 2 + w), {}, false, {}, {}});
            r.readings.push_back(t.reading);
        }
        readings[t.reading].patterns.push_back(id);
        readings[t.reading].constants = readings[t.reading].constants || m > 0;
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
        t.place = place;
        for (uint32_t c: key) {
            t.wait.push_back(2 + p.columns[c].at);
        }
        t.wait.push_back(0);
        t.wait.push_back(1);
        for (uint32_t v: others) {
            t.wait.push_back(2 + v);
        }
        LOGOS_TRY_VOID(Runner::describe(t.to_wait, flow::describe_select(2 + w, {}, {}, {}, t.wait)));
        const Word self[1] = {id};
        // (b, values) with the pattern put before it: register 1 + w is the constant.
        Places kid;
        for (uint32_t c: t.wait) {
            kid.push_back(c == 0 ? uint32_t(1 + w) : c - 1);
        }
        LOGOS_TRY_VOID(Runner::describe(t.kid_wait, flow::describe_select(1 + w, self, {}, {}, kid)));

        // A join by the key gives (pattern, b, key, others, the relation's columns after the key).
        auto places_of_facts = [&](uint32_t key_at, uint32_t rest_at) {
            Places where(n);
            const auto& columns = r.orders[t.order].columns;
            for (uint32_t i = 0; i < n; i++) {
                where[columns[i]] = i < k ? key_at + i : rest_at + i - uint32_t(k);
            }
            return where;
        };
        {
            const Places where = places_of_facts(2, uint32_t(2 + w));
            Equal equal;
            Places fresh, out{0, 1};
            fact_columns(where, equal, fresh);
            for (uint32_t c: constant) {
                out.push_back(where[c]);
            }
            for (uint32_t v = 0; v < w; v++) {
                out.push_back(2 + place[v]);
            }
            add(out, fresh);
            LOGOS_TRY_VOID(Runner::describe(t.met, describe_equal(2 + w + n - k, equal, out)));
        }
        {
            // An edge's: (b', values, constants, the others, the relation's columns after the key).
            Places where = places_of_facts(0, uint32_t(1 + w + m + t_));
            for (size_t i = 0; i < k; i++) {
                where[key[i]] = 1 + p.columns[key[i]].at;
            }
            Equal equal;
            Places fresh, out = range(0, 1 + w);
            fact_columns(where, equal, fresh);
            for (size_t i = 0; i < m; i++) {
                equal.emplace_back(uint32_t(1 + w + i), where[constant[i]]);
            }
            add(out, fresh);
            add(out, range(1 + w + m, 1 + w + m + t_));
            LOGOS_TRY_VOID(Runner::describe(t.edge_out, describe_equal(1 + w + m + t_ + n - k, equal, out)));
        }
        return id;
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
    Expected<void> describe_exact(Pat& t)
    {
        const Pattern& p = t.is;
        const Order& order = rels[p.relation].orders[*t.exact];
        const size_t n = p.columns.size(), first = p.key_columns() + p.consts, w = p.width, others = p.others;
        Places where(n);
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t c = order.columns[i];
            where[c] = p.columns[c].kind == Column::key ? 1 + p.columns[c].at : uint32_t(1 + w + others + i - first);
        }
        std::vector<std::pair<uint32_t, uint32_t>> equal;
        Places out = range(0, 1 + w);
        for (uint32_t c = 0; c < n; c++) {
            if (p.columns[c].kind == Column::fresh) {
                out.push_back(where[c]);
            }
            if (p.columns[c].kind == Column::same) {
                equal.emplace_back(where[p.columns[c].at], where[c]);
            }
        }
        add(out, range(1 + w, 1 + w + others));
        return Runner::describe(t.exact_out, describe_equal(1 + w + others + n - first, equal, out));
    }

    // ---- Rules

    static std::string edge_key(size_t pattern, uint64_t b, const std::vector<Word>& consts)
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
        const size_t n = is.kinds.size();
        names.push_back(is.name);
        rels.push_back(Rel{std::move(is), {}, table(n), Rows(pool, n), Rows(pool, n), {}, {}, {}, {}, {}, {}, id, false, false});
        rels.back().orders.push_back(Order{range(0, n), table(n), {}});
        if (id) {
            outside.push_back(rels.size() - 1);
        }
        return ranks.add();
    }

    // The relation an absence asks, and the rule that keeps it, changed as often as those that ask.
    Expected<size_t> cut(const Cut& c, int weight)
    {
        if (c.whole()) {
            return c.relation;
        }
        auto [it, fresh] = cut_of.emplace(c.text(), rels.size());
        if (fresh) {
            Relation r{names[c.relation] + " cut", {}};
            for (size_t i = 0; i < c.columns.size(); i++) {
                if (c.columns[i].kind == Column::fresh) {
                    r.kinds.push_back(rels[c.relation].is.kinds[i]);
                }
            }
            add_relation(std::move(r));
        }
        const size_t id = it->second;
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

    // Counts that a relation's rules read another.
    void count_use(size_t relation, size_t read, int weight)
    {
        weight > 0 ? ranks.use(relation, read) : ranks.unuse(relation, read);
        for (const auto& [r, was]: ranks.moved()) {
            if (rels[r].queued) {
                queue.erase({was, r});
                queue.emplace(ranks[r], r);
            }
        }
    }

    size_t relation_of(const PlanStep& s, const Agg& a) const { return s.pattern.kind == Pattern::head ? a.asked : a.values; }

    // The aggregate, its rule changed as often as those that ask it.
    Expected<size_t> aggregate(const std::shared_ptr<const Aggregate>& a, int weight)
    {
        auto [it, fresh] = agg_of.emplace(a->text, aggs.size());
        const size_t id = it->second;
        if (fresh) {
            static constexpr std::string_view NAMES[] = {"count", "sum", "mean", "min", "max"};
            const std::string name = std::format("{} {}", NAMES[size_t(a->fn)], id);
            const size_t g = a->group.size();
            Relation asked{name + " asked", a->group}, found{name + " found", a->group}, values{name, a->group};
            if (a->target) {
                found.kinds.push_back(*a->target);
            }
            values.kinds.push_back(a->result());
            for (Relation* r: {&found, &values}) {
                r->kinds.insert(r->kinds.end(), a->witnesses.begin(), a->witnesses.end());
            }
            const size_t columns = found.kinds.size(), k = add_relation(std::move(asked)), m = add_relation(std::move(found)),
                         v = add_relation(std::move(values));
            ee::Rule rule = a->rule;
            rule.body[0].atom.rel_id = own_id(k);
            rule.head.rel_id = own_id(m);
            aggs.push_back(Agg{a, std::move(rule), k, m, v, table(a->adds() ? g + 1 : columns), Rows(pool, columns),
                               Rows(pool, g), {}, {}, {}, {}});
            rels[k].asked_by.push_back(id);
            rels[m].found_for = id;
            rels[v].values_of = id;
        }
        const ee::Rule rule = aggs[id].rule;
        LOGOS_TRY(const RuleChange change, apply(rule, weight));
        (void)change;
        count_use(aggs[id].values, aggs[id].asked, weight);
        count_use(aggs[id].values, aggs[id].found, weight);
        return id;
    }

    // A rule that cannot be is taken back at once: its edges that come and go are none.
    Expected<RuleChange> change_rule(const ee::Rule& rule, int weight)
    {
        circle.clear();
        LOGOS_TRY(const RuleChange change, apply(rule, weight));
        if (!ranks.circle()) {
            return change;
        }
        for (const size_t r: *ranks.circle()) {
            if (rels[r].id) {
                circle.push_back(*rels[r].id);
            }
        }
        LOGOS_TRY(const RuleChange back, apply(rule, -weight));
        (void)back;
        ranks.forget_circle();
        std::string text;
        for (const size_t r: circle) {
            text += names[outside[r]] + " <- ";
        }
        return make_error(ErrorCode::UNSUPPORTED, "{}:{}: a recursion, which the circuit does not have yet: {}{}", rule.loc.line,
                          rule.loc.column, text, names[outside[circle.front()]]);
    }

    Expected<RuleChange> apply(const ee::Rule& rule, int weight)
    {
        LOGOS_TRY(auto steps, plan(rule, symbols, outside));
        for (auto& s: steps) {
            if (s.aggregate) {
                const auto known = agg_of.find(s.aggregate->text);
                s.pattern.relation = known == agg_of.end() ? rels.size() : relation_of(s, aggs[known->second]);
            }
            if (s.cut) {
                const auto known = cut_of.find(s.cut->text());
                s.pattern.relation = s.cut->whole() ? s.cut->relation : known != cut_of.end() ? known->second : rels.size();
            }
        }
        if (weight < 0) {
            LOGOS_TRY_VOID(find(steps, rule.loc));
        }
        for (auto& s: steps) {
            if (s.cut) {
                LOGOS_TRY(s.pattern.relation, cut(*s.cut, weight));
            }
            if (s.aggregate && s.aside) {
                LOGOS_TRY_VOID(aggregate(s.aggregate, weight));
            }
            if (s.aggregate) {
                s.pattern.relation = relation_of(s, aggs[agg_of.at(s.aggregate->text)]);
            }
        }
        return change_steps(steps, relation_by(rule.head.rel_id, outside), weight);
    }

    // NOT_FOUND unless all the rule's edges are there.
    Expected<void> find(std::span<const PlanStep> steps, ee::Loc loc)
    {
        uint64_t b = 0;
        for (const auto& s: steps) {
            const auto p = pattern_of.find(s.pattern.text());
            const auto e = p == pattern_of.end() ? edges.end() : edges.find(edge_key(p->second, b, s.consts));
            if (e == edges.end()) {
                return make_error(ErrorCode::NOT_FOUND, "{}:{}: there is no such rule to take away", loc.line, loc.column);
            }
            b = s.aside ? b : e->second.to;
        }
        return {};
    }

    Expected<RuleChange> change_steps(std::span<const PlanStep> steps, size_t relation, int weight)
    {
        uint64_t b = 0;
        RuleChange change;
        for (const auto& s: steps) {
            LOGOS_TRY(const size_t id, pattern(s.pattern));
            Pat& p = *patterns[id];
            const std::string key = edge_key(id, b, s.consts);
            auto it = edges.find(key);
            if (it == edges.end()) {
                it = edges.emplace(key, Edge{++last_b, 0}).first;
            }
            const uint64_t to = it->second.to;
            const bool was = it->second.rules > 0;
            it->second.rules = uint64_t(int64_t(it->second.rules) + weight);
            const bool is = it->second.rules > 0;
            change = {to, it->second.rules};
            if (was != is) {
                const int sign = is ? 1 : -1;
                std::vector<Word> row{b};
                row.insert(row.end(), s.consts.begin(), s.consts.end());
                row.push_back(to);
                if (p.new_edges.empty()) {
                    new_edges.push_back(id);
                }
                LOGOS_TRY_VOID(p.new_edges.append(row, sign));
                p.edges = uint64_t(int64_t(p.edges) + sign);
                uint64_t& kids = p.kids[b];
                kids = uint64_t(int64_t(kids) + sign);
                if (kids == uint64_t(is)) {            // the first, or the last gone
                    LOGOS_TRY_VOID(p.new_kids.append(std::span(row).first(1), sign));
                    if (!is) {
                        p.kids.erase(b);
                    }
                }
                if (!is) {
                    edges.erase(it);
                }
            }
            if (s.pattern.reads()) {
                count_use(relation, s.pattern.relation, weight);
            }
            if (s.aside) {
                // Who asks for a group is no use of its relation: a group's value depends on the
                // aggregate's body alone. So groups asked for late in a step give the
                // aggregate another turn, and rules of many strata share it.
                continue;
            }
            b = to;
        }
        return change;
    }

    // ---- A step

    void wake(size_t relation)
    {
        Rel& r = rels[relation];
        if (!r.queued) {
            r.queued = true;
            queue.emplace(ranks[relation], relation);
        }
    }

    bool complete(size_t relation) const { return done_rank && ranks[relation] <= *done_rank; }

    Rows& fresh_tokens(size_t width)
    {
        while (new_tokens.size() <= width) {
            new_tokens.emplace_back(pool, new_tokens.size() + 1);
        }
        return new_tokens[width];
    }

    // The parts of sorted rows that begin with one pattern.
    template <typename Fn>
    Expected<void> each_pattern(const Rows& sorted, Fn&& fn)
    {
        std::optional<size_t> id;
        Rows part(pool, sorted.columns());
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
            Pat& p = *patterns[id];
            LOGOS_TRY(auto rows, run.select(p.met, part));
            return by_net(p, std::move(rows));
        });
    }

    // (pattern, b, constants, values, new values) by the net.
    Expected<void> by_net(Pat& p, Rows rows)
    {
        const size_t m = p.is.consts, all = p.is.edge_consts(), values = p.is.values(), left = 2 + m + values;
        LOGOS_TRY(auto s, run.sort(std::move(rows)));
        Places out{uint32_t(left + 2 + all)};
        add(out, range(2 + m, left));
        add(out, range(left + 2 + m, left + 2 + all));
        LOGOS_TRY(auto t, run.join(p.met_net, s, net(all), 2 + m, out));
        return finish(p, std::move(t));
    }

    // (b', values, new values, the other constants): what the pattern computes, and where it goes.
    Expected<void> finish(Pat& p, Rows rows)
    {
        if (rows.empty()) {
            return {};
        }
        if (p.function) {
            LOGOS_TRY(rows, p.function->run(rows, world, pool));
        }
        else if (p.code) {
            LOGOS_TRY(rows, run.select(p.code, rows));
        }
        if (p.is.kind == Pattern::head) {
            if (!rows.empty()) {
                rels[p.is.relation].change.take(std::move(rows));
                wake(p.is.relation);
            }
            return {};
        }
        if (p.is.kind == Pattern::absent) {
            rows.negate();              // where a fact is there, the token is taken back
        }
        fresh_tokens(p.is.values_out()).take(std::move(rows));
        return {};
    }

    // The tokens of an absence whose relation is complete go on; `finish` takes some back.
    Expected<void> pass(Pat& p)
    {
        if (p.passing.empty()) {
            return {};
        }
        const size_t w = p.is.width, m = p.is.consts;
        LOGOS_TRY(auto rows, run.sort(std::exchange(p.passing, Rows(pool, 2 + w))));
        Places out{uint32_t(2 + w + 2 + m)};
        add(out, range(2, 2 + w));
        LOGOS_TRY(auto t, run.join(p.pass_net, rows, net(m), 2, out));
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
        std::pair<Rows, Rows> out(Rows(pool, rows.columns()), Rows(pool, rows.columns()));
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
    Expected<void> take_held(Reading& g)
    {
        if (g.held.empty()) {
            return {};
        }
        LOGOS_TRY(auto held, run.sort(std::exchange(g.held, Rows(pool, 2 + g.width))));
        LOGOS_TRY_VOID(add_to(g.waiting, held));
        const size_t k = g.key.size(), n = rels[g.relation].is.kinds.size();
        Rows few(pool, 2 + g.width), many(pool, 2 + g.width);
        if (const Arrangement& facts = rels[g.relation].orders[g.order].rows; g.constants && many_of(held, facts, k)) {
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
        LOGOS_TRY(auto met, run.join(g.tokens, few, rels[g.relation].orders[g.order].rows, k, out));
        return meet(std::move(met));
    }

    // Tokens (key, pattern, b, others) whose key has many facts: those with fewer edges go by the
    // edges' constants, the others to `rest`.
    Expected<void> tokens_by_edges(const Reading& g, const Rows& many, Rows& rest)
    {
        const size_t k = g.key.size(), w = g.width;
        const Arrangement& facts = rels[g.relation].orders[g.order].rows;
        std::map<size_t, Rows> far;             // by pattern: (pattern, b, values)
        LOGOS_TRY(auto one, pool.take(2 + w));
        one.frame().set_rows(1);
        for (const auto& f: many.frames()) {
            const BatchView v = f.view();
            size_t of_key = 0;
            for (size_t i = 0; i < v.rows(); i++) {
                if (i == 0 || !equal(v, i - 1, i, k)) {
                    of_key = facts.count(v, i, k);
                }
                const size_t id = size_t(v.column(k)[i]);
                const Pat& p = *patterns[id];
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
                LOGOS_TRY_VOID(far.try_emplace(id, pool, 2 + w).first->second.append(row, v.weights()[i]));
            }
        }
        pool.give(std::move(one));
        for (auto& [id, rows]: far) {
            LOGOS_TRY(auto sorted, run.sort(std::move(rows)));
            LOGOS_TRY_VOID(by_edges(*patterns[id], sorted));
        }
        return {};
    }

    // The tokens held for a pattern without a key, with the relation as it is now.
    Expected<void> take_held(Pat& p)
    {
        if (p.held.empty()) {
            return {};
        }
        LOGOS_TRY(auto held, run.sort(std::exchange(p.held, Rows(pool, 2 + p.is.width))));
        return by_edges(p, held);
    }

    // Tokens (pattern, b, values) by their edges, then the facts.
    Expected<void> by_edges(Pat& p, const Rows& sorted)
    {
        const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), left = 2 + w;
        Places out;
        for (const uint32_t c: columns_of(p.is, Column::key)) {
            out.push_back(2 + p.is.columns[c].at);
        }
        add(out, range(left + 2, left + 2 + m));
        out.push_back(uint32_t(left + 2 + all));
        add(out, range(2, left));
        add(out, range(left + 2 + m, left + 2 + all));
        LOGOS_TRY(auto rows, run.join(p.held_net, sorted, net(all), 2, out));
        return exact(p, std::move(rows));
    }

    // (key, constants, b', values, the other constants) with the facts of that key and constants.
    Expected<void> exact(Pat& p, Rows rows)
    {
        if (rows.empty()) {
            return {};
        }
        if (!p.exact) {
            Places first = columns_of(p.is, Column::key);
            add(first, columns_of(p.is, Column::constant));
            LOGOS_TRY(p.exact, order_of(p.is.relation, first));
            LOGOS_TRY_VOID(describe_exact(p));
        }
        const size_t first = p.is.key_columns() + p.is.consts, left = rows.columns(), n = p.is.columns.size();
        LOGOS_TRY(auto s, run.sort(std::move(rows)));
        Places out = range(first, left);
        add(out, range(left + first, left + n));
        LOGOS_TRY(auto met, run.join(p.exact_facts, s, rels[p.is.relation].orders[*p.exact].rows, first, out));
        if (met.empty()) {
            return {};
        }
        LOGOS_TRY(auto t, run.select(p.exact_out, met));
        return finish(p, std::move(t));
    }

    // Changed facts, in the reading's order, whose key has many tokens waiting: for each pattern
    // the tokens by the key, or those of the edges of the fact's constants.
    Expected<void> facts_by_edges(const Reading& g, const Rows& many)
    {
        const size_t k = g.key.size(), n = rels[g.relation].is.kinds.size();
        for (const size_t id: g.patterns) {
            Pat& p = *patterns[id];
            if (p.edges == 0) {
                continue;
            }
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), fresh = p.is.fresh;
            if (!p.far) {
                // (pattern, constants, key, new values).
                const Places constant = columns_of(p.is, Column::constant);
                const Places& columns = rels[g.relation].orders[g.order].columns;
                Places where(n), out;
                for (uint32_t i = 0; i < n; i++) {
                    where[columns[i]] = i;
                }
                for (const uint32_t c: constant) {
                    out.push_back(where[c]);
                }
                add(out, range(0, k));
                std::vector<std::pair<uint32_t, uint32_t>> equal;
                for (uint32_t c = 0; c < n; c++) {
                    if (p.is.columns[c].kind == Column::fresh) {
                        out.push_back(where[c]);
                    }
                    if (p.is.columns[c].kind == Column::same) {
                        equal.emplace_back(where[p.is.columns[c].at], where[c]);
                    }
                }
                LOGOS_TRY_VOID(Runner::describe(p.far, describe_equal(n, equal, out)));
            }
            LOGOS_TRY(const auto facts, run.select(p.far, many));
            if (facts.empty()) {
                continue;
            }
            LOGOS_TRY_VOID(want_by_consts(p, id));
            Rows by_key(pool, k + 1 + m + fresh), by_consts(pool, 1 + m + k + fresh);
            LOGOS_TRY(auto a, pool.take(by_key.columns()));
            LOGOS_TRY(auto b, pool.take(by_consts.columns()));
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
                    const size_t waiting = g.waiting.count(a.view(), 0, k + 1);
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
            pool.give(std::move(a));
            pool.give(std::move(b));
            if (!by_key.empty()) {
                const size_t left = by_key.columns();
                LOGOS_TRY(auto s, run.sort(std::move(by_key)));
                Places out{uint32_t(k), uint32_t(left + k + 1)};
                add(out, range(k + 1, k + 1 + m));
                for (size_t x = 0; x < w; x++) {
                    out.push_back(uint32_t(left + (p.place[x] < k ? p.place[x] : p.place[x] + 2)));
                }
                add(out, range(k + 1 + m, left));
                LOGOS_TRY(auto met, run.join(p.far_waiting, s, g.waiting, k + 1, out));
                LOGOS_TRY_VOID(by_net(p, std::move(met)));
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
                LOGOS_TRY(auto hit, run.join(p.far_net, s, net_by_consts(all), 1 + m, out));
                LOGOS_TRY(auto sorted, run.sort(std::move(hit)));
                const size_t l = k + 3 + fresh + p.is.others;
                Places token{uint32_t(k + 2)};
                for (size_t x = 0; x < w; x++) {
                    token.push_back(uint32_t(l + (p.place[x] < k ? p.place[x] : p.place[x] + 2)));
                }
                add(token, range(k + 3, l));
                LOGOS_TRY(auto t, run.join(p.far_tokens, sorted, g.waiting, k + 2, token));
                LOGOS_TRY_VOID(finish(p, std::move(t)));
            }
        }
        return {};
    }

    // The pattern's edges in net_by_consts, from now on.
    Expected<void> want_by_consts(Pat& p, size_t id)
    {
        if (p.by_consts) {
            return {};
        }
        p.by_consts = true;
        const size_t m = p.is.consts, all = p.is.edge_consts();
        Rows self(pool, 1);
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
        return add_to(net_by_consts(all), sorted);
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
                LOGOS_TRY(auto t, run.sort(std::exchange(new_tokens[w], Rows(pool, 1 + w))));
                stats.tokens += t.size();
                LOGOS_TRY_VOID(add_to(tokens(w), t));
                if (token_kids.size() <= w) {
                    token_kids.resize(w + 1);
                }
                Places out{uint32_t(1 + w + 1), 0};
                add(out, range(1, 1 + w));
                LOGOS_TRY(auto routed, run.join(token_kids[w], t, kids(), 1, out));
                LOGOS_TRY(auto sorted, run.sort(std::move(routed)));
                LOGOS_TRY_VOID(each_pattern(sorted, [&](size_t id, const Rows& part) { return route(id, part); }));
            }
        }
        return {};
    }

    // Changed tokens (pattern, b, values) of one pattern.
    Expected<void> route(size_t id, const Rows& part)
    {
        Pat& p = *patterns[id];
        const size_t w = p.is.width, all = p.is.edge_consts();
        if (!p.is.reads()) {
            Places out{uint32_t(2 + w + 2 + all)};
            add(out, range(2, 2 + w));
            add(out, range(2 + w + 2, 2 + w + 2 + all));
            LOGOS_TRY(auto rows, run.join(p.token_net, part, net(all), 2, out));
            return finish(p, std::move(rows));
        }
        const bool now = complete(p.is.relation);
        if (p.is.kind == Pattern::absent) {
            for (const auto& f: part.frames()) {
                LOGOS_TRY_VOID(p.passing.append(f.view(), 0, f.rows()));
            }
            if (now) {
                LOGOS_TRY_VOID(pass(p));
            }
        }
        if (p.is.key_columns() == 0) {
            for (const auto& f: part.frames()) {
                LOGOS_TRY_VOID(p.held.append(f.view(), 0, f.rows()));
            }
            if (now) {
                return take_held(p);
            }
        }
        else {
            Reading& g = readings[p.reading];
            LOGOS_TRY(auto rows, run.select(p.to_wait, part));
            g.held.take(std::move(rows));
            if (now) {
                return take_held(g);
            }
        }
        wake(p.is.relation);
        return {};
    }

    // The edges that come and go meet the state before the step.
    Expected<void> take_edges()
    {
        for (const size_t id: std::exchange(new_edges, {})) {
            Pat& p = *patterns[id];
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), n = p.is.columns.size();
            LOGOS_TRY(auto kid_rows, run.sort(std::exchange(p.new_kids, Rows(pool, 1))));
            LOGOS_TRY(auto rows, run.sort(std::exchange(p.new_edges, Rows(pool, 2 + all))));
            // (b, constants, the others, b') with the tokens (b, values).
            const Places consts = range(1, 1 + m), others = range(1 + m, 1 + all), values = range(2 + all + 1, 2 + all + 1 + w),
                         to{uint32_t(1 + all)};
            if (p.is.kind == Pattern::absent) {
                Places out = to;
                add(out, values);
                LOGOS_TRY(auto t, run.join(p.pass_edges, rows, tokens(w), 1, out));
                fresh_tokens(w).take(std::move(t));
            }
            if (!p.is.reads()) {
                Places out = to;
                add(out, values);
                add(out, consts);
                add(out, others);
                LOGOS_TRY(auto t, run.join(p.edge_tokens, rows, tokens(w), 1, out));
                LOGOS_TRY_VOID(finish(p, std::move(t)));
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
                LOGOS_TRY(auto t, run.join(p.edge_tokens, rows, tokens(w), 1, out));
                if (k > 0) {
                    const Reading& g = readings[p.reading];
                    LOGOS_TRY(auto s, run.sort(std::move(t)));
                    Rows few(pool, s.columns());
                    t = Rows(pool, s.columns());
                    if (const Arrangement& facts = rels[g.relation].orders[g.order].rows; m > 0 && many_of(s, facts, k)) {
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
                    LOGOS_TRY(auto f, run.join(p.edge_facts, few, rels[g.relation].orders[g.order].rows, k, met));
                    if (!f.empty()) {
                        LOGOS_TRY(auto r, run.select(p.edge_out, f));
                        LOGOS_TRY_VOID(finish(p, std::move(r)));
                    }
                }
                LOGOS_TRY_VOID(exact(p, std::move(t)));
                if (k > 0) {
                    // The tokens of a first or last edge begin or cease to wait.
                    Places kid{0};
                    add(kid, range(2, 2 + w));
                    LOGOS_TRY(auto waits, run.join(p.kid_tokens, kid_rows, tokens(w), 1, kid));
                    if (!waits.empty()) {
                        LOGOS_TRY(auto r, run.select(p.kid_wait, waits));
                        LOGOS_TRY(auto sorted, run.sort(std::move(r)));
                        LOGOS_TRY_VOID(add_to(readings[p.reading].waiting, sorted));
                    }
                }
            }
            // The tables of the net.
            Rows by_b(pool, 3 + all), by_consts(pool, 3 + all), new_kids(pool, 2);
            std::vector<Word> row(3 + all);
            for (const auto& f: rows.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    row[0] = id;
                    for (size_t c = 0; c < 2 + all; c++) {
                        row[1 + c] = v.column(c)[i];
                    }
                    LOGOS_TRY_VOID(by_b.append(row, v.weights()[i]));
                    if (p.by_consts) {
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
            LOGOS_TRY(auto a, run.sort(std::move(by_b)));
            LOGOS_TRY_VOID(add_to(net(all), a));
            LOGOS_TRY(auto b, run.sort(std::move(by_consts)));
            LOGOS_TRY_VOID(add_to(net_by_consts(all), b));
            LOGOS_TRY(auto c, run.sort(std::move(new_kids)));
            LOGOS_TRY_VOID(add_to(kids(), c));
        }
        return {};
    }

    // The values of the groups that a step touched, the old ones taken back.
    Expected<void> reduce(Agg& a, Rel& values)
    {
        const size_t g = a.is->group.size(), n = values.is.kinds.size();
        const Rows change = std::exchange(a.change, Rows(pool, a.change.columns()));
        const Rel& asked = rels[a.asked];
        Rows touched = std::exchange(a.touched, Rows(pool, g));
        std::vector<Word> row(a.table.columns()), group(g);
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
        LOGOS_TRY(touched, run.sort(std::move(touched)));
        touched.once();
        LOGOS_TRY(auto old, run.join(a.before, touched, values.orders[0].rows, g, range(g, g + n)));
        old.negate();
        values.change.take(std::move(old));

        if (a.is->adds()) {
            Rows parts(pool, g + 1);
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
            LOGOS_TRY_VOID(add_to(a.table, sorted));
        }
        else {
            LOGOS_TRY_VOID(add_to(a.table, change));
        }

        LOGOS_TRY(auto met, run.join(a.there, touched, asked.orders[0].rows, g, range(0, g)));
        LOGOS_TRY(const auto there, run.sort(std::move(met)));
        if (there.empty()) {
            return {};
        }
        if (!a.is->adds() && a.is->target != ee::Kind::symbol) {
            LOGOS_TRY(auto best, run.extreme(a.extreme, there, a.table, g, a.is->fn == AggFn::max));
            values.change.take(std::move(best));
            return {};
        }
        LOGOS_TRY(auto all, run.join(a.parts, there, a.table, g, range(g, g + a.table.columns())));
        LOGOS_TRY(const auto rows, run.sort(std::move(all)));
        return a.is->adds() ? totals(a, there, rows, values) : by_text(a, rows, values);
    }

    // The groups' values from their parts, both in the groups' order.
    Expected<void> totals(const Agg& a, const Rows& groups, const Rows& parts, Rel& values)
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

    // The least or the greatest text of each group: a word's order is not its text's, so
    // the group is read whole.
    Expected<void> by_text(const Agg& a, const Rows& rows, Rel& values)
    {
        const size_t g = a.is->group.size(), n = rows.columns();
        std::vector<Word> best, row(n);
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
                const int d = symbols.text(row[g]).compare(symbols.text(best[g]));
                if (a.is->fn == AggFn::max ? d >= 0 : d < 0) {
                    best = row;
                }
            }
        }
        return best.empty() ? Expected<void>{} : values.change.append(best, 1);
    }

    // A relation's turn: all that derives it is done.
    Expected<void> take(size_t relation)
    {
        Rel& r = rels[relation];
        const size_t n = r.is.kinds.size();
        stats.relations++;
        if (r.found_for) {
            Agg& a = aggs[*r.found_for];
            LOGOS_TRY(a.change, run.sort(std::exchange(r.change, Rows(pool, n))));
            wake(a.values);
            done_rank = ranks[relation];
            return {};
        }
        if (r.values_of) {
            LOGOS_TRY_VOID(reduce(aggs[*r.values_of], r));
        }
        Rows delta(pool, n);
        if (!r.change.empty()) {
            LOGOS_TRY(auto change, run.sort(std::exchange(r.change, Rows(pool, n))));
            LOGOS_TRY(delta, run.distinct(change, r.counts));
            LOGOS_TRY_VOID(add_to(r.counts, change));
        }
        std::vector<Rows> ordered;
        if (!delta.empty()) {
            for (size_t i = 0; i < r.orders.size(); i++) {
                Rows o(pool, n);
                if (i) {
                    LOGOS_TRY(auto p, run.select(r.orders[i].permute, delta));
                    LOGOS_TRY(o, run.sort(std::move(p)));
                }
                ordered.push_back(std::move(o));
            }
            // The waiting tokens as they were before the step.
            for (const size_t i: r.readings) {
                Reading& g = readings[i];
                if (g.waiting.runs().empty()) {
                    continue;
                }
                stats.readings++;
                const size_t k = g.key.size();
                const Rows& facts = g.order ? ordered[g.order] : delta;
                Places out{uint32_t(n + k), uint32_t(n + k + 1)};
                add(out, range(0, k));
                add(out, range(n + k + 2, n + 2 + g.width));
                add(out, range(k, n));
                std::optional<std::pair<Rows, Rows>> parts;
                if (g.constants && many_of(facts, g.waiting, k)) {
                    LOGOS_TRY(parts, split(facts, g.waiting, k));
                }
                LOGOS_TRY(auto met, run.join(g.facts, parts ? parts->first : facts, g.waiting, k, out));
                LOGOS_TRY_VOID(meet(std::move(met)));
                if (parts && !parts->second.empty()) {
                    LOGOS_TRY_VOID(facts_by_edges(g, parts->second));
                }
            }
        }
        // Without a key: the tokens as they are now with the changed facts, and those held
        // with the facts before.
        for (const size_t id: r.keyless) {
            Pat& p = *patterns[id];
            LOGOS_TRY_VOID(take_held(p));
            if (delta.empty() || p.edges == 0) {
                continue;
            }
            const size_t w = p.is.width, m = p.is.consts, all = p.is.edge_consts(), fresh = p.is.fresh;
            LOGOS_TRY(auto facts, run.select(p.facts, delta));
            LOGOS_TRY(auto s, run.sort(std::move(facts)));
            const auto left = uint32_t(1 + m + fresh);
            Places out{uint32_t(left + 1 + m), uint32_t(left + 2 + m)};
            add(out, range(1 + m, left));
            add(out, range(left + 3 + m, left + 3 + all));
            LOGOS_TRY(auto hit, run.join(p.facts_net, s, net_by_consts(all), 1 + m, out));
            LOGOS_TRY(auto by_b, run.sort(std::move(hit)));
            // (b, b', new values, the other constants) with the tokens (b, values).
            const size_t l = 2 + fresh + p.is.others;
            Places token{1};
            add(token, range(l + 1, l + 1 + w));
            add(token, range(2, l));
            LOGOS_TRY(auto t, run.join(p.facts_tokens, by_b, tokens(w), 1, token));
            LOGOS_TRY_VOID(finish(p, std::move(t)));
        }
        for (size_t i = 0; i < ordered.size(); i++) {
            LOGOS_TRY_VOID(add_to(r.orders[i].rows, i ? ordered[i] : delta));
        }
        for (const size_t id: r.absences) {
            LOGOS_TRY_VOID(pass(*patterns[id]));
        }
        done_rank = ranks[relation];
        for (const size_t i: r.readings) {
            LOGOS_TRY_VOID(take_held(readings[i]));
        }
        if (!delta.empty()) {
            for (const size_t i: r.asked_by) {
                Agg& a = aggs[i];
                for (const auto& f: delta.frames()) {
                    LOGOS_TRY_VOID(a.touched.append(f.view(), 0, f.rows()));
                }
                a.touched.once();       // a group that came and went is touched all the same
                wake(a.values);
            }
        }
        // A relation may have several turns in a step: what they came to together.
        if (!r.reported) {
            r.delta = std::move(delta);
            r.reported = true;
            reported.push_back(relation);
        }
        else if (!delta.empty()) {
            r.delta.take(std::move(delta));
            LOGOS_TRY(r.delta, run.sort(std::exchange(r.delta, Rows(pool, n))));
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
            tables.emplace_back(&a, from);
            rows += a.rows();
        };
        for (const auto& a: tokens_) {
            table(a, 1);
        }
        for (const auto& a: net_) {
            table(a, 2);
        }
        for (const auto& r: rels) {
            table(r.counts, 0);
        }
        for (const auto& a: aggs) {
            table(a.table, 0);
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
            for (const auto& r: a->runs()) {
                mark(r.rows, from);
            }
        }
        for (const auto& r: rels) {
            for (const auto& f: r.delta.frames()) {
                mark(f.view(), 0);
            }
        }
        world.records.sweep();
        symbols.sweep();
        left_ = symbols.size() + world.records.size();
        sweep_at = 0;
    }
    size_t left_{};

    Expected<void> step()
    {
        if (!ok) {
            return make_error(ErrorCode::CONFLICT, "the circuit failed in an earlier step and cannot go on");
        }
        ok = false;
        for (const size_t r: std::exchange(reported, {})) {
            rels[r].delta.clear();
            rels[r].reported = false;
        }
        stats = {};
        run.rows = 0;
        done_rank.reset();
        LOGOS_TRY_VOID(take_edges());
        LOGOS_TRY_VOID(settle());
        while (!queue.empty()) {
            const size_t r = queue.begin()->second;
            queue.erase(queue.begin());
            rels[r].queued = false;
            LOGOS_TRY_VOID(take(r));
        }
        stats.rows = run.rows;
        sweep();
        ok = true;
        return {};
    }
};

Circuit::Circuit(std::vector<Relation> relations, const Options& options):
    impl_(std::make_unique<Impl>(std::move(relations), options))
{}
Circuit::Circuit(Circuit&&) noexcept = default;
Circuit& Circuit::operator=(Circuit&&) noexcept = default;
Circuit::~Circuit() noexcept = default;

flow::Symbols& Circuit::symbols() noexcept { return impl_->symbols; }
Records& Circuit::records() noexcept { return impl_->world.records; }
const StepStats& Circuit::stats() const noexcept { return impl_->stats; }
Expected<void> Circuit::step() { return impl_->step(); }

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
    return impl_->change_rule(rule, weight);
}

Expected<void> Circuit::change(size_t relation, std::span<const Word> row, int64_t weight)
{
    const bool there = relation < impl_->outside.size();
    if (!there || row.size() != impl_->rels[impl_->outside[relation]].is.kinds.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a fact of {} values for relation {}", row.size(),
                          there ? impl_->names[impl_->outside[relation]] : std::to_string(relation));
    }
    relation = impl_->outside[relation];
    impl_->wake(relation);
    return impl_->rels[relation].change.append(row, weight);
}

void Circuit::changes(size_t relation, const std::function<void(std::span<const Word>, int64_t)>& fn) const
{
    const auto& r = impl_->rels[impl_->outside[relation]];
    std::vector<Word> row(r.is.kinds.size());
    for (const auto& f: r.delta.frames()) {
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
    const auto& a = impl_->rels[impl_->outside[relation]].orders[0].rows;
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
        if (w) {
            fn(r);
        }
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

size_t Circuit::size(size_t relation) const { return set_size(impl_->rels[impl_->outside[relation]].orders[0].rows); }

TableSizes Circuit::sizes() const
{
    TableSizes s;
    for (const auto& p: impl_->patterns) {
        s.patterns += p->edges > 0;
        s.edges += p->edges;
        s.kids += p->kids.size();
    }
    for (const auto& a: impl_->tokens_) {
        s.tokens += present(a);
    }
    for (const auto& g: impl_->readings) {
        s.waiting += present(g.waiting);
    }
    for (size_t r = 0; r < impl_->rels.size(); r++) {
        s.facts += set_size(impl_->rels[r].orders[0].rows);
    }
    for (const auto& a: impl_->aggs) {
        s.groups += present(a.table);
    }
    return s;
}

}
