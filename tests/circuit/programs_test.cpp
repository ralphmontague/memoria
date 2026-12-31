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

// Texts that are almost programs (series 14, R5: docs/datalog-views-review.md): the corpus's, with tokens and clauses that went,
// came twice, changed places, or are another program's. Each is an error that names a place, or is run, by the batch engine, in a
// machine, rule after rule in and out, and as a view's program; where both ran it, their rows are the same.
//
//   MEMORIA_TEST_SEEDS="FROM TIMES"   seeds.hpp; the text of the last seed is in $TMPDIR/datalog-text-PID.dl
//   MEMORIA_TEST_TEXT=FILE            this text instead

#include "seeds.hpp"

#include "exec/exec.hpp"
#include "tell.hpp"

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using circuit::Word;

namespace {

struct Token {
    std::string text;
    std::string before;          // blanks
    char kind{};                 // i: a name, n: a number, s: a string, d: a directive, p: the rest
};
using Clause = std::vector<Token>;

std::vector<Clause> clauses_of(const std::string& t)
{
    std::vector<Clause> cs(1);
    std::string before;
    const auto put = [&](char kind, size_t from, size_t to) {
        cs.back().push_back({t.substr(from, to - from), std::move(before), kind});
        before.clear();
    };
    const auto word = [](char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '?'; };
    for (size_t i = 0; i < t.size();) {
        const size_t from = i;
        if (std::isspace(uint8_t(t[i]))) before += t[i++];
        else if (t.compare(i, 2, "//") == 0) i = std::min(t.find('\n', i), t.size());
        else if (t.compare(i, 2, "/*") == 0) i = std::min(t.find("*/", i), t.size() - 2) + 2;
        else if (t[i] == '"') {
            for (i++; i < t.size() && t[i] != '"'; i++) i += t[i] == '\\';
            i = std::min(i + 1, t.size());
            put('s', from, i);
        }
        else if (std::isdigit(uint8_t(t[i]))) {
            while (i < t.size() && (word(t[i]) || (t[i] == '.' && i + 1 < t.size() && std::isdigit(uint8_t(t[i + 1]))))) i++;
            put('n', from, i);
        }
        else if (word(t[i])) {
            while (i < t.size() && word(t[i])) i++;
            put('i', from, i);
        }
        else if (t[i] == '.' && i + 1 < t.size() && std::isalpha(uint8_t(t[i + 1])) && (i == 0 || !word(t[i - 1]))) {
            i++;
            while (i < t.size() && word(t[i])) i++;
            if (!cs.back().empty()) cs.emplace_back();
            put('d', from, i);
        }
        else {
            static const char* const two[] = {":-", "<=", ">=", "!=", "<:"};
            const bool is_two = std::ranges::any_of(two, [&](const char* s) { return t.compare(i, 2, s) == 0; });
            i += is_two ? 2 : 1;
            put('p', from, i);
            if (t[from] == '.' && (i >= t.size() || std::isspace(uint8_t(t[i])))) cs.emplace_back();
        }
    }
    if (cs.back().empty()) cs.pop_back();
    return cs;
}

const char* const WORDS[] = {
    "(", ")", "[", "]", "{", "}", ",", ";", ".", ":", ":-", "!", "=", "!=", "<", "<=", ">", ">=", "<:", "|", "$", "+", "-", "*", "/", "%", "^", "_", "\"", "\\", "/*", "//", "#",
    "band", "bor", "bxor", "bnot", "bshl", "bshr", "bshru", "land", "lor", "lxor", "lnot", "nil", "true", "false", "count", "sum", "min", "max", "mean", "range", "cat", "strlen",
    "substr", "ord", "to_number", "to_string", "to_float", "to_unsigned", "autoinc", "match", "contains", "bits", "lot", "path", "steps", "len", "up", "common", "number", "symbol", "unsigned", "float", "inline", "magic", "brie", "btree",
    "eqrel", "choice-domain", ".decl", ".input", ".output", ".type", ".comp", ".init", ".override", ".pragma", ".phase", ".budget", ".printsize", ".table", ".functor", ".plan",
    "event", "state", "action", "timer", "demand", "input", "output", "now", "as", "or", "not", "null",
};
const char* const NUMBERS[] = {"0", "1", "2", "63", "64", "65", "9223372036854775807", "9223372036854775808", "18446744073709551615", "18446744073709551616",
                               "0xffffffffffffffff", "0b101", "1.5", "1e308", "1e309", "0.0", "1e-400", "99999999999999999999999999", "2147483648", "1u", "1.0.0", "0x", "1e"};
const char* const STRINGS[] = {"\"\"", "\"a\"", "\"\\n\"", "\"\\\"\"", "\"\\", "\"(\"", "\"é\"", "\"[a-z]*\"", "\"(a*)*b\"", "\"12\"", "\"-1.5e3\"", "\"\\xff\""};

struct Corpus {
    std::vector<std::pair<std::string, std::vector<Clause>>> programs;     // its directory

    Corpus()
    {
        for (const auto& [root, ext]: {std::pair{MEMORIA_DATALOG_CORPUS, true}, std::pair{MEMORIA_CIRCUIT_STEPS, false}}) {
            for (const auto& e: std::filesystem::recursive_directory_iterator(root)) {
                if (e.path().extension() != ".dl") continue;
                std::ifstream f(e.path());
                std::stringstream s;
                s << f.rdbuf();
                if (s.str().size() < 20'000) programs.push_back({ext ? e.path().parent_path().string() : "", clauses_of(s.str())});
            }
        }
        std::ranges::sort(programs, {}, [](const auto& p) { return std::pair(p.first, p.second.empty() || p.second[0].empty() ? "" : p.second[0][0].text + p.second[0].back().text); });
    }
};

template <class C> auto& any(std::mt19937_64& r, C& c) { return c[r() % std::size(c)]; }

// The text, and the directory of its facts.
std::pair<std::string, std::string> text_of(uint64_t seed)
{
    static Corpus corpus;
    std::mt19937_64 r(seed);
    auto [dir, cs] = any(r, corpus.programs);
    std::vector<Token> names, all;
    const auto index = [&](const std::vector<Clause>& of) {
        for (const auto& c: of) {
            for (const auto& t: c) {
                all.push_back(t);
                if (t.kind == 'i') names.push_back(t);
            }
        }
    };
    index(cs);
    if (all.empty() || names.empty()) return {"", dir};
    std::string text;
    for (uint64_t n = r() % 5; n-- > 0;) {
        if (cs.empty()) break;
        const size_t ci = r() % cs.size();
        auto& c = cs[ci];
        if (c.empty()) continue;
        const size_t i = r() % c.size();
        switch (r() % 20) {
            case 0: c.erase(c.begin() + ptrdiff_t(i)); break;
            case 1: c.insert(c.begin() + ptrdiff_t(i), Token(c[i])); break;
            case 2: std::swap(c[i], any(r, c)); break;
            case 3: c[i] = any(r, all); break;
            case 4: c[i].text = any(r, WORDS); break;
            case 5: c.insert(c.begin() + ptrdiff_t(i), Token{any(r, WORDS), " ", 'p'}); break;
            case 6: c.insert(c.begin() + ptrdiff_t(i), Token(any(r, all))); break;
            case 7: cs.erase(cs.begin() + ptrdiff_t(ci)); break;
            case 8: cs.push_back(Clause(c)); break;
            case 9: std::swap(c, any(r, cs)); break;
            case 10: {
                const auto& other = any(r, corpus.programs).second;
                for (size_t k = r() % 4 + 1; k-- > 0 && !other.empty();) cs.insert(cs.begin() + ptrdiff_t(r() % (cs.size() + 1)), any(r, other));
                break;
            }
            case 11: {                                        // deep
                const size_t deep = r() % 8 ? r() % 6 + 1 : r() % 3000;
                const std::string open = r() % 2 ? "(" : r() % 2 ? "[" : "-(", close = open == "[" ? "]" : ")";
                std::string a, b;
                for (size_t k = 0; k < deep; k++) a += open, b += close;
                c[i].text = a + c[i].text + b;
                break;
            }
            case 12: {                                        // a part of the clause again
                const size_t j = std::min(c.size(), i + 1 + r() % 8);
                const Clause part(c.begin() + ptrdiff_t(i), c.begin() + ptrdiff_t(j));
                c.insert(c.begin() + ptrdiff_t(j), part.begin(), part.end());
                break;
            }
            default: {                                        // one of its kind, which is a program often
                std::vector<size_t> at;
                const char kind = r() % 3 ? 'i' : r() % 2 ? 'n' : 's';
                for (size_t k = 0; k < c.size(); k++) if (c[k].kind == kind) at.push_back(k);
                if (at.empty()) break;
                auto& t = c[any(r, at)];
                if (kind == 'i') t.text = any(r, names).text;
                else t.text = kind == 'n' ? any(r, NUMBERS) : any(r, STRINGS);
            }
        }
    }
    for (const auto& c: cs) {
        for (const auto& t: c) text += t.before + t.text;
    }
    if (r() % 20 == 0) {
        for (size_t k = r() % 3 + 1; k-- > 0 && !text.empty();) {
            switch (r() % 3) {
                case 0: text[r() % text.size()] = char(r()); break;
                case 1: text.resize(r() % text.size()); break;
                default: text.insert(r() % text.size(), 1, char(r()));
            }
        }
    }
    return {text, dir};
}

// A text that is not done with in time: a loop that nothing stops.
class Watch {
public:
    void on(uint64_t seed, const char* what)
    {
        what_ = what;
        seed_ = seed;
        since_ = std::chrono::steady_clock::now().time_since_epoch().count();
    }
    void off() { since_ = 0; }
    sql::Interrupt interrupt;

private:
    std::atomic<int64_t> since_{0};
    std::atomic<uint64_t> seed_{0};
    std::atomic<const char*> what_{""};
    std::jthread thread_{[this](std::stop_token stop) {
        int64_t asked = 0;
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const int64_t since = since_;
            if (!since) continue;
            const auto ran = std::chrono::steady_clock::now().time_since_epoch() - std::chrono::steady_clock::duration(since);
            if (ran > std::chrono::milliseconds(500) && asked != since) {
                asked = since;
                interrupt.request();
            }
            if (ran > std::chrono::seconds(30)) {
                std::cerr << "seed " << seed_ << ": " << what_ << " does not end\n";
                std::abort();
            }
        }
    }};
};

// `t.dl:LINE:COLUMN: ..` of the text.
std::string wrong_place(const std::string& message, const std::string& text)
{
    if (!message.starts_with("t.dl:")) return "no place";
    size_t line = 0, column = 0;
    char colon = 0;
    std::istringstream(message.substr(5)) >> line >> colon >> column;
    const size_t lines = size_t(std::ranges::count(text, '\n')) + 1;
    if (line < 1 || line > lines) return std::format("line {} of {}", line, lines);
    size_t at = 0;
    for (size_t l = 1; l < line; l++) at = text.find('\n', at) + 1;
    const size_t width = std::min(text.find('\n', at), text.size()) - at;
    if (column < 1 || column > width + 1) return std::format("column {} of a line of {}", column, width);
    return "";
}

struct Counts {
    size_t texts{}, parsed{}, analysed{}, ran{}, taken{}, compared{}, views{};
    std::map<std::string, size_t> errors;
};

std::string shown(const std::string& text) { return text.size() > 6000 ? text.substr(0, 6000) + " .." : text; }

// What is wrong; empty: nothing.
std::string look(const std::string& text, const std::string& dir, uint64_t seed, Watch& watch, Counts& counts)
{
    std::string bad;
    const auto broken = [&](const std::string& what) { bad += (bad.empty() ? "" : "\n") + what; };
    const auto kind_of = [&](const std::string& stage, std::string m) {
        // Without its place, names and numbers.
        std::string k;
        bool quoted = false;
        for (size_t i = 0; i < m.size() && m[i] != '\n'; i++) {
            if (m[i] == '\'') quoted = !quoted;
            else if (!quoted && !std::isdigit(uint8_t(m[i]))) k += m[i];
        }
        counts.errors[stage + ": " + k.substr(0, 110)]++;
    };
    counts.texts++;

    watch.on(seed, "a view's text");
    if (auto v = sql::parse_datalog_view(text)) counts.views++;
    else if (v.error().what.empty()) broken("a view's program is refused without a word");

    watch.on(seed, "reading the text");
    auto p = sql::parse_datalog(text, "t.dl");
    if (!p) {
        const std::string m(p.error().message());
        kind_of("text", m);
        if (const auto w = wrong_place(m, text); !w.empty()) broken("an error of the text: " + w + ": " + m);
        return bad;
    }
    counts.parsed++;
    watch.on(seed, "the analysis");
    auto a = ee::analyse(ee::Program(*p));
    std::unique_ptr<sql::DatalogEngine> engine;
    if (!a) {
        const std::string m(a.error().message());
        kind_of("analysis", m);
        if (const auto w = wrong_place(m, text); !w.empty()) broken("an error of the analysis: " + w + ": " + m);
    }
    else {
        counts.analysed++;
        engine = std::make_unique<sql::DatalogEngine>(std::move(*a), sql::DatalogOptions{.fold_from = seed % 3 ? size_t(16) : size_t(1), .rounds = 14});
        if (!dir.empty()) (void)engine->load_inputs(std::filesystem::exists(dir + "/facts") ? dir + "/facts" : dir);
    }

    // The machine: relations, rules one by one, and its facts.
    circuit::Machine m;
    m.set_limits({.levels = 14, .work = 60'000});
    watch.on(seed, "a machine's declarations");
    std::vector<const ee::Rule*> in;
    bool whole = true;
    if (auto d = m.declare(*p); !d) {
        whole = false;
        kind_of("declare", std::string(d.error().message()));
        if (d.error().message().empty()) broken("a declaration refused without a word");
    }
    else {
        for (const auto& r: p->rules) {
            watch.on(seed, "a machine's rule");
            auto n = m.add(r, "t.dl");
            if (n) in.push_back(&r);
            else {
                whole = false;
                kind_of("rule", std::string(n.error().message()));
                if (n.error().message().empty()) broken("a rule refused without a word");
            }
        }
    }
    const bool taken = whole && in.size() == p->rules.size();
    std::map<std::string, size_t> id;
    for (size_t r = 0; r < m.declared().rels.size(); r++) id[m.declared().rels[r].name] = r;
    bool given = bool(engine);
    if (engine && taken) {
        for (const auto& rel: p->rels) {
            const auto ts = engine->tuples(rel.name);
            if (ts.empty()) continue;
            if (rel.is != ee::RelKind::plain || std::ranges::any_of(rel.attrs, [](const ee::Attr& x) { return !x.record.empty(); }) || !id.contains(rel.name)) {
                given = false;
                continue;
            }
            for (const auto& t: ts) {
                std::vector<Word> row;
                for (size_t i = 0; i < t.size(); i++) {
                    row.push_back(rel.attrs[i].kind == ee::Kind::symbol ? m.symbols().intern(t[i].s)
                                  : rel.attrs[i].kind == ee::Kind::float_ ? flow::word_of_real(t[i].f)
                                  : rel.attrs[i].kind == ee::Kind::number ? flow::word_of_int(t[i].i) : Word(t[i].i));
                }
                if (auto c = m.change(id.at(rel.name), row, 1); !c) given = false;
            }
        }
    }
    bool stepped = false;
    if (!in.empty()) {
        for (int64_t t = 1; t <= 2; t++) {
            watch.on(seed, "a step");
            auto s = m.step(t);
            stepped = bool(s);
            if (s) continue;
            kind_of("step", std::string(s.error().message()));
            watch.on(seed, "taking back");
            if (auto b = m.take_back(); !b) broken("taking back: " + std::string(b.error().message()));
            else if (t == 1) in.clear();                     // they went as well
            break;
        }
    }
    if (taken) counts.taken++;

    if (engine) {
        watch.interrupt.clear();
        watch.on(seed, "the run");
        sql::TextPool pool;
        const std::vector<sql::Value> none;
        sql::Ctx ctx{nullptr, pool, none, {}, {}, {}};
        ctx.interrupt = &watch.interrupt;
        auto ran = engine->run(ctx);
        if (!ran) kind_of("run", std::string(ran.error().message()));
        else {
            counts.ran++;
            const bool quiet = std::ranges::all_of(p->rels, [](const ee::RelDecl& r) { return r.is == ee::RelKind::plain && !r.demand; });
            if (taken && stepped && given && quiet) {
                counts.compared++;
                watch.on(seed, "comparing");
                for (const auto& rel: p->rels) {
                    std::set<std::string> want, got;
                    for (const auto& t: engine->tuples(rel.name)) {
                        std::string l;
                        for (size_t i = 0; i < t.size(); i++) l += (i ? "\t" : "") + engine->field_text(rel.name, i, t[i]);
                        want.insert(l);
                    }
                    m.rows(id.at(rel.name), [&](auto row) {
                        std::string l;
                        for (size_t i = 0; i < row.size(); i++) {
                            l += (i ? "\t" : "") + deem::circuit_text(m, m.declared(), rel.attrs[i].record, rel.attrs[i].kind, row[i]);
                        }
                        got.insert(l);
                    });
                    if (want == got) continue;
                    std::string d = std::format("{}: {} rows, in the machine {}", rel.name, want.size(), got.size());
                    size_t k = 0;
                    for (const auto& l: want) if (!got.contains(l) && k++ < 4) d += "\n  not in the machine: " + l;
                    for (const auto& l: got) if (!want.contains(l) && k++ < 8) d += "\n  only in the machine: " + l;
                    broken(d);
                }
            }
        }
    }

    // Rules go in any order, and nothing stays.
    std::mt19937_64 r(seed);
    std::ranges::shuffle(in, r);
    watch.on(seed, "taking rules out");
    for (const auto* x: in) {
        if (x->body.empty()) continue;                       // a fact may be one of an event, gone by now
        if (auto g = m.remove(*x, "t.dl"); !g) broken("a rule that was taken does not go: " + std::string(g.error().message()));
    }
    if (auto s = m.step(3); !s) kind_of("last step", std::string(s.error().message()));
    watch.off();
    return bad;
}

}

TEST_CASE("texts that are almost programs", "[circuit][texts]")
{
    Watch watch;
    Counts counts;
    if (const char* f = std::getenv("MEMORIA_TEST_TEXT")) {
        std::ifstream s(f);
        std::stringstream t;
        t << s.rdbuf();
        const std::string text = t.str(), wrong = look(text, std::getenv("MEMORIA_TEST_FACTS") ? std::getenv("MEMORIA_TEST_FACTS") : "", 1, watch, counts);
        CHECK(wrong == "");
    }
    else {
        const std::string last = (std::filesystem::temp_directory_path() / std::format("datalog-text-{}.dl", ::getpid())).string();
        for (const uint64_t seed: seeds(3000)) {
            const auto [text, dir] = text_of(seed);
            if (std::getenv("MEMORIA_TEST_SEEDS")) std::ofstream(last) << text;
            const auto wrong = look(text, dir, seed, watch, counts);
            if (!wrong.empty()) {
                UNSCOPED_INFO("seed " << seed << " (" << dir << "): " << wrong << "\n" << shown(text));
                CHECK(false);
            }
        }
        std::filesystem::remove(last);
    }
    if (std::getenv("MEMORIA_TEST_SEEDS") || std::getenv("MEMORIA_TEST_TEXT")) {
        std::cout << std::format("{} texts, {} read, {} analysed, {} run; {} taken by a machine, {} compared; {} views\n",
                                 counts.texts, counts.parsed, counts.analysed, counts.ran, counts.taken, counts.compared, counts.views);
        std::vector<std::pair<size_t, std::string>> e;
        for (const auto& [k, n]: counts.errors) e.push_back({n, k});
        std::ranges::sort(e, std::greater{});
        for (const auto& [n, k]: e) std::cout << std::format("{:6} {}\n", n, k);
    }
}
