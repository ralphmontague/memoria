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
        size_t rank{};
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
            is(p), held(pool, 2 + p.width), new_edges(pool, 2 + p.consts), new_kids(pool, 1), passing(pool, 2 + p.width)
        {}

        Pattern is;
        size_t reading{}, order{};
        uint64_t edges{};
        Places wait;                    // of (pattern, b, values), a waiting row's columns
        Rows held;                      // without a key: (pattern, b, values)
        Rows new_edges;                 // b, constants, b'
        std::map<uint64_t, uint64_t> kids;   // b: its edges of this pattern
        Rows new_kids;                  // b
        NodePtr to_wait, kid_tokens, kid_wait;
        NodePtr met, met_net;           // what a join by the key gave: to (pattern, b, constants, values)
        NodePtr facts, facts_net, facts_tokens, held_net, held_facts, held_out;       // without a key
        NodePtr edge_tokens, edge_facts, edge_out;                                    // an edge that comes or goes
        NodePtr token_net, token_out;   // a test, a let, a head
        std::optional<Function> function;               // in place of token_out, where words do not do
        Rows passing;                   // an absence's tokens (pattern, b, values): on, unless a fact is there
        NodePtr pass_net, pass_edges;
    };

    struct Edge {
        uint64_t to;
        uint64_t rules;
    };

    explicit Impl(std::vector<Relation> relations): run(pool)
    {
        for (auto& r: relations) {
            add_relation(std::move(r));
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

    Pool pool;
    Runner run;
    World world;
    flow::Symbols& symbols{world.symbols};
    size_t sweep_at{};                              // no sweep below so many symbols and records
    std::vector<std::string> names;
    std::vector<Rel> rels;
    std::vector<std::map<size_t, uint64_t>> uses;   // for each relation: those its rules read, and how many times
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
    std::vector<Arrangement> net_, net_by_consts_;  // by the constants: (pattern, b, c.., b'), (pattern, c.., b, b')
    std::optional<Arrangement> kids_;               // b, pattern

    std::set<std::pair<size_t, size_t>> queue;      // (rank, relation)
    std::optional<size_t> done_rank;                // of the last turn: relations up to it are as they should be
    bool ranks_old{};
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
        const size_t id = patterns.size(), w = p.width, m = p.consts;
        patterns.push_back(std::make_unique<Pat>(p, pool));
        Pat& t = *patterns.back();
        if (!p.reads()) {
            // From the net: b', the values, the constants.
            const size_t columns = 1 + w + m;
            if (p.kind != Pattern::head) {
                Places out = range(0, 1 + w);
                std::optional<uint32_t> keep;
                if (p.kind == Pattern::let) {
                    out.push_back(p.result);
                }
                else {
                    keep = p.result;
                }
                if (const auto ops = as_select(p.code)) {
                    LOGOS_TRY_VOID(Runner::describe(t.token_out, flow::describe_select(columns, {}, *ops, keep, out)));
                }
                else {
                    t.function.emplace(columns, p.code, keep, std::move(out));
                }
                return id;
            }
            Places out;
            for (const auto& c: p.columns) {
                out.push_back(uint32_t(c.kind == Column::key ? 1 + c.at : 1 + w + c.at));
            }
            LOGOS_TRY_VOID(Runner::describe(t.token_out, flow::describe_select(columns, {}, {}, {}, out)));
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
            // A token joined with the facts: b', values, the relation's columns after the constants.
            Places where(n);
            for (uint32_t i = 0; i < n; i++) {
                const uint32_t c = r.orders[t.order].columns[i];
                where[c] = uint32_t(1 + w + i - m);     // a constant's is not asked for
            }
            Equal same;
            Places result = range(0, 1 + w);
            fresh.clear();
            fact_columns(where, same, fresh);
            add(result, fresh);
            LOGOS_TRY_VOID(Runner::describe(t.held_out, describe_equal(1 + w + n - m, same, result)));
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
            readings.push_back(Reading{p.relation, key, w, t.order, table(2 + w), Rows(pool, 2 + w), {}, {}});
            r.readings.push_back(t.reading);
        }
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
            // An edge's: (b', values, constants, the relation's columns after the key).
            Places where = places_of_facts(0, uint32_t(1 + w + m));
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
            LOGOS_TRY_VOID(Runner::describe(t.edge_out, describe_equal(1 + w + m + n - k, equal, out)));
        }
        return id;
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

    size_t add_relation(Relation is)
    {
        const size_t n = is.kinds.size();
        names.push_back(is.name);
        rels.push_back(Rel{std::move(is), {}, table(n), Rows(pool, n), Rows(pool, n), {}, {}, {}, {}, {}, {}, rels.size(), false, false});
        rels.back().orders.push_back(Order{range(0, n), table(n), {}});
        uses.resize(rels.size());
        return rels.size() - 1;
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
        LOGOS_TRY_VOID(change_steps(steps, id, weight));
        return id;
    }

    // Counts that a relation's rules read another.
    void count_use(size_t relation, size_t read, int weight)
    {
        auto& reads = uses[relation];
        uint64_t& n = reads[read];
        n = uint64_t(int64_t(n) + weight);
        if (n == 0) {
            reads.erase(read);
        }
        ranks_old = ranks_old || (weight > 0 && rels[read].rank >= rels[relation].rank);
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
            rule.body[0].atom.rel_id = int(k);
            rule.head.rel_id = int(m);
            aggs.push_back(Agg{a, std::move(rule), k, m, v, table(a->adds() ? g + 1 : columns), Rows(pool, columns),
                               Rows(pool, g), {}, {}, {}, {}});
            rels[k].asked_by.push_back(id);
            rels[m].found_for = id;
            rels[v].values_of = id;
        }
        const ee::Rule rule = aggs[id].rule;
        LOGOS_TRY_VOID(change_rule(rule, weight));
        count_use(aggs[id].values, aggs[id].asked, weight);
        count_use(aggs[id].values, aggs[id].found, weight);
        return id;
    }

    Expected<void> change_rule(const ee::Rule& rule, int weight)
    {
        LOGOS_TRY(auto steps, plan(rule, symbols));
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
        return change_steps(steps, size_t(rule.head.rel_id), weight);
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

    Expected<void> change_steps(std::span<const PlanStep> steps, size_t relation, int weight)
    {
        uint64_t b = 0;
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
        return {};
    }

    // A relation's rank is above those of the relations its rules read.
    Expected<void> rank()
    {
        if (!ranks_old) {
            return {};
        }
        std::vector<uint8_t> state(rels.size());
        std::vector<size_t> path;
        size_t next = 0;
        std::vector<size_t> ranks(rels.size());
        std::function<Expected<void>(size_t)> visit = [&](size_t r) -> Expected<void> {
            if (state[r] == 2) {
                return {};
            }
            path.push_back(r);
            if (state[r] == 1) {
                std::string circle;
                for (auto i = std::ranges::find(path, r); i != path.end(); ++i) {
                    circle += (circle.empty() ? "" : " <- ") + names[*i];
                }
                return make_error(ErrorCode::UNSUPPORTED, "a recursion, which the circuit does not have yet: {}", circle);
            }
            state[r] = 1;
            for (const auto& [read, n]: uses[r]) {
                LOGOS_TRY_VOID(visit(read));
            }
            path.pop_back();
            state[r] = 2;
            ranks[r] = next++;
            return {};
        };
        for (size_t r = 0; r < rels.size(); r++) {
            LOGOS_TRY_VOID(visit(r));
        }
        queue.clear();
        for (size_t r = 0; r < rels.size(); r++) {
            rels[r].rank = ranks[r];
            if (rels[r].queued) {
                queue.emplace(ranks[r], r);
            }
        }
        ranks_old = false;
        return {};
    }

    // ---- A step

    void wake(size_t relation)
    {
        Rel& r = rels[relation];
        if (!r.queued) {
            r.queued = true;
            queue.emplace(r.rank, relation);
        }
    }

    bool complete(size_t relation) const { return done_rank && rels[relation].rank <= *done_rank; }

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

    // Where a fact is there, an absence's token is taken back.
    static void sign(const Pat& p, Rows& tokens) noexcept
    {
        if (p.is.kind == Pattern::absent) {
            tokens.negate();
        }
    }

    // The tokens of an absence whose relation is complete go on; `sign` takes some of them back.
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

    // Tokens and facts that met by the key: (pattern, b, key, others, the facts' other columns).
    Expected<void> meet(Rows met)
    {
        LOGOS_TRY(auto sorted, run.sort(std::move(met)));
        return each_pattern(sorted, [&](size_t id, const Rows& part) -> Expected<void> {
            Pat& p = *patterns[id];
            const size_t w = p.is.width, m = p.is.consts, to = w + p.is.fresh;
            LOGOS_TRY(auto rows, run.select(p.met, part));
            LOGOS_TRY(auto s, run.sort(std::move(rows)));
            // (pattern, b, constants, values) with the net's (pattern, b, constants, b').
            Places out{uint32_t(2 + m + to + 2 + m)};
            add(out, range(2 + m, 2 + m + to));
            LOGOS_TRY(auto t, run.join(p.met_net, s, net(m), 2 + m, out));
            sign(p, t);
            fresh_tokens(to).take(std::move(t));
            return {};
        });
    }

    // The tokens held for a reading, its relation complete.
    Expected<void> take_held(Reading& g)
    {
        if (g.held.empty()) {
            return {};
        }
        LOGOS_TRY(auto held, run.sort(std::exchange(g.held, Rows(pool, 2 + g.width))));
        const size_t k = g.key.size(), n = rels[g.relation].is.kinds.size();
        Places out{uint32_t(k), uint32_t(k + 1)};
        add(out, range(0, k));
        add(out, range(k + 2, 2 + g.width));
        add(out, range(2 + g.width + k, 2 + g.width + n));
        LOGOS_TRY(auto met, run.join(g.tokens, held, rels[g.relation].orders[g.order].rows, k, out));
        LOGOS_TRY_VOID(add_to(g.waiting, held));
        return meet(std::move(met));
    }

    // The tokens held for a pattern without a key, with the relation as it is now.
    Expected<void> take_held(Pat& p)
    {
        if (p.held.empty()) {
            return {};
        }
        const size_t w = p.is.width, m = p.is.consts, n = p.is.columns.size();
        LOGOS_TRY(auto held, run.sort(std::exchange(p.held, Rows(pool, 2 + w))));
        // With the net: constants, b', values.
        Places out = range(2 + w + 2, 2 + w + 3 + m);
        add(out, range(2, 2 + w));
        LOGOS_TRY(auto rows, run.join(p.held_net, held, net(m), 2, out));
        return with_facts(p, p.held_facts, std::move(rows), w, m, n);
    }

    // (constants, b', values) with the facts of a pattern without a key.
    Expected<void> with_facts(Pat& p, NodePtr& join, Rows rows, size_t w, size_t m, size_t n)
    {
        LOGOS_TRY(auto s, run.sort(std::move(rows)));
        Places out = range(m, m + 1 + w);
        add(out, range(m + 1 + w + m, m + 1 + w + n));
        LOGOS_TRY(auto met, run.join(join, s, rels[p.is.relation].orders[p.order].rows, m, out));
        if (!met.empty()) {
            LOGOS_TRY(auto t, run.select(p.held_out, met));
            sign(p, t);
            fresh_tokens(w + p.is.fresh).take(std::move(t));
        }
        return {};
    }

    // What a test, a let or a head makes of (b', values, constants).
    Expected<void> decide(Pat& p, Rows rows)
    {
        if (rows.empty()) {
            return {};
        }
        LOGOS_TRY(auto r, p.function ? p.function->run(rows, world, pool) : run.select(p.token_out, rows));
        if (p.is.kind != Pattern::head) {
            fresh_tokens(p.is.width + p.is.fresh).take(std::move(r));
        }
        else if (!r.empty()) {
            rels[p.is.relation].change.take(std::move(r));
            wake(p.is.relation);
        }
        return {};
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
        const size_t w = p.is.width, m = p.is.consts;
        if (!p.is.reads()) {
            Places out{uint32_t(2 + w + 2 + m)};
            add(out, range(2, 2 + w));
            add(out, range(2 + w + 2, 2 + w + 2 + m));
            LOGOS_TRY(auto rows, run.join(p.token_net, part, net(m), 2, out));
            return decide(p, std::move(rows));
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
            const size_t w = p.is.width, m = p.is.consts, n = p.is.columns.size();
            LOGOS_TRY(auto kid_rows, run.sort(std::exchange(p.new_kids, Rows(pool, 1))));
            LOGOS_TRY(auto rows, run.sort(std::exchange(p.new_edges, Rows(pool, 2 + m))));
            // (b, constants, b') with the tokens (b, values).
            const Places consts = range(1, 1 + m), values = range(2 + m + 1, 2 + m + 1 + w), to{uint32_t(1 + m)};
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
                LOGOS_TRY(auto t, run.join(p.edge_tokens, rows, tokens(w), 1, out));
                LOGOS_TRY_VOID(decide(p, std::move(t)));
            }
            else if (p.is.key_columns() == 0) {
                Places out = consts;
                add(out, to);
                add(out, values);
                LOGOS_TRY(auto t, run.join(p.edge_tokens, rows, tokens(w), 1, out));
                LOGOS_TRY_VOID(with_facts(p, p.edge_facts, std::move(t), w, m, n));
            }
            else {
                Reading& g = readings[p.reading];
                const size_t k = g.key.size();
                Places out;
                for (uint32_t c: g.key) {
                    out.push_back(values[p.is.columns[c].at]);
                }
                add(out, to);
                add(out, values);
                add(out, consts);
                LOGOS_TRY(auto t, run.join(p.edge_tokens, rows, tokens(w), 1, out));
                LOGOS_TRY(auto s, run.sort(std::move(t)));
                const size_t left = k + 1 + w + m;
                Places met = range(k, left);
                add(met, range(left + k, left + n));
                LOGOS_TRY(auto f, run.join(p.edge_facts, s, rels[g.relation].orders[g.order].rows, k, met));
                if (!f.empty()) {
                    LOGOS_TRY(auto r, run.select(p.edge_out, f));
                    sign(p, r);
                    fresh_tokens(w + p.is.fresh).take(std::move(r));
                }
                // The tokens of a first or last edge begin or cease to wait.
                Places kid{0};
                add(kid, range(2, 2 + w));
                LOGOS_TRY(auto waits, run.join(p.kid_tokens, kid_rows, tokens(w), 1, kid));
                if (!waits.empty()) {
                    LOGOS_TRY(auto r, run.select(p.kid_wait, waits));
                    LOGOS_TRY(auto sorted, run.sort(std::move(r)));
                    LOGOS_TRY_VOID(add_to(g.waiting, sorted));
                }
            }
            // The tables of the net.
            Rows by_b(pool, 3 + m), by_consts(pool, 3 + m), new_kids(pool, 2);
            std::vector<Word> row(3 + m);
            for (const auto& f: rows.frames()) {
                const BatchView v = f.view();
                for (size_t i = 0; i < v.rows(); i++) {
                    row[0] = id;
                    row[1] = v.column(0)[i];
                    for (size_t c = 0; c <= m; c++) {
                        row[2 + c] = v.column(1 + c)[i];
                    }
                    LOGOS_TRY_VOID(by_b.append(row, v.weights()[i]));
                    if (p.is.reads() && p.is.key_columns() == 0) {
                        std::rotate(row.begin() + 1, row.begin() + 2, row.begin() + ptrdiff_t(2 + m));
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
            LOGOS_TRY_VOID(add_to(net(m), a));
            LOGOS_TRY(auto b, run.sort(std::move(by_consts)));
            LOGOS_TRY_VOID(add_to(net_by_consts(m), b));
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
            done_rank = r.rank;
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
                Places out{uint32_t(n + k), uint32_t(n + k + 1)};
                add(out, range(0, k));
                add(out, range(n + k + 2, n + 2 + g.width));
                add(out, range(k, n));
                LOGOS_TRY(auto met, run.join(g.facts, g.order ? ordered[g.order] : delta, g.waiting, k, out));
                LOGOS_TRY_VOID(meet(std::move(met)));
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
            const size_t w = p.is.width, m = p.is.consts, fresh = p.is.fresh;
            LOGOS_TRY(auto facts, run.select(p.facts, delta));
            LOGOS_TRY(auto s, run.sort(std::move(facts)));
            const auto left = uint32_t(1 + m + fresh);
            Places out{uint32_t(left + 1 + m), uint32_t(left + 2 + m)};
            add(out, range(1 + m, left));
            LOGOS_TRY(auto hit, run.join(p.facts_net, s, net_by_consts(m), 1 + m, out));
            LOGOS_TRY(auto by_b, run.sort(std::move(hit)));
            // (b, b', new values) with the tokens (b, values).
            const auto l = uint32_t(2 + fresh);
            Places token{1};
            add(token, range(l + 1, l + 1 + w));
            add(token, range(2, 2 + fresh));
            LOGOS_TRY(auto t, run.join(p.facts_tokens, by_b, tokens(w), 1, token));
            sign(p, t);
            fresh_tokens(w + fresh).take(std::move(t));
        }
        for (size_t i = 0; i < ordered.size(); i++) {
            LOGOS_TRY_VOID(add_to(r.orders[i].rows, i ? ordered[i] : delta));
        }
        for (const size_t id: r.absences) {
            LOGOS_TRY_VOID(pass(*patterns[id]));
        }
        done_rank = r.rank;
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
        r.delta = std::move(delta);
        r.reported = true;
        reported.push_back(relation);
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
        LOGOS_TRY_VOID(rank());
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

Circuit::Circuit(std::vector<Relation> relations): impl_(std::make_unique<Impl>(std::move(relations))) {}
Circuit::Circuit(Circuit&&) noexcept = default;
Circuit& Circuit::operator=(Circuit&&) noexcept = default;
Circuit::~Circuit() noexcept = default;

flow::Symbols& Circuit::symbols() noexcept { return impl_->symbols; }
Records& Circuit::records() noexcept { return impl_->world.records; }
const StepStats& Circuit::stats() const noexcept { return impl_->stats; }
Expected<void> Circuit::step() { return impl_->step(); }

Expected<void> Circuit::change_rule(const ee::Rule& rule, int weight)
{
    if (weight != 1 && weight != -1) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a rule's change is +1 or -1, not {}", weight);
    }
    return impl_->change_rule(rule, weight);
}

Expected<void> Circuit::change(size_t relation, std::span<const Word> row, int64_t weight)
{
    if (relation >= impl_->rels.size() || row.size() != impl_->rels[relation].is.kinds.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a fact of {} values for relation {}", row.size(),
                          relation < impl_->rels.size() ? impl_->names[relation] : std::to_string(relation));
    }
    impl_->wake(relation);
    return impl_->rels[relation].change.append(row, weight);
}

void Circuit::changes(size_t relation, const std::function<void(std::span<const Word>, int64_t)>& fn) const
{
    std::vector<Word> row(impl_->rels[relation].is.kinds.size());
    for (const auto& f: impl_->rels[relation].delta.frames()) {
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
    const auto& a = impl_->rels[relation].orders[0].rows;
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

size_t Circuit::size(size_t relation) const
{
    // A set's weights are 1 and the changes of it 1 and -1: their sum is its size.
    int64_t n = 0;
    for (const auto& run: impl_->rels[relation].orders[0].rows.runs()) {
        n += std::accumulate(run.rows.weights(), run.rows.weights() + run.rows.rows(), int64_t{0});
    }
    return size_t(n);
}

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
        s.facts += size(r);
    }
    for (const auto& a: impl_->aggs) {
        s.groups += present(a.table);
    }
    return s;
}

}
