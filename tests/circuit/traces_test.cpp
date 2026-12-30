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

// Facts as values, traces and suppositions (docs/deem-traces-design.md, 6).

#include "seeds.hpp"
#include "stories.hpp"

#include "tell.hpp"

#include <functional>
#include <regex>

namespace {

struct Told {
    Machine m;

    explicit Told(const std::string& text) { give(text); }
    void give(const std::string& text, bool in = true)
    {
        const auto p = sql::parse_datalog(text, "t.dl", &m.declared());
        if (!p) FAIL(text << "\n" << p.error().message());
        if (auto d = m.declare(*p); !d) FAIL(text << "\n" << d.error().message());
        for (const auto& r: p->rules) {
            if (in) {
                if (auto a = m.add(r, "t.dl"); !a) FAIL(text << "\n" << a.error().message());
            }
            else if (auto a = m.remove(r, "t.dl"); !a) FAIL(text << "\n" << a.error().message());
        }
    }
    void step(int64_t time)
    {
        do {
            if (auto r = m.step(time); !r) FAIL(r.error().message());
        } while (m.waiting());
    }
    // As a program writes them.
    std::set<std::string> rows(const std::string& rel)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        std::set<std::string> out;
        m.rows(size_t(r), [&](auto row) {
            std::string s;
            for (size_t i = 0; i < row.size(); i++) {
                const auto& a = m.declared().rels[size_t(r)].attrs[i];
                s += (i ? ", " : "") + deem::circuit_text(m, m.declared(), a.record, a.kind, row[i], true);
            }
            REQUIRE(out.insert(std::move(s)).second);
        });
        return out;
    }
};

}

TEST_CASE("a fact is what was written (T1)", "[machine][facts]")
{
    static const std::vector<std::pair<std::string, std::function<std::string(Story&)>>> KINDS{
        {"number", [](Story& s) { return std::to_string(int64_t(s.dice(7)) - 3); }},
        {"float", [](Story& s) { return std::to_string(s.dice(9)) + (s.dice(2) ? ".5" : ""); }},
        {"unsigned", [](Story& s) { return std::to_string(s.dice(5)); }},
        {"symbol", [](Story& s) { return std::vector<std::string>{"\"\"", "\"a\"", "\"r0\"", "\"a \\\"b\\\" \\\\\"", "\"1\""}[s.dice(5)]; }},
        {"P", [](Story& s) { return s.dice(3) ? "[" + std::to_string(s.dice(3)) + ", \"x\"]" : "nil"; }},
        {"E", [](Story& s) { return s.dice(2) ? "$Yes" : "$No"; }},
        {"V", [](Story& s) { return s.dice(2) ? "$Some(" + std::to_string(s.dice(3)) + ")" : "$None"; }},
        {"fact", [](Story& s) { return s.dice(2) ? "fact q(" + std::to_string(s.dice(3)) + ")" : "fact !q(1)"; }},
    };
    size_t rows = 0, nested = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Story story(seed);
        std::string text = ".type P = [a: number, b: symbol]\n.type E = Yes {} | No {}\n.type V = Some {n: number} | None {}\n.decl q(x: number) state open\n"
                           ".decl kept(f: fact) state\n.decl again(f: fact) input\n.output again\n";
        std::vector<std::vector<size_t>> kinds;
        for (size_t r = 0; r < 3; r++) {
            std::string cols, vars;
            kinds.emplace_back();
            for (size_t i = 0, n = 1 + story.dice(4); i < n; i++) {
                kinds.back().push_back(story.dice(KINDS.size()));
                cols += (i ? ", " : "") + std::format("c{}: {}", i, KINDS[kinds.back().back()].first);
                vars += (i ? ", " : "") + std::format("x{}", i);
            }
            text += std::format(".decl r{0}({1}) input\n.decl out{0}({1})\n.output out{0}\n+kept(fact r{0}({2})) :- r{0}({2}).\nout{0}({2}) :- kept(fact r{0}({2})).\n", r, cols, vars);
            nested += std::ranges::count(kinds.back(), 7u);
        }
        INFO(text);
        Told k(text);
        std::map<size_t, std::set<std::string>> there;
        std::set<std::string> kept;
        for (int64_t step = 1; step < 5; step++) {
            for (size_t n = story.dice(6); n-- > 0;) {
                const size_t r = story.dice(3);
                std::string row;
                for (const size_t c: kinds[r]) row += (row.empty() ? "" : ", ") + KINDS[c].second(story);
                if (there[r].insert(row).second) k.give(std::format("r{}({}).", r, row));
            }
            // One goes, by its text.
            std::set<std::string> gone;
            if (!kept.empty() && story.dice(2)) {
                const std::string f = *std::next(kept.begin(), std::ptrdiff_t(story.dice(kept.size())));
                k.give("kept(" + f + ").", false);
            }
            k.step(step);
            // What it was made of is there still, so it comes back.
            kept.clear();
            for (size_t r = 0; r < 3; r++) {
                CHECK(k.rows("r" + std::to_string(r)) == there[r]);
                REQUIRE(k.rows("out" + std::to_string(r)) == there[r]);
                for (const auto& row: there[r]) kept.insert(std::format("fact r{}({})", r, row));
            }
            REQUIRE(k.rows("kept") == kept);
            rows += kept.size();
        }
        // Read as they are told, into another machine that has met no fact yet.
        std::string all;
        for (const auto& f: kept) all += "again(" + f + ").\n";
        k.give(all);
        k.step(9);
        REQUIRE(k.rows("again") == kept);
        Told other(std::regex_replace(text, std::regex("\n(\\+kept|out)[^\n]*:-[^\n]*"), ""));
        other.give(all);
        other.step(1);
        REQUIRE(other.rows("again") == kept);
    }
    CHECK(rows > 3000);
    CHECK(nested > 50);
}

TEST_CASE("a fact in a text that is read without the machine", "[machine][facts]")
{
    Told k(".decl r(x: number) input\n.decl kept(f: fact) state\n");
    // The reader does not know what `kept` has, and the machine says it.
    const auto p = read(".decl r(x: number) input\nkept([1]). kept(fact r(1)). kept(7).");
    CHECK(p.records.empty());
    const auto wrong = k.m.add(p.rules[0], "t.dl");
    REQUIRE_FALSE(wrong);
    CHECK(std::string(wrong.error().message()).contains("t.dl:2:6: a record where a fact is wanted: `fact r(..)`"));
    REQUIRE(k.m.add(p.rules[1], "t.dl"));
    REQUIRE_FALSE(k.m.add(p.rules[2], "t.dl"));
    CHECK(k.rows("kept") == std::set<std::string>{"fact r(1)"});
}

namespace {

struct Traced {
    std::map<std::string, std::pair<std::string, std::set<std::string>>> steps;     // by what: its rule's number, what it rests on
    std::map<std::string, std::set<std::pair<std::string, std::string>>> ends;
    bool operator==(const Traced&) const = default;
};

std::string text_of(Machine& m, size_t r, std::span<const Word> row, size_t i)
{
    const auto& a = m.declared().rels[r].attrs[i];
    return deem::circuit_text(m, m.declared(), a.record, a.kind, row[i], false);
}

// The answers of the last step, by what was asked of.
std::map<std::string, Traced> traced(Machine& m)
{
    std::map<std::string, Traced> out;
    const auto step = size_t(m.declared().find_rel("sys_step")), end = size_t(m.declared().find_rel("sys_end"));
    m.rows(step, [&](auto row) {
        auto& [rule, on] = out[text_of(m, step, row, 0)].steps[text_of(m, step, row, 1)];
        const std::string number = text_of(m, step, row, 2);
        REQUIRE((rule.empty() || rule == number));          // one derivation of each
        rule = number;
        on.insert(text_of(m, step, row, 3));
    });
    m.rows(end, [&](auto row) { out[text_of(m, end, row, 0)].ends[text_of(m, end, row, 1)].emplace(text_of(m, end, row, 2), text_of(m, end, row, 3)); });
    return out;
}

// All rows as facts, those that may be too.
std::set<std::string> all_facts(Machine& m)
{
    std::set<std::string> out;
    for (size_t r = 0; r < m.declared().rels.size(); r++) {
        std::string name = m.declared().rels[r].name;
        if (name.starts_with("may ")) name = name.substr(4);
        if (name.starts_with("not ")) name = "!" + name.substr(4);
        const auto put = [&](auto row) {
            std::string s = "fact " + name + "(";
            for (size_t i = 0; i < row.size(); i++) s += (i ? ", " : "") + deem::circuit_text(m, m.declared(), m.declared().rels[r].attrs[i].record, m.declared().rels[r].attrs[i].kind, row[i], true);
            out.insert(s + ")");
        };
        m.rows(r, put);
        if (m.has_sides(r)) m.gap(r, put);
    }
    return out;
}

std::string relation_of(const std::string& fact) { return fact.substr(5, fact.find('(') - 5); }

// Whether the rule gives `g` of the rows `on` and of no others; nothing, if it is of a kind that is not asked here.
std::optional<bool> gives(const Story& story, const std::string& text, size_t phase, const std::string& g, const std::set<std::string>& on, const std::set<std::string>& absent, int64_t time)
{
    const auto one_of = [&](std::initializer_list<const char*> words) { return std::ranges::any_of(words, [&](const char* w) { return text.contains(w); }); };
    if (one_of({"sys_", "may ", "gap "})) return {};
    const std::string head = relation_of(g);
    std::string decls = std::regex_replace(story.decls, std::regex("\\.budget[^\n]*\n"), "");
    const bool keyed = decls.contains("." "decl " + head + "(x: number, y: number) key");
    if (keyed && std::ranges::any_of(on, [&](const auto& h) { return h.starts_with("fact " + head + "("); })) return {};
    decls = std::regex_replace(decls, std::regex(" demand"), "");
    // The rows of all others stay, and by such rows nothing acts.
    decls = std::regex_replace(decls, std::regex(" action"), "");
    // Rows of the others are given, which one with a key does not take.
    for (const std::string d: {"d3", "d4"}) {
        if (d != head) decls = std::regex_replace(decls, std::regex("(decl " + d + "[^\n]*) key x"), "$1");
    }
    Machine m;
    REQUIRE(m.declare(read(decls)));
    const std::string in = ".phase " + story.phase(phase) + "\n";
    REQUIRE(m.add(read(decls + in + text).rules.back(), "t.dl"));
    const auto give = [&](const std::string& fact, bool there) {
        if (fact == "nil" || fact.starts_with("fact now(") || fact.contains("_") || fact.starts_with("fact sys_over")) return;
        const auto rule = read(decls + in + fact.substr(5) + ".").rules.back();     // a fact in it may be of any relation
        INFO(fact);
        if (!there) REQUIRE(m.remove(rule, "t.dl"));
        else if (const auto is = m.add(rule, "t.dl"); !is) FAIL(is.error().message());
    };
    if (one_of({" -"})) {
        for (const auto& h: absent) give(h, true);
        REQUIRE(m.step(time));
        for (const auto& h: absent) give(h, false);
    }
    else {
        REQUIRE(m.step(time));
    }
    for (const auto& h: on) {
        if (!absent.contains(h)) give(h, true);
    }
    REQUIRE(m.step(time));
    if (all_facts(m).contains(g)) return true;
    // An event for the next step.
    if (text.starts_with("+")) REQUIRE(m.step(time));
    return all_facts(m).contains(g);
}

}

TEST_CASE("a trace is true, has its ends where they are said to be, and more work finds more (T2, T3, T5)", "[machine][traces]")
{
    size_t asked = 0, truths = 0, others = 0, deep = 0;
    std::map<std::string, size_t> kinds;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Story story(seed, true);
        const bool full = seed % 2;                     // work enough for all, and nobody reads the answers
        Machine m, less;
        story.begin(m);
        story.begin(less);
        std::string log = story.decls;
        std::set<std::string> given, wrote, before;
        std::map<uint64_t, std::pair<std::string, size_t>> rules;
        std::map<std::string, Traced> of_less;
        std::set<std::string> now;
        int64_t time = 0, then = 0;
        for (int i = 0; i < 9; i++) {
            Given g = story.some(time, i == 0);
            for (int more = i ? 0 : 2; more-- > 0;) std::ranges::move(story.some(time, true).rules, std::back_inserter(g.rules));
            // Of rows that the last step left, those of rules first.
            std::vector<std::string> made(now.begin(), now.end());
            std::erase_if(made, [&](const auto& f) { return !(f.starts_with("fact d") || f.starts_with("fact g(") || f.starts_with("fact h(") || f.starts_with("fact s(")); });
            for (int asks = 0; asks < 4 && !made.empty(); asks++) g.rules.emplace_back(std::format("\nsys_trace({}, {}).", story.dice.of(made), full ? 1000 : 3), 1);
            if (full) {
                std::erase_if(g.rules, [](const auto& r) { return r.first.contains("sys_end(") || r.first.contains("sys_step("); });
                for (auto& [text, w]: g.rules) text = std::regex_replace(text, std::regex("(sys_trace.*), \\d+\\) :-"), "$1, 1000) :-");
            }
            Given small = g;
            for (auto& [text, w]: small.rules) text = std::regex_replace(text, std::regex(", 1000\\)( :-|\\.)"), ", 6)$1");
            give(m, g);
            give(less, small);
            for (const auto& [text, w]: g.rules) {
                log += (w > 0 ? "+ " : "- ") + text + "\n";
                if (const size_t at = text.find('\n') + 1; text[at] == '+') wrote.insert(text.substr(at + 1, text.find('(') - at - 1));
            }
            for (const auto& [rel, row, w]: g.facts) {
                log += std::format("{}{}({}, {}). ", w > 0 ? "" : "-", rel, row[0], row[1]);
                const std::string fact = std::format("({}, {})", row[0], row[1]);
                if (w > 0) given.insert("fact " + (rel == "not o" ? std::string("!o") : rel) + fact);
            }
            time = g.time;
            log += std::format("@{}\n", time);
            INFO(log);
            REQUIRE(m.step(time));
            REQUIRE(less.step(time));
            const auto answers = traced(m);
            const auto lesser = traced(less);
            for (const auto& [f, t]: answers) {
                INFO("of " << f);
                asked++;
                std::string tree;
                for (const auto& [what, by]: t.steps) {
                    tree += what + " by " + by.first + ":";
                    for (const auto& h: by.second) tree += " " + h;
                    tree += "\n";
                }
                for (const auto& [what, all]: t.ends) {
                    for (const auto& [kind, place]: all) tree += what + " " + kind + " " + place + "\n";
                }
                INFO(tree);
                std::set<std::string> absent;
                for (const auto& [what, all]: t.ends) {
                    for (const auto& [kind, place]: all) {
                        if (kind == "absent") absent.insert(what);
                    }
                }
                // All of it is reached, each leaf has an end, and nothing rests on itself.
                std::set<std::string> seen, open;
                const std::function<void(const std::string&, size_t)> down = [&](const std::string& what, size_t depth) {
                    INFO(what);
                    REQUIRE_FALSE(open.contains(what));
                    if (what == "nil" || !seen.insert(what).second) return;
                    deep = std::max(deep, depth);
                    open.insert(what);
                    const auto by = t.steps.find(what);
                    REQUIRE((by != t.steps.end() || t.ends.contains(what)));
                    if (by != t.steps.end()) {
                        for (const auto& h: by->second.second) down(h, depth + 1);
                    }
                    open.erase(what);
                };
                down(f, 0);
                for (const auto& [what, by]: t.steps) REQUIRE(seen.contains(what));
                for (const auto& [what, all]: t.ends) REQUIRE(seen.contains(what));
                // Each step by its rule.
                for (const auto& [what, by]: t.steps) {
                    const auto rule = rules.find(std::stoull(by.first));
                    REQUIRE(rule != rules.end());
                    INFO(what << " by " << rule->second.first);
                    const bool part = t.ends.contains(what);         // not all of an aggregate
                    if (part) continue;
                    const auto is = gives(story, rule->second.first, rule->second.second, what, by.second, absent, then);
                    truths += is.value_or(false);
                    others += !is;
                    REQUIRE(is.value_or(true));
                }
                for (const auto& [what, all]: t.ends) {
                    const std::string rel = relation_of(what);
                    for (const auto& [kind, place]: all) {
                        INFO(what << " " << kind << " " << place);
                        kinds[kind + " " + place]++;
                        const bool sys = rel.starts_with("sys_") && rel != "sys_over", from_rules = wrote.contains(rel);
                        if (kind == "given") {
                            REQUIRE((sys || rel == "now" || rel == "sys_over" || given.contains(what)));
                            REQUIRE(place == (sys ? "self" : "world"));
                        }
                        else if (kind == "lost") {
                            REQUIRE((from_rules || story.decls.contains(".budget")));
                            const bool outside = std::ranges::any_of(given, [&](const auto& x) { return x.starts_with("fact " + rel + "("); });
                            if (from_rules) REQUIRE((place == "self" || (place == "unseen" && outside)));
                        }
                        else if (kind == "moved") {
                            const std::string by = rules.at(std::stoull(t.steps.at(what).first)).first;
                            REQUIRE((by.contains("!") || by.contains(" -")));
                        }
                        else if (kind == "cost") {
                            REQUIRE((!full || story.decls.contains(".budget")));
                        }
                        else {
                            REQUIRE(kind == "absent");
                            if (rel[0] == 'd' || rel == "g" || rel == "h") {
                                std::string like = std::regex_replace(what, std::regex("([().])"), "\\$1");
                                like = std::regex_replace(like, std::regex("\\b_\\b"), "[^,)]*");
                                if (!story.open) REQUIRE(std::ranges::none_of(now, [&](const auto& x) { return std::regex_match(x, std::regex(like)); }));
                            }
                        }
                    }
                }
                // With less work.
                if (full) {
                    REQUIRE(lesser.contains(f));
                    for (const auto& [what, by]: lesser.at(f).steps) {
                        REQUIRE(t.steps.contains(what));
                        REQUIRE(t.steps.at(what).first == by.first);
                        REQUIRE(std::ranges::includes(t.steps.at(what).second, by.second));
                    }
                }
            }
            now = all_facts(m);
            then = time;
            rules.clear();
            for (const uint64_t n: m.numbers(0)) {
                const auto told = m.rule(n);
                rules[n] = {told->text, told->phase};
            }
        }
    }
    std::string count;
    for (const auto& [k, n]: kinds) count += std::format("{} {}, ", k, n);
    INFO(asked << " asked, " << truths << " steps true, " << others << " not asked of, " << deep << " deep; " << count);
    CHECK(asked > 1000);
    CHECK(truths > 1000);
    CHECK(truths > others);
    CHECK(deep > 4);
    for (const char* const k: {"given world", "given self", "lost self", "lost unseen", "absent world", "absent self", "absent unseen", "cost world", "cost self", "cost unseen", "moved self"}) {
        INFO(k);
        CHECK(kinds[k] > 0);
    }
    lent().reset();
}

TEST_CASE("a trace looks at so many rows for a fact, and no further", "[machine][traces]")
{
    Machine m;
    const std::string decls = ".decl r(x: number) input\n.decl e(x: number) event\n.decl few(x: number)\n.decl many(x: number)\n.output few\n" + std::string(Story::ASKS);
    REQUIRE(m.declare(read(decls)));
    lent() = read(decls);
    const auto add = [&](const char* text) {
        if (const auto is = m.add(read(text).rules[0], "t.dl"); !is) FAIL(is.error().message());
    };
    add("few(x) :- r(x), x < 3.");
    add("many(y) :- r(x), e(y), 99998 < x.");
    add("+sys_trace(fact many(y), 1000) :- e(y), many(y).");
    add("+sys_trace(fact few(1), 1000) :- e(1).");
    const auto row = [&](const char* rel, int64_t x) {
        const Word w[] = {flow::word_of_int(x)};
        REQUIRE(m.change(size_t(m.declared().find_rel(rel)), w, 1));
    };
    for (int64_t x = 0; x < 100'000; x++) row("r", x);
    row("e", 1);
    REQUIRE(m.step(1));
    REQUIRE(m.step(1));
    auto is = traced(m);
    CHECK(is["fact few(1)"].ends == std::map<std::string, std::set<std::pair<std::string, std::string>>>{{"fact r(1)", {{"given", "world"}}}});
    // The event is met first, and the rows of r are one too many with it: whether another rule gives the row is not known.
    CHECK(is["fact many(1)"].ends == std::map<std::string, std::set<std::pair<std::string, std::string>>>{{"fact many(1)", {{"cost", "world"}}}});
    const Word one[] = {flow::word_of_int(0)};
    REQUIRE(m.change(size_t(m.declared().find_rel("r")), one, -1));
    row("e", 2);
    REQUIRE(m.step(2));
    REQUIRE(m.step(2));
    is = traced(m);
    CHECK(is["fact many(2)"].steps.at("fact many(2)").second == std::set<std::string>{"fact e(2)", "fact r(99999)"});
    lent().reset();
}
