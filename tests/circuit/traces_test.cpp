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

// All rows as facts, those that may be too, or what is so alone.
std::set<std::string> all_facts(Machine& m, bool sides = true)
{
    std::set<std::string> out;
    for (size_t r = 0; r < m.declared().rels.size(); r++) {
        std::string name = m.declared().rels[r].name;
        if (ee::is_dates(name)) continue;
        if (name.starts_with("may ")) name = name.substr(4);
        if (name.starts_with("not ")) name = "!" + name.substr(4);
        const auto put = [&](auto row) {
            std::string s = "fact " + name + "(";
            for (size_t i = 0; i < row.size(); i++) s += (i ? ", " : "") + deem::circuit_text(m, m.declared(), m.declared().rels[r].attrs[i].record, m.declared().rels[r].attrs[i].kind, row[i], true);
            out.insert(s + ")");
        };
        m.rows(r, put);
        if (sides && m.has_sides(r)) m.gap(r, put);
    }
    return out;
}

// The dates of a story's states, by what there was before a step and after it.
struct Dates {
    Machine& m;
    std::vector<std::string> of;
    std::map<std::string, std::map<Row, std::pair<int64_t, std::string>>> dates{}, before{};       // as the last step began; and what it left
    std::map<std::string, Set> after{};
    int64_t last = 0;
    size_t rows = 0, own = 0, kept = 0, anew = 0;

    Dates(Machine& m, const Story& s): m(m), of(!s.dated ? std::vector<std::string>{} : s.open ? std::vector<std::string>{"s", "o"} : std::vector<std::string>{"s"})
    {
        for (const auto& r: of) after[r] = rows_of(m, r);
        for (const auto& r: of) REQUIRE(after[r].empty());
    }
    // Before a step at `time`, when all is given to it.
    void begin(int64_t time)
    {
        for (const auto& r: of) {
            auto& d = dates[r];
            auto was = std::exchange(d, {});
            for (const Row& row: rows_of(m, r)) {
                const auto at = was.find(row);
                kept += at != was.end();
                const bool by_rule = after[r].contains(row);
                d[row] = at != was.end() ? at->second : by_rule ? std::pair(last, std::string("self")) : std::pair(time, std::string("world"));
                own += d[row].second == "self";
                rows++;
            }
        }
    }
    void end(int64_t time)
    {
        for (const auto& r: of) {
            INFO("dates of " << r);
            std::map<Row, std::pair<int64_t, std::string>> is;
            const auto rel = size_t(m.declared().find_rel("dated " + r));
            m.rows(rel, [&](auto row) {
                REQUIRE(is.try_emplace(Row{flow::int_of_word(row[0]), flow::int_of_word(row[1])}, flow::int_of_word(row[2]), std::string(m.symbols().text(row[3]))).second);
            });
            const auto text = [](const auto& all) {
                std::string s;
                for (const auto& [row, by]: all) s += std::format("{} {} {} {}; ", row[0], row[1], by.first, by.second);
                return s;
            };
            REQUIRE(text(is) == text(dates[r]));
            after[r] = rows_of(m, r);
        }
        last = time;
    }
    // Of a fact that the last step began with.
    std::optional<std::string> who(const std::string& fact) const
    {
        for (const auto& [r, d]: dates) {
            for (const auto& [row, by]: d) {
                if (fact == std::format("fact {}({}, {})", r, row[0], row[1])) return by.second;
            }
        }
        return {};
    }
};

std::string relation_of(const std::string& fact) { return fact.substr(5, fact.find('(') - 5); }

// Whether a fact is one of those that `like` says, with `_` for any cell.
bool is_like(const std::string& fact, const std::string& like)
{
    std::string re = std::regex_replace(like, std::regex("([().])"), "\\$1");
    re = std::regex_replace(re, std::regex("\\b_\\b"), "[^,)]*");
    return std::regex_match(fact, std::regex(re));
}

// Whether the rule gives `g` of the rows `on` and of no others; nothing, if it is of a kind that is not asked here.
std::optional<bool> gives(const Story& story, const std::string& text, size_t phase, const std::string& g, const std::set<std::string>& on, const std::set<std::string>& absent, int64_t time)
{
    const auto one_of = [&](std::initializer_list<const char*> words) { return std::ranges::any_of(words, [&](const char* w) { return text.contains(w); }); };
    if (one_of({"sys_", "may ", "gap ", "dated "})) return {};
    // By one side: what is not known to be so, and what may be. An open state has sides, and all that a cut recursion leaves unfinished.
    if (story.open || story.decls.contains(".budget")) {
        for (const auto& no: on) {
            if (absent.contains(no) && std::ranges::any_of(on, [&](const auto& h) { return !absent.contains(h) && is_like(h, no); })) return {};
        }
    }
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
    bool lasting = false;
    const auto give = [&](const std::string& fact, bool there) {
        if (fact == "nil" || fact.starts_with("fact now(") || fact.contains("_") || fact.starts_with("fact sys_over")) return;
        const auto rule = read(decls + in + fact.substr(5) + ".").rules.back();     // a fact in it may be of any relation
        INFO(fact);
        if (!there) REQUIRE(m.remove(rule, "t.dl"));
        else if (const auto is = m.add(rule, "t.dl"); !is) {
            // An event that rests on a derived row alone: the row came of an event, and here it would stay.
            if (!std::string(is.error().message()).contains("has rows that stay from step to step")) FAIL(is.error().message());
            lasting = true;
        }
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
    if (lasting) return {};
    REQUIRE(m.step(time));
    if (all_facts(m).contains(g)) return true;
    // An event for the next step.
    if (text.starts_with("+")) REQUIRE(m.step(time));
    return all_facts(m).contains(g);
}

}

TEST_CASE("a trace is true, has its ends where they are said to be, and more work finds more (T2, T3, T5)", "[machine][traces]")
{
    size_t asked = 0, truths = 0, others = 0, deep = 0, told_by = 0, by_text = 0;
    std::map<std::string, size_t> kinds;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Story story(seed, true);
        story.programmed = story.programmed || seed % 4 == 3;
        const bool full = seed % 2;                     // work enough for all, and nobody reads the answers
        Machine m, less;
        story.begin(m);
        story.begin(less);
        std::string log = story.decls;
        std::set<std::string> given, wrote, before, writers;    // writers: what the rules of the last step wish
        std::map<uint64_t, std::pair<std::string, size_t>> rules;
        std::map<uint64_t, std::string> text_of_rule;           // the name of the text that it came with
        std::map<std::string, std::string> texts_then;          // those in force in the step that is told of
        std::map<std::string, Traced> of_less;
        std::set<std::string> now, sure;
        Dates dates(m, story);
        int64_t time = 0, then = 0;
        for (int i = 0; i < 9; i++) {
            Given g = story.some(time, i == 0);
            for (int more = i ? 0 : 2; more-- > 0;) std::ranges::move(story.some(time, true).rules, std::back_inserter(g.rules));
            if (story.open && i == 0) {
                for (const char* const text: {"may o(x, y) :- i(x, y).", "d0(x, y) :- i(x, y), !o(x, y).", "d1(x, y) :- o(x, y), i(x, _)."}) {
                    g.rules.emplace_back(".phase " + story.phase(0) + "\n" + text, 1);
                }
            }
            if (story.programmed && i % 3 == 0) {
                const std::string d = story.demand ? "d0" : "d", phase = ".phase " + story.phase(0) + "\n";
                const std::string one = phase + d + "(x, y) :- s(x, y), i(_, x).\n", two = one + phase + "+s(y, x) :- " + d + "(x, y), e(x, _).\n" + phase + d + "(x, x) :- e(x, _), !i(x, 0).\n";
                if (i > 0) g.programs.emplace_back("own", i % 2 ? one : two, -1);
                g.programs.emplace_back("own", i % 2 ? two : one, 1);
            }
            // Of rows that the last step left, those of rules first.
            std::vector<std::string> made(now.begin(), now.end());
            std::erase_if(made, [&](const auto& f) { return !(f.starts_with("fact d") || f.starts_with("fact g(") || f.starts_with("fact h(") || f.starts_with("fact s(")); });
            for (int asks = 0; asks < 4 && !made.empty(); asks++) g.rules.emplace_back(std::format("\nsys_trace({}, {}).", story.dice.of(made), full ? 1000 : 3), 1);
            if (full) {
                std::erase_if(g.rules, [](const auto& r) { return r.first.contains("sys_end(") || r.first.contains("sys_step("); });
                for (auto& [text, w]: g.rules) text = std::regex_replace(text, std::regex("(sys_trace.*), \\d+\\) :-"), "$1, 1000) :-");
                std::erase_if(g.programs, [](const auto& p) { return std::get<1>(p).contains("sys_end(") || std::get<1>(p).contains("sys_step("); });
                for (auto& [n, text, w]: g.programs) text = std::regex_replace(text, std::regex("(sys_trace.*), \\d+\\) :-"), "$1, 1000) :-");
            }
            Given small = g;
            for (auto& [text, w]: small.rules) text = std::regex_replace(text, std::regex(", 1000\\)( :-|\\.)"), ", 6)$1");
            for (auto& [n, text, w]: small.programs) text = std::regex_replace(text, std::regex(", 1000\\)( :-|\\.)"), ", 6)$1");
            give(m, g);
            give(less, small);
            for (const auto& [text, w]: g.rules) {
                log += (w > 0 ? "+ " : "- ") + text + "\n";
                if (const size_t at = text.find('\n') + 1; text[at] == '+') wrote.insert(text.substr(at + 1, text.find('(') - at - 1));
            }
            for (const auto& [rel, levels, w]: g.budgets) log += std::format("{}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
            for (const auto& [n, text, w]: g.programs) {
                log += std::format("{}program {}: {}\n", w > 0 ? "+" : "-", n, text);
                for (size_t at = text.find("\n+"); at != text.npos; at = text.find("\n+", at + 1)) wrote.insert(text.substr(at + 2, text.find('(', at) - at - 2));
            }
            for (const auto& [rel, row, w]: g.facts) {
                log += std::format("{}{}({}, {}). ", w > 0 ? "" : "-", rel, row[0], row[1]);
                const std::string fact = std::format("({}, {})", row[0], row[1]);
                if (w > 0) given.insert("fact " + (rel == "not o" ? std::string("!o") : rel) + fact);
            }
            time = g.time;
            log += std::format("@{}\n", time);
            INFO(log);
            dates.begin(time);
            REQUIRE(m.step(time));
            REQUIRE(less.step(time));
            dates.end(time);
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
                std::set<std::string> absent, unknown;
                for (const auto& [what, all]: t.ends) {
                    for (const auto& [kind, place]: all) {
                        if (kind == "absent") absent.insert(what);
                        if (kind == "open") unknown.insert(what);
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
                    // It rests on the text that the rule came with, and on no other (S5 of docs/deem-program-design.md).
                    std::set<std::string> rows, texts;
                    for (const auto& h: by.second) (h.starts_with("fact sys_program(") ? texts : rows).insert(h);
                    if (const auto of = text_of_rule.find(rule->first); of != text_of_rule.end()) {
                        REQUIRE(texts_then.contains(of->second));
                        const std::string body = rule->second.first.substr(rule->second.first.find(" :- ") + 1);
                        REQUIRE(texts_then.at(of->second).contains(body));
                        REQUIRE(texts.size() == 1);
                        REQUIRE(texts.begin()->starts_with("fact sys_program(\"" + of->second + "\", "));
                        REQUIRE(t.ends.contains(*texts.begin()));
                        by_text++;
                    }
                    else {
                        REQUIRE(texts.empty());
                    }
                    const bool part = t.ends.contains(what);         // not all of an aggregate
                    // A rule that read of a cut recursion what it was before: no moment has all of that.
                    const bool old = story.decls.contains(".budget") && std::ranges::any_of(by.second, [&](const auto& h) {
                        const auto at = t.ends.find(h);
                        return at != t.ends.end() && std::ranges::any_of(at->second, [](const auto& e) { return e.first == "cost"; });
                    });
                    // A rule that went by what was not known of a row went as if it was not there, if it says so; else as if it was.
                    std::set<std::string> without = absent;
                    bool either = false;
                    for (const auto& h: by.second) {
                        if (!unknown.contains(h)) continue;
                        const std::string rel = relation_of(h);
                        const bool no = rule->second.first.contains("!" + rel + "("), yes = std::regex_search(rule->second.first, std::regex("(^|[^!a-z])" + rel + "\\("));
                        either = either || (no && yes) || rel[0] == '!';
                        if (no) without.insert(h);
                    }
                    if (part || old || either) continue;
                    const auto is = gives(story, rule->second.first, rule->second.second, what, rows, without, then);
                    truths += is.value_or(false);
                    others += !is;
                    REQUIRE(is.value_or(true));
                }
                for (const auto& [what, all]: t.ends) {
                    const std::string rel = relation_of(what);
                    for (const auto& [kind, place]: all) {
                        INFO(what << " " << kind << " " << place);
                        kinds[kind + " " + place]++;
                        // Of a state that is dated it is known who wrote the row that the step began with.
                        if (const auto by = dates.who(what); by && (kind == "given" || kind == "lost")) {
                            REQUIRE(kind == (*by == "self" ? "lost" : "given"));
                            REQUIRE((place == *by || (place == "unseen" && *by == "world")));
                            told_by++;
                        }
                        const bool sys = rel.starts_with("sys_") && rel != "sys_over" && rel != "sys_program", from_rules = wrote.contains(rel);
                        if (kind == "given") {
                            REQUIRE((sys || rel == "now" || rel == "sys_over" || rel == "sys_program" || given.contains(what)));
                            // Past the rules, if there is one that writes the state.
                            const bool state = rel == "s" || rel == "r" || rel == "o" || rel == "!o";
                            REQUIRE((place == (sys ? "self" : "world") || (state && place == "unseen")));
                            if (state) REQUIRE((place == "unseen") == (writers.contains(rel) || (rel == "o" && writers.contains("!o")) || (rel == "!o" && writers.contains("o"))));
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
                        else if (kind == "open") {
                            REQUIRE(story.open);
                            if (rel[0] == 'd' && !t.steps.contains(what)) {
                                REQUIRE(std::ranges::any_of(now, [&](const auto& x) { return is_like(x, what); }));
                                REQUIRE(std::ranges::none_of(sure, [&](const auto& x) { return is_like(x, what); }));
                            }
                        }
                        else if (kind == "cost") {
                            REQUIRE((!full || story.decls.contains(".budget")));
                        }
                        else {
                            REQUIRE(kind == "absent");
                            if (rel[0] == 'd' || rel == "g" || rel == "h") {
                                REQUIRE(std::ranges::none_of(sure, [&](const auto& x) { return is_like(x, what); }));
                            }
                        }
                    }
                }
                // With less work.
                if (full) {
                    REQUIRE(lesser.contains(f));
                    for (auto [what, by]: lesser.at(f).steps) {
                        REQUIRE(t.steps.contains(what));
                        std::erase_if(by.second, [](const auto& h) { return h.starts_with("fact sys_program("); });     // another text: it asks with less work
                        REQUIRE(t.steps.at(what).first == by.first);
                        REQUIRE(std::ranges::includes(t.steps.at(what).second, by.second));
                    }
                }
            }
            now = all_facts(m);
            sure = all_facts(m, false);
            then = time;
            rules.clear();
            text_of_rule.clear();
            texts_then.clear();
            if (const int texts = m.declared().find_rel("sys_program"); texts >= 0) {
                m.rows(size_t(texts), [&](auto row) { texts_then[std::string(m.symbols().text(row[0]))] = m.symbols().text(row[1]); });
            }
            writers.clear();
            for (const uint64_t n: m.numbers(0)) {
                const auto told = m.rule(n);
                if (std::smatch at; std::regex_search(told->text, at, std::regex("^[+-](!?\\w+)\\("))) writers.insert(at[1]);
                rules[n] = {told->text, told->phase};
                if (told->place[0] == '{') text_of_rule[n] = told->place.substr(1, told->place.find('}') - 1);
            }
        }
    }
    std::string count;
    for (const auto& [k, n]: kinds) count += std::format("{} {}, ", k, n);
    INFO(asked << " asked, " << truths << " steps true, " << others << " not asked of, " << deep << " deep, " << by_text << " by rules of texts; " << count);
    CHECK(asked > 1000);
    CHECK((seeds(300).size() < 300 || by_text > 100));
    CHECK(truths > 1000);
    CHECK(truths > others);
    CHECK(deep > 4);
    CHECK(told_by > 100);
    for (const char* const k: {"given world", "given self", "lost self", "lost unseen", "absent world", "absent self", "absent unseen", "cost world", "cost self", "cost unseen", "moved self", "given unseen", "open world", "open self", "open unseen"}) {
        INFO(k);
        CHECK(kinds[k] > 0);
    }
    lent().reset();
}

TEST_CASE("a date is when the row came, and who wrote it (T8)", "[machine][dated]")
{
    size_t rows = 0, own = 0, kept = 0, went = 0, other = 0;
    for (const uint64_t seed: seeds(400)) {
        Story story(seed, false);
        if (!story.dated) continue;
        INFO("seed " << seed);
        Machine m;
        story.begin(m);
        m.set_history(3);
        Dates dates(m, story);
        std::string log = story.decls;
        int64_t time = 0;
        for (int i = 0; i < 12; i++) {
            const Given g = story.some(time, i == 0);
            for (const auto& [text, w]: g.rules) log += (w > 0 ? "+ " : "- ") + text + "\n";
            for (const auto& [rel, row, w]: g.facts) log += std::format("{}{}({}, {}). ", w > 0 ? "" : "-", rel, row[0], row[1]);
            log += std::format("@{}\n", g.time);
            INFO(log);
            // First something else happens, which is taken back.
            if (story.dice(3) == 0) {
                const auto before = told(m, false);
                const bool back = i && story.dice(2);
                if (!back) REQUIRE(m.suppose());
                give(m, story.some(time, false));
                REQUIRE(m.step(time + 1));
                REQUIRE((back ? m.back() : m.drop()));
                if (!back) same(told(m, false), before);        // else what was given waits again
                other++;
            }
            give(m, g);
            time = g.time;
            const auto was = dates.dates;
            dates.begin(time);
            for (const auto& [r, d]: was) {
                for (const auto& [row, by]: d) went += !dates.dates.at(r).contains(row);
            }
            REQUIRE(m.step(time));
            dates.end(time);
        }
        rows += dates.rows;
        own += dates.own;
        kept += dates.kept;
    }
    CAPTURE(rows, own, kept, went, other);
    CHECK(rows > 5000);
    CHECK(own > 500);
    CHECK(kept > 2000);
    CHECK(went > 200);
    CHECK(other > 200);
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

TEST_CASE("what a rule asks to suppose is as if it was supposed from outside (T6)", "[machine][supposed]")
{
    size_t asked = 0, answers = 0, longer = 0, refused = 0, refused_itself = 0, alone = 0;
    std::map<std::string, size_t> ways;
    for (const uint64_t seed: seeds(300, {273325, 334681})) {
        INFO("seed " << seed);
        Story story(seed, false);
        // The same rules twice: one asks, of the other it is asked from outside, by names of its own.
        const std::vector<std::string> shown = story.demand ? std::vector<std::string>{"d0", "d1", "d2", "s"} : std::vector<std::string>{"d", "g", "s", "r"};
        const std::string OWN = ".decl supposing(id: fact) event\n.decl would(id: fact, what: fact) action\n", ids = ".decl id(n: number) input\n";
        lent() = read(story.decls + ids + ".decl asks(x: number)\n.output asks\nasks(2) :- sys_would(_, _), 1 > 2.\n" + OWN);
        Machine m, n, never, tight;                  // never: nothing is asked of it; tight: with limits, which refuse a step or change nothing
        size_t tights = 0;
        REQUIRE(n.declare(read(OWN)));
        for (Machine* const k: {&m, &n, &never, &tight}) {
            story.begin(*k);
            REQUIRE(k->declare(read(".decl asks(x: number)\n.output asks\nasks(2) :- sys_would(_, _), 1 > 2.\n")));
            REQUIRE(k->declare(read(ids)));
            if (seed % 3 == 0) k->set_history(4);
        }
        std::string log = story.decls;
        for (const auto& r: shown) {
            const std::string phase = ".phase " + Story::phase(story.dice(story.phases)) + "\n", what = "fact " + r + "(x, y)", body = "(i), " + r + "(x, y).";
            const auto by = m.add(read(phase + "+sys_would(i, " + what + ") :- sys_supposing" + body).rules[0], "t.dl");
            REQUIRE(by.has_value() == tight.add(read(phase + "+sys_would(i, " + what + ") :- sys_supposing" + body).rules[0], "t.dl").has_value());
            const auto as = n.add(read(phase + "would(i, " + what + ") :- supposing" + body).rules[0], "t.dl");
            REQUIRE(by.has_value() == never.add(read(phase + "+sys_would(i, " + what + ") :- sys_supposing" + body).rules[0], "t.dl").has_value());
            if (by.has_value() != as.has_value()) FAIL((by ? as : by).error().message());
            log += phase + r + "\n";
        }
        int64_t time = 0;
        std::map<int, std::set<std::string>> expected;       // by id
        for (int step = 0; step < 6; step++) {
            Given g = story.some(time, step == 0);
            for (int more = step ? 0 : 2; more-- > 0;) std::ranges::move(story.some(time, true).rules, std::back_inserter(g.rules));
            REQUIRE(give(m, g) == give(n, g));
            give(never, g);
            give(tight, g);
            for (const auto& [text, w]: g.rules) log += (w > 0 ? "+ " : "- ") + text + "\n";
            for (const auto& [rel, row, w]: g.facts) log += std::format("{}{}({}, {}). ", w > 0 ? "" : "-", rel, row[0], row[1]);
            time = g.time;
            struct What {
                std::vector<std::string> facts;
                int64_t work;
            };
            std::map<int, What> asks;
            for (size_t i = story.dice(5); i-- > 0;) {
                const int id = int(story.dice(3));
                const std::vector<std::string> of{"e", "e", "i", "s", story.open ? "o" : "i", story.open ? "!o" : "s", story.demand ? "d1" : "t", "a", story.demand ? "s" : "d"};
                std::vector<std::string> facts{std::format("fact {}({}, {})", story.dice.of(of), story.dice(4), story.dice(4))};
                if (const size_t at = facts[0].find("o("); story.open && at != std::string::npos && story.dice(3)) {
                    // Both that it is so and that it is not: the later one holds, by their texts, whichever was asked first.
                    facts.push_back((facts[0][at - 1] == '!' ? "fact " : "fact !") + facts[0].substr(at));
                }
                const int64_t work = std::array{5000, 5000, 5000, 400, 30, 0}[story.dice(6)];
                const auto [at, fresh] = asks.try_emplace(id, What{{}, work});
                at->second.work = std::min(at->second.work, work);
                for (const auto& fact: facts) {
                    at->second.facts.push_back(fact);
                    const std::string text = std::format("sys_suppose(fact id({}), {}, {}).", id, fact, work);
                    log += text + " ";
                    REQUIRE(m.add(read(text).rules[0], "t.dl"));
                    REQUIRE(tight.add(read(text).rules[0], "t.dl"));
                }
            }
            log += std::format("@{}\n", time);
            INFO(log);
            if (const auto st = m.step(time); !st) FAIL(st.error().message());
            REQUIRE(!m.diagnosis());                    // that something supposed took too much is an answer, and no trouble of the step's
            REQUIRE(n.step(time));
            REQUIRE(never.step(time));
            if (tights++ % 2 == 0) {
                const auto before = told(tight, true);
                const size_t alone = story.dice(4) ? never.circuit().stats().rows : 1;       // what the step takes without what is asked
                const uint64_t limit = alone + story.dice(2 * alone + 20);
                tight.set_limits(story.dice(3) ? circuit::Limits{.levels = {}, .work = limit} : circuit::Limits{.levels = story.dice(8), .work = {}});
                const auto is = tight.step(time);
                const auto why = tight.diagnosis();
                tight.set_limits({});                       // a question has them too
                if (!is) {
                    INFO(is.error().message());
                    REQUIRE(error_code(is.error()) == ErrorCode::REFUSED);
                    REQUIRE(why);
                    if (why->limit == circuit::Diagnosis::work) REQUIRE(why->at == limit);
                    (std::string(is.error().message()).contains("asked to suppose") ? refused : refused_itself)++;
                    for (const auto& [name, lines]: told(tight, true)) {
                        INFO(name);
                        // A relation that a text declared stays, though the step is taken back.
                        REQUIRE((before.contains(name) ? before.at(name) : Lines{}) == lines);
                    }
                    REQUIRE(tight.step(time));
                }
            }
            else {
                REQUIRE(tight.step(time));
            }
            const auto of_tight = told(tight, true);
            for (const auto& [name, lines]: told(m, true)) {
                INFO(name);
                REQUIRE(of_tight.at(name) == lines);
            }
            // What the step before asked is answered.
            std::map<int, std::set<std::string>> is;
            for (const auto* const r: {"sys_would", "sys_supposed"}) {
                const size_t rel = size_t(m.declared().find_rel(r));
                m.rows(rel, [&](auto row) { is[text_of(m, rel, row, 0)[8] - '0'].insert(text_of(m, rel, row, 1)); });
            }
            REQUIRE(is.size() == expected.size());
            for (const auto& [id, by]: expected) {
                INFO("of " << id);
                const std::set<std::string>& rows = by;
                answers += rows.size();
                REQUIRE(is[id] == rows);
            }
            expected.clear();
            for (auto& [id, what]: asks) {
                asked++;
                std::ranges::sort(what.facts);
                what.facts.erase(std::ranges::unique(what.facts).begin(), what.facts.end());       // asked twice it is one row
                std::set<std::string> would, so;
                std::string how = "done";
                REQUIRE(n.suppose());
                for (const auto& fact: what.facts) {
                    const bool is_not = fact.contains("!"), acts = fact.contains(" a(");
                    const std::string rel = fact.substr(is_not ? 6 : 5, fact.find('(') - (is_not ? 6 : 5));
                    const int64_t x = fact[fact.find('(') + 1] - '0', y = fact[fact.find('(') + 4] - '0';
                    const Word row[] = {flow::word_of_int(x), flow::word_of_int(y)};
                    if (acts || !n.change(size_t(n.declared().find_rel((is_not ? "not " : "") + rel)), row, 1)) how = "refused";
                }
                int64_t work = what.work;
                size_t steps = 0;
                while (how == "done" && (steps == 0 || n.waiting())) {
                    if (work < 10) {
                        how = "cost";
                        break;
                    }
                    n.set_limits({.levels = {}, .work = uint64_t(work) * 1000});
                    work -= 10;
                    const auto p = read(std::format("supposing(fact id({})).", id));
                    REQUIRE(n.add(p.rules[0], "t.dl"));
                    if (const auto st = n.step(time); !st) {
                        REQUIRE(error_code(st.error()) == ErrorCode::REFUSED);
                        how = "cost";
                        break;
                    }
                    work -= int64_t(n.moves()) - (steps == 0);          // without the row of `supposing`
                    so.clear();
                    n.actions([&](size_t rel, auto row) {
                        const auto& d = n.declared().rels[rel];
                        if (d.name == "would") {
                            so.insert(text_of(n, rel, row, 1));      // of the last step
                        }
                        else {
                            work--;
                            would.insert(std::format("fact {}({}, {})", d.name, flow::int_of_word(row[0]), flow::int_of_word(row[1])));
                        }
                    });
                    steps++;
                    if (work < 0) how = "cost";
                }
                n.set_limits({});
                REQUIRE(n.drop());
                longer += steps > 1;
                ways[how]++;
                would.merge(so);
                if (how != "done") would.clear();
                would.insert(how);
                expected[id] = std::move(would);
            }
            // What is asked of `m` here is asked of `n` too: a form of a question stays, and where a recursion has a budget it has a part in where that is cut.
            if (story.demand) (void)told(n, true);
            // And it was never so.
            const auto a = told(m, true), b = told(never, true);
            for (const auto& [name, lines]: b) {
                INFO(name);
                if (name.contains("suppos") || name.contains("would") || name == "the rest") continue;
                REQUIRE(a.at(name) == lines);
            }
            // The first budget changes how the rules are in the circuit, and a supposition may have had it.
            if (m.circuit().budgeted() == never.circuit().budgeted()) REQUIRE(m.circuit().sizes().tokens == never.circuit().sizes().tokens);
            else alone++;
        }
    }
    lent().reset();
    CAPTURE(asked, answers, longer, refused, refused_itself, ways["done"], ways["cost"], ways["refused"]);
    CHECK(asked > 1000);
    CHECK(answers > 3000);
    CHECK(alone * 20 < answers);
    CHECK(longer > 100);
    CHECK(refused > 50);
    CHECK(refused_itself > 50);
    CHECK(ways["done"] > 300);
    CHECK(ways["cost"] > 100);
    CHECK(ways["refused"] > 100);
}

TEST_CASE("the work of what is supposed is the rows that came or went, whatever the machine was asked before", "[machine][supposed]")
{
    // `far` is on demand: a question leaves in the machine the rules for its form.
    const std::string decls = ".decl e(x: number) event\n.decl s(x: number) state\n.decl i(x: number) input\n"
                              ".decl o(x: number) state open\n.decl two(x: number)\n.decl far(x: number, y: number) demand\n.decl seen(x: number)\n"
                              ".output two\n.output seen\n.decl one(x: number, y: number) key x\n.output one\n";
    Machine m;
    REQUIRE(m.declare(read(decls)));
    for (const char* const text: {"two(x) :- i(x).", "two(x + 100) :- i(x).", "+s(x) :- e(x).", "far(x, y) :- i(x), i(y).", "seen(x) :- e(x), far(x, _), now(_).", "may o(x) :- i(x).", "a: one(x, 1) :- i(x).", "b: one(x, 2) :- i(x), x < 0."}) {
        INFO(text);
        lent() = read(decls);
        if (const auto is = m.add(read(text).rules[0], "t.dl"); !is) FAIL(is.error().message());
    }
    lent().reset();
    const auto change = [&](const char* rel, int64_t x, int w) {
        const Word row[] = {flow::word_of_int(x)};
        REQUIRE(m.change(size_t(m.declared().find_rel(rel)), row, w));
    };
    for (int64_t x = 0; x < 10; x++) change("i", x, 1);
    REQUIRE(m.step(0));
    CHECK(m.moves() == 50);                             // i, two, one, and what the rule says may be so of o
    REQUIRE(m.step(5));
    CHECK(m.moves() == 0);                              // the time is no row of the program's
    change("e", 3, 1);
    REQUIRE(m.step(6));
    CHECK(m.moves() == 2);                              // e, seen; far has ten rows for it
    REQUIRE(m.step(6));
    CHECK(m.moves() == 3);                              // these two go, and s comes
    change("i", 9, -1);
    change("i", 10, 1);
    REQUIRE(m.step(7));
    CHECK(m.moves() == 10);
}

// An input counts what comes and goes: a row that was taken away before it was there is there after it came twice.
TEST_CASE("a fact that is asked for with two amounts of work is supposed once", "[machine][supposed]")
{
    const std::string decls = ".decl i(x: number) input\n.decl id(x: number) input\n.decl is(f: fact, w: fact) action\n" + std::string(Story::ASKS);
    Machine m;
    REQUIRE(m.declare(read(decls)));
    lent() = read(decls);
    for (const char* const text: {"+sys_suppose(fact id(1), fact i(2), w) :- now(1), w = 30.", "+sys_suppose(fact id(1), fact i(2), w) :- now(1), w = 5000.",
                                  "+sys_suppose(fact id(1), fact i(3), w) :- now(1), w = 5000.", "+sys_would(k, fact i(x)) :- sys_supposing(k), i(x).", "is(f, w) :- sys_would(f, w)."}) {
        INFO(text);
        if (const auto is = m.add(read(text).rules[0], "t.dl"); !is) FAIL(is.error().message());
    }
    lent().reset();
    const Word two[] = {flow::word_of_int(2)};
    REQUIRE(m.change(size_t(m.declared().find_rel("i")), two, -1));
    REQUIRE(m.step(1));
    REQUIRE(m.step(2));
    std::set<std::string> would;
    m.actions([&](size_t rel, auto row) { would.insert(text_of(m, rel, row, 1)); });
    CHECK(would == std::set<std::string>{"fact i(3)"});
}

TEST_CASE("an error in what a rule asks to suppose takes back the step with it", "[machine][supposed]")
{
    const std::string decls = ".decl e(x: number) event\n.decl s(x: number) state\n.decl i(x: number) input\n.decl two(x: number, y: number)\n.output two\n"
                              ".decl told(f: fact, how: symbol) action\n" + std::string(Story::ASKS);
    const auto tell = [](Machine& m) {
        std::set<std::string> out = all_facts(m);
        m.actions([&](size_t, auto row) { out.insert("told " + std::string(m.symbols().text(row[1]))); });
        return out;
    };
    for (const int way: {0, 1, 2}) {                    // with a history, with limits, with neither
        INFO("way " << way);
        Machine m;
        REQUIRE(m.declare(read(decls)));
        lent() = read(decls);
        for (const char* const text: {"two(x, y) :- i(x), i(y), s(_).", "+s(x) :- e(x), x < 5.", "+sys_suppose(fact e(x), fact s(100), 100000) :- e(x).", "told(f, how) :- sys_supposed(f, how)."}) {
            INFO(text);
            if (const auto is = m.add(read(text).rules[0], "t.dl"); !is) FAIL(is.error().message());
        }
        lent().reset();
        const auto change = [&](const char* rel, int64_t x) {
            const Word row[] = {flow::word_of_int(x)};
            REQUIRE(m.change(size_t(m.declared().find_rel(rel)), row, 1));
        };
        for (int64_t x = 0; x < 300; x++) change("i", x);
        REQUIRE(m.step(0));
        if (way == 0) m.set_history(1);
        if (way == 1) m.set_limits({.levels = {}, .work = 100'000'000});
        const auto before = tell(m);
        const size_t supposed = m.suppositions();
        // The step itself has next to no rows; what it asks to suppose has 90 000.
        m.set_poll([](size_t n) -> Expected<void> { return n > 10'000 ? make_error(ErrorCode::CONFLICT, "enough") : Expected<void>{}; });
        change("e", 7);
        const auto st = m.step(1);
        REQUIRE(!st);
        CHECK(std::string(st.error().message()).contains("enough"));
        m.set_poll({});
        if (way == 2) {
            REQUIRE(!m.step(1));                        // as after any error of a machine that cannot go back
            continue;
        }
        CHECK(m.suppositions() == supposed);
        CHECK(m.time() == 0);
        CHECK(tell(m) == before);
        REQUIRE(m.step(1));                             // the event still waits
        REQUIRE(m.step(1));
        CHECK(tell(m).contains("told done"));
    }
}

TEST_CASE("the work of a step has in it all that its rules ask to suppose", "[machine][supposed]")
{
    // The square of `many` rows for each; and a recursion.
    const std::string decls = ".decl e(x: number, work: number) event\n.decl s(x: number) event\n.decl i(x: number) input\n.decl square(x: number, y: number)\n"
                              ".output square\n.decl told(f: fact, how: symbol) action\n"
                              ".decl c(x: number) event\n.decl climb(x: number)\n.output climb\n" + std::string(Story::ASKS);
    const auto made = [&](Machine& m, int64_t many) {
        REQUIRE(m.declare(read(decls)));
        lent() = read(decls);
        for (const char* const text: {"square(x, y) :- i(x), i(y), s(_).", "told(f, how) :- sys_supposed(f, how).",
                                      "+sys_suppose(fact e(x, w), fact s(1), w) :- e(x, w), 0 < x.",
                                      "climb(x) :- c(x).", "climb(x + 1) :- climb(x), x < 50.", "+sys_suppose(fact e(x, w), fact c(1), w) :- e(x, w), x = 0."}) {
            INFO(text);
            if (const auto is = m.add(read(text).rules[0], "t.dl"); !is) FAIL(is.error().message());
        }
        lent().reset();
        for (int64_t x = 0; x < many; x++) {
            const Word row[] = {flow::word_of_int(x)};
            REQUIRE(m.change(size_t(m.declared().find_rel("i")), row, 1));
        }
        REQUIRE(m.step(0));
    };
    const auto ask = [](Machine& m, int64_t x, int64_t work) {
        const Word row[] = {flow::word_of_int(x), flow::word_of_int(work)};
        REQUIRE(m.change(size_t(m.declared().find_rel("e")), row, 1));
    };
    const auto told = [](Machine& m) {
        std::multiset<std::string> out;
        m.actions([&](size_t, auto row) { out.insert(std::string(m.symbols().text(row[1]))); });
        return out;
    };
    for (const int64_t work: {100'000, 100, 15}) {          // answered `done`; `cost` for the rows that came; `cost` before it ended
        INFO("work " << work);
        Machine m;
        made(m, 200);
        // How much one takes.
        uint64_t one = 1;
        for (;; one *= 2) {
            REQUIRE(one < 10'000'000);
            m.set_limits({.levels = {}, .work = one});
            ask(m, 1, work);
            if (m.step(1)) break;
            REQUIRE(m.take_back());
        }
        CHECK(one > 1000);
        REQUIRE(m.step(1));
        CHECK(told(m) == std::multiset<std::string>{work > 1000 ? "done" : "cost"});
        // Four are more than two would be, each with the one before it.
        m.set_limits({.levels = {}, .work = 2 * one});
        for (int x = 1; x <= 4; x++) ask(m, x, work);
        const auto st = m.step(2);
        REQUIRE(!st);
        CHECK(std::string(st.error().message()).contains("with what its rules asked to suppose"));
        CHECK(m.diagnosis()->at == 2 * one);
        m.set_limits({.levels = {}, .work = 5 * one});
        REQUIRE(m.step(2));
        REQUIRE(m.step(2));
        CHECK(told(m).size() == 4);
    }
    // A supposition of eleven may take 11 000 rows. Where that is all that is left to the step, it is its own bound that it meets.
    for (const uint64_t more: {11'000, 10'999}) {
        Machine m;
        made(m, 200);
        uint64_t alone = 1;                         // what the step takes that supposes nothing
        for (;; alone++) {
            REQUIRE(alone < 1000);
            m.set_limits({.levels = {}, .work = alone});
            ask(m, 1, 0);
            if (m.step(1)) break;
            REQUIRE(m.take_back());
        }
        Machine same;
        made(same, 200);
        same.set_limits({.levels = {}, .work = alone + more});
        ask(same, 1, 11);
        CHECK(same.step(1).has_value() == (more == 11'000));
    }
    Machine m;
    made(m, 1);
    // Fifty levels are few for the work, and more than the machine takes.
    m.set_limits({.levels = 40, .work = {}});
    ask(m, 0, 100'000);
    CHECK_FALSE(m.step(2));
    m.set_limits({.levels = 60, .work = {}});
    REQUIRE(m.step(2));
    REQUIRE(m.step(2));
    CHECK(told(m) == std::multiset<std::string>{"done"});
}
