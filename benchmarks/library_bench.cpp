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

// What the components of Deem's library cost a step (docs/deem-components-design.md, 5).
//
//   library_bench held|tree|precedent|cases|need|question|commit|forecast|observer|measure|alike|worth|clash|pick|draw|program|budget [KEPT=1000] [STEPS=200]
//
// held: a thing begins to be so, and a minute later its time comes; KEPT things are so from before. tree: a leaf comes into a tree of KEPT nodes, each with
// eight below it, and a value is given at a node with 64 leaves below it and taken back. precedent: a case of six factors is asked about, and there are KEPT
// decided ones. cases: whether the outcome of a matter is the same whatever one, two or three open facts are, each of which leaves one more outcome; KEPT
// matters are open. need: a matter with three acts and two needs comes, and an open fact on which its choice rests is told. question: a question goes
// out, and its answer comes back. commit: a matter that is like the one before is decided as that was, and is pressed to be decided otherwise. forecast: by two models it is
// asked what will be decided, and then it is. observer: a decision that rests on an event and a state is traced and looked at, and then one that
// follows it. KEPT matters are there from before. measure: something is seen at a place eight steps deep, and what it would cost there is asked, of KEPT
// places. alike: what has facts in common with a thing of five facts, among KEPT others. worth: a case comes, and eight rules are measured by it and by
// KEPT others. clash: the same case is compared with them. pick, draw: of a group of KEPT rows one is drawn by its weight for a new seed, by a search
// and by a look at each; and a row comes into the group. No components, beside each other here.
// budget: a rule sets another budget of a recursion, and `.budget` does from outside.
// program: a rule puts the text of a rule in, another text takes its place, and one is refused, with KEPT texts in force; then what the first costs from outside.

#include <memoria/circuit/machine.hpp>
#include <memoria/deem/library.hpp>
#include <memoria/sql/datalog.hpp>

#include <fmt/format.h>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

using namespace memoria;
using circuit::Word;

namespace {

// The thread's own instructions in user space.
struct Counter {
    int fd{-1};
    Counter()
    {
        perf_event_attr a{};
        a.type = PERF_TYPE_HARDWARE;
        a.size = sizeof(a);
        a.config = PERF_COUNT_HW_INSTRUCTIONS;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        fd = int(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    }
    uint64_t now() const
    {
        uint64_t v = 0;
        return fd >= 0 && read(fd, &v, sizeof(v)) == sizeof(v) ? v : 0;
    }
};

template<class T>
T must(Expected<T> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", to_string(v.error()));
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

uint64_t median(std::vector<uint64_t> v)
{
    std::ranges::sort(v);
    return v[v.size() / 2];
}

}

int main(int argc, char** argv)
{
    const std::string_view way = argc > 1 ? argv[1] : "";
    const int kept = argc > 2 ? std::atoi(argv[2]) : 1000, steps = argc > 3 ? std::atoi(argv[3]) : 200;
    std::string text;
    if (way == "held") {
        text = ".use time\n.decl so(x: number) state\n.decl act(x: number) action\n.init h = time.Held<number>(so)\nh.span(60).\nact(x) :- h.came(x, 60).\n";
    }
    else if (way == "tree") {
        text = ".use tree\n.decl up(x: number, p: number) input\n.decl says(x: number, v: number) input\n"
               ".init t = tree.Tree<number>(up)\n.init d = tree.Default<number, number>(t.within, t.depth, says)\n"
               ".output d.value\n";
    }
    else if (way == "precedent") {
        text = ".use precedent\n.decl level(c: number, f: symbol, n: number) input\n.decl favours(f: symbol, o: symbol) input\n"
               ".decl decided(c: number, o: symbol) input\n.decl asked(c: number) input\n"
               ".init j = precedent.Precedent<number>(level, favours, decided, asked)\n.output j.outcome\n.output j.closest\n"
               "favours(\"f0\", \"yes\"). favours(\"f1\", \"yes\"). favours(\"f2\", \"yes\"). favours(\"f3\", \"no\"). favours(\"f4\", \"no\"). favours(\"f5\", \"no\").\n";
    }
    else if (way == "cases") {
        text = ".use cases\n.decl q(c: number) input\n.decl out(c: number, n: number)\n.decl way(c: number, n: number, f: fact)\n.decl outcome(c: number, f: fact)\n"
               "outcome(c, fact out(c, n)) :- out(c, n).\n.decl told(c: number, n: number) action\n.init k = cases.Cases<number>(way, outcome)\n"
               "told(c, n) :- k.turns_on(c, n), +k.done(c).\n"
               "out(c, 0) :- q(c), !u0(c).\nout(c, 1) :- q(c), u0(c), !u1(c).\nout(c, 2) :- q(c), u0(c), u1(c), !u2(c).\nout(c, 3) :- q(c), u0(c), u1(c), u2(c).\n";
        for (const char* const u: {"u0", "u1", "u2"}) {
            text += fmt::format(".decl {0}(c: number) state open\nmay {0}(c) :- q(c).\nway(c, {1}, fact {0}(c)) :- gap {0}(c).\nway(c, {1}, fact !{0}(c)) :- gap {0}(c).\n", u, u[1]);
        }
    }
    else if (way == "need") {
        text = ".use need\n.decl q(c: number) input\n.decl weight(k: symbol, w: number) input\n.decl serves(c: number, a: symbol, k: symbol, g: number)\n"
               ".decl never(c: number, a: symbol)\n.decl ice(c: number) state open\nmay ice(c) :- q(c).\n.decl tell(c: number) event\n+!ice(c) :- tell(c).\n.init h = need.Choice<number, symbol>(weight, serves, never)\n"
               "serves(c, \"river\", \"arrive\", 5) :- q(c).\nserves(c, \"river\", \"safe\", -20) :- ice(c).\nserves(c, \"road\", \"arrive\", 2) :- q(c).\n"
               "serves(c, \"stay\", \"safe\", 1) :- q(c).\nnever(c, \"road\") :- q(c), c < 0.\nweight(\"arrive\", 2). weight(\"safe\", 1).\n"
               ".decl go(c: number, a: symbol) action\ngo(c, a) :- +h.choice(c, a).\n";
    }
    else if (way == "question") {
        text = ".use question\n.decl q(c: number) input\n.decl u(c: number) state open\nmay u(c) :- q(c).\n.decl way(c: number, n: number, f: fact)\n"
               "way(c, 1, fact u(c)) :- gap u(c).\nway(c, 1, fact !u(c)) :- gap u(c).\n.decl worth(c: number, n: number, w: number)\nworth(c, 1, 5) :- q(c).\n"
               ".decl wrong(g: fact)\nwrong(fact u(c)) :- u(c), c < 0.\n.init a = question.Question<number>(way, worth, wrong)\na.limit(1000000).\n"
               "+u(c) :- a.said(_, _, fact u(c)).\n+!u(c) :- a.said(_, _, fact !u(c)).\n+a.answer(c, 1, fact !u(c)) :- tell(c).\n.decl tell(c: number) event\n";
    }
    else if (way == "commit") {
        text = ".use commit\n.decl like(c: number, p: number) input\n.decl r(c: number, n: number) input\n.decl reason(c: number, f: fact)\n"
               "reason(c, fact r(c, n)) :- r(c, n).\n.init m = commit.Commit<number, number>(like, reason)\n.output m.follows\n";
    }
    else if (way == "forecast") {
        text = ".use forecast\n.decl q(c: number) input\n.decl put(c: number, a: number) event\n.decl act(c: number, a: number) state\n+act(c, a) :- put(c, a).\n"
               ".decl out(c: number, o: fact)\nout(c, fact act(c, a)) :- act(c, a).\n.decl model(s: symbol, work: number) input\nmodel(\"one\", 1000). model(\"two\", 1000).\n"
               ".decl under(c: number, s: symbol, f: fact)\nunder(c, \"one\", fact put(c, 1)) :- q(c).\nunder(c, \"two\", fact put(c, 2)) :- q(c).\n"
               ".init p = forecast.Forecast<number>(model, under, out)\np.bar(100, 20).\n.output p.curved\n";
    }
    else if (way == "observer") {
        text = ".use observer\n.decl q(c: number) event\n.decl after(c: number, p: number) event\n.decl mood(m: number) state\n+mood(1) :- q(0).\n.decl bound(c: number) state\n"
               ".decl act(c: number)\nact(c) :- q(c), mood(1).\nact(c) :- after(c, p), bound(p).\n+sys_trace(fact act(c), 200) :- act(c).\n"
               ".decl own(f: fact)\nown(f) :- sys_end(f, _, _, _), f = fact act(_).\n.decl mark(f: fact, g: fact)\nmark(fact act(c), fact bound(c)) :- bound(c).\n"
               ".decl blind(f: fact, why: symbol, place: symbol) input\n.init o = observer.Observer(own, mark, blind)\n+bound(c) :- +o.stands(fact act(c)).\n.output o.mine\n";
    }
    else if (way == "measure") {
        text = ".use measure\n.decl of(p: path, x: number, w: number) input\n.decl asked(p: path, x: number) input\n.init m = measure.Places<number>(of, asked)\n.output m.cost\n";
    }
    else if (way == "alike") {
        text = ".use code\n.decl has(x: number, f: number) input\n.decl asked(x: number) input\n.init a = code.Alike<number, number>(has, asked)\n.output a.near\n";
    }
    else if (way == "worth" || way == "clash") {
        text = ".use learn\n.decl sees(c: number, a: number) input\n.decl outcome(c: number, y: number) input\n";
        text += way == "clash" ? ".init q = learn.Clash<number, number, number>(sees, outcome)\n.output q.clash\n" :
                ".decl covers(r: number, c: number)\ncovers(r, c) :- sees(c, r), r < 8.\n.decl says(r: number, y: number)\nsays(r, 1) :- r = range(0, 8).\n"
                ".decl price(r: number, b: number)\nprice(r, 200000) :- r = range(0, 8).\n.init w = learn.Worth<number, number, number>(covers, says, outcome, price)\n"
                ".output w.worth\n.output w.unshown\n";
    }
    else if (way == "pick" || way == "draw") {
        // One group: a seed comes, a row comes while there is a seed (docs/deem-pick-design.md).
        text = ".decl offer(y: number, w: number) input\n.decl ask(s: number) input\n.decl won(s: number, y: number)\n.output won\n";
        text += way == "pick" ? "won(s, y) :- ask(s), _ = pick w by s : { offer(y, w) }.\n" : "won(s, y) :- ask(s), _ = min n : { offer(y, w), n = lot(w, s, y) }.\n";
    }
    else if (way == "program") {
        text = ".decl hit(x: number) input\n.decl late(x: number)\n.output late\n.decl put(n: symbol, t: symbol) event\nhit(1).\n"
               "+sys_program(n, t) :- put(n, t).\n-sys_program(n, t) :- put(n, u), sys_program(n, t), t != u.\n.decl told(f: fact, w: symbol) action\ntold(f, w) :- sys_refused(f, w).\n";
    }
    else if (way == "budget") {
        text = ".decl hit(x: number) input\n.decl up(x: number)\n.output up\nup(x) :- hit(x).\nup(x + 1) :- up(x), x < 9.\n.decl give(n: number) event\nhit(1).\n"
               "+sys_budget(\"up\", n) :- give(n).\n-sys_budget(\"up\", m) :- give(n), sys_budget(\"up\", m), m != n.\n";
    }
    if (text.empty() || kept < 0 || steps < 1) {
        fmt::print(stderr, "usage: library_bench held|tree|precedent|cases|need|question|commit|forecast|observer|measure|alike|worth|clash|pick|draw|program|budget [KEPT=1000] [STEPS=200]\n");
        return 1;
    }
    const auto library = deem::library();
    Counter counter;
    const uint64_t i0 = counter.now();
    const auto program = must(sql::parse_datalog(text, "bench.dl", nullptr, &library));
    const uint64_t i1 = counter.now();
    circuit::Machine m;
    must(m.declare(program));
    for (const auto& r: program.rules) must(m.add(r, program.file_of(r.loc)));
    fmt::print("{}: {} instr to read the program, {} to add its {} rules and facts\n", way, i1 - i0, counter.now() - i1, program.rules.size());

    const auto change = [&](const char* relation, std::initializer_list<Word> row, int64_t by) {
        must(m.change(size_t(m.declared().find_rel(relation)), std::vector<Word>(row), by));
    };
    const auto n = [](int64_t v) { return flow::word_of_int(v); };
    const auto s = [&](const std::string& v) { return m.symbols().intern(v); };
    uint64_t acted = 0;
    const auto run = [&](int64_t at) {
        const uint64_t a = counter.now();
        must(m.step(at));
        m.actions([&](size_t, auto) { acted++; });
        while (m.waiting()) {
            must(m.step(at));
            m.actions([&](size_t, auto) { acted++; });
        }
        return counter.now() - a;
    };
    std::vector<uint64_t> first, second;
    if (way == "held") {
        for (int x = 0; x < kept; x++) change("so", {n(x)}, 1);
        run(0);
        run(60);
        for (int i = 0; i < steps; i++) {
            change("so", {n(kept + i)}, 1);
            first.push_back(run(100 + 100 * i));
            second.push_back(run(160 + 100 * i));
        }
        fmt::print("  it begins: median {} instr; its time comes: {}; {} acts\n", median(first), median(second), acted);
    }
    else if (way == "tree") {
        for (int x = 1; x < kept; x++) change("up", {n(x), n((x - 1) / 8)}, 1);
        change("says", {n(0), n(0)}, 1);
        run(0);
        int depth = 1;
        for (int x = kept - 1; x > 0; x = (x - 1) / 8) depth++;
        std::vector<uint64_t> back;
        // Of the nodes with 64 leaves below them, those in the middle.
        int at = kept - 1;
        for (int k = 0; k < 2 && at > 0; k++) at = (at - 1) / 8;
        for (int i = 0; i < steps; i++) {
            change("up", {n(kept + i), n((kept + i - 1) / 8)}, 1);
            first.push_back(run(1 + 3 * i));
            change("says", {n(at / 2 + 1), n(7)}, 1);
            second.push_back(run(2 + 3 * i));
            change("says", {n(at / 2 + 1), n(7)}, -1);
            back.push_back(run(3 + 3 * i));
        }
        fmt::print("  a leaf at depth {}: median {} instr; a value at a node: {}, and back: {}\n", depth, median(first), median(second), median(back));
    }
    else if (way == "program") {
        m.set_reader(deem::reader());
        const auto rule = [](int i, int more) { return fmt::format("late(x + {}) :- hit(x), x < {}.", i, 5 + more); };
        for (int i = 0; i < kept; i++) change("put", {s(fmt::format("k{}", i)), s(rule(i, 0))}, 1);
        run(0);
        std::vector<uint64_t> no, outside;
        for (int i = 0; i < steps; i++) {
            const Word name = s(fmt::format("p{}", i));
            const auto put = [&](const std::string& what, int at) {
                change("put", {name, s(what)}, 1);
                return run(1 + 3 * i + at);
            };
            first.push_back(put(rule(kept + i, 0), 0));
            second.push_back(put(rule(kept + i, 1), 1));
            no.push_back(put(fmt::format("late(x) :- hit(x), !late(x + {}).", i), 2));
            const uint64_t a = counter.now();
            auto p = must(sql::parse_datalog(rule(kept + steps + i, 0), "{p}", &m.declared(), &library));
            must(m.add(std::move(p.rules[0]), "{p}"));
            must(m.step(3 * i + 3));
            outside.push_back(counter.now() - a);
        }
        fmt::print("  a text comes: median {} instr; another in its place: {}; one is refused: {}; a rule from outside, read, added and a step: {}; {} acts\n", median(first),
                   median(second), median(no), median(outside), acted);
    }
    else if (way == "budget") {
        run(0);
        for (int i = 0; i < steps; i++) {
            change("give", {n(20 + i)}, 1);
            first.push_back(run(1 + 2 * i));
            const uint64_t a = counter.now();
            must(m.declare(must(sql::parse_datalog(fmt::format(".budget up {}\n", 20 + i), "o", &m.declared(), &library))));
            must(m.step(2 + 2 * i));
            second.push_back(counter.now() - a);
        }
        fmt::print("  a row is another budget: median {} instr; `.budget` from outside, read, and a step: {}\n", median(first), median(second));
    }
    else if (way == "need" || way == "question") {
        for (int c = 0; c < kept; c++) change("q", {n(c)}, 1);
        run(0);
        for (int i = 0; i < steps; i++) {
            const int64_t c = kept + i;
            change("q", {n(c)}, 1);
            first.push_back(run(1 + 2 * i));
            change("tell", {n(c)}, 1);
            second.push_back(run(2 + 2 * i));
        }
        fmt::print("  {}: median {} instr; {}: {}; {} acts\n", way == "need" ? "a matter comes" : "a question goes out", median(first),
                   way == "need" ? "the open fact is told" : "the answer comes", median(second), acted);
    }
    else if (way == "forecast") {
        // By fifty: each supposition goes through all that the step that asked for it brought.
        for (int from = 0; from < kept; from += 50) {
            for (int c = from; c < std::min(kept, from + 50); c++) {
                change("q", {n(c)}, 1);
                change("p.foresee", {n(c)}, 1);
            }
            run(0);
            for (int c = from; c < std::min(kept, from + 50); c++) change("put", {n(c), n(1)}, 1);
            run(0);
        }
        for (int i = 0; i < steps; i++) {
            const int64_t c = kept + i;
            change("q", {n(c)}, 1);
            run(1 + 3 * i);
            change("p.foresee", {n(c)}, 1);
            first.push_back(run(2 + 3 * i));
            change("put", {n(c), n(1)}, 1);
            second.push_back(run(3 + 3 * i));
        }
        fmt::print("  what will be decided, by two models: median {} instr; it is decided: {}\n", median(first), median(second));
    }
    else if (way == "observer") {
        change("q", {n(0)}, 1);
        run(0);
        for (int c = 0; c < kept; c++) change("q", {n(c)}, 1);
        run(1);
        for (int i = 0; i < steps; i++) {
            const int64_t c = kept + 2 * i;
            change("q", {n(c)}, 1);
            first.push_back(run(2 + 2 * i));
            change("after", {n(c + 1), n(c)}, 1);
            second.push_back(run(3 + 2 * i));
        }
        fmt::print("  a decision that is looked at: median {} instr; one that follows it: {}\n", median(first), median(second));
    }
    else if (way == "measure" || way == "alike" || way == "worth" || way == "clash") {
        uint64_t dice = 1;
        const auto roll = [&](uint64_t of) {
            dice = dice * 6364136223846793005u + 1442695040888963407u;
            return int64_t((dice >> 33) % of);
        };
        // What is new, of the number c; and what is asked of it.
        const auto comes = [&](int64_t c) {
            if (way == "measure") {
                change("of", {Word(uint64_t(roll(256)) << 56 | uint64_t(1) << 55), n(c % 1000), n(1 + c / 1000)}, 1);
                return;
            }
            const char* const has = way == "alike" ? "has" : "sees";
            int64_t f = roll(way == "alike" ? 400 : 3);
            for (int k = 0; k < 5; k++, f += 1 + roll(way == "alike" ? 400 : 6)) change(has, {n(c), n(f)}, 1);
            if (way != "alike") change("outcome", {n(c), n(roll(2))}, 1);
        };
        for (int c = 0; c < kept; c++) comes(c);
        run(0);
        for (int i = 0; i < steps; i++) {
            comes(kept + i);
            first.push_back(run(1 + 2 * i));
            if (way != "measure" && way != "alike") continue;
            // A question is there for one step.
            const Word place = Word(uint64_t(roll(256)) << 56 | uint64_t(1) << 55), x = n(roll(1000));
            const auto ask = [&](int64_t by) {
                if (way == "measure") change("asked", {place, x}, by);
                else change("asked", {n(kept + i)}, by);
            };
            ask(1);
            second.push_back(run(2 + 2 * i));
            ask(-1);
            run(2 + 2 * i);
        }
        if (second.empty()) fmt::print("  a case comes: median {} instr\n", median(first));
        else fmt::print("  something is seen: median {} instr; and is asked about: {}\n", median(first), median(second));
    }
    else if (way == "pick" || way == "draw") {
        for (int y = 0; y < kept; y++) change("offer", {n(y), n(1 + y % 100)}, 1);
        change("ask", {n(-1)}, 1);
        run(0);
        for (int i = 0; i < steps; i++) {
            change("offer", {n(kept + i), n(1 + i % 100)}, 1);
            first.push_back(run(1 + 3 * i));
            change("ask", {n(i)}, 1);
            second.push_back(run(2 + 3 * i));
            change("ask", {n(i)}, -1);
            run(3 + 3 * i);
        }
        change("ask", {n(-1)}, -1);
        run(3 * steps + 1);
        fmt::print("  a row comes: median {} instr, mean {}; a seed comes: {}\n", median(first), std::accumulate(first.begin(), first.end(), uint64_t(0)) / first.size(), median(second));
    }
    else if (way == "commit") {
        const auto decide = [&](int64_t c, int64_t a) { change("m.decide", {n(c), n(a)}, 1); };
        // Chains of eight, each like the one before.
        const auto comes = [&](int64_t c) {
            change("r", {n(c), n(1)}, 1);
            if (c % 8) change("like", {n(c), n(c - 1)}, 1);
        };
        for (int c = 0; c < kept; c++) {
            comes(c);
            decide(c, 1);
        }
        run(0);
        for (int i = 0; i < steps; i++) {
            const int64_t c = kept + i;
            comes(c);
            decide(c, 1);
            first.push_back(run(1 + 2 * i));
            decide(c, 2);
            second.push_back(run(2 + 2 * i));
        }
        fmt::print("  a decision: median {} instr; one that is refused: {}; {} acts\n", median(first), median(second), acted);
    }
    else if (way == "cases") {
        for (int c = 0; c < kept; c++) change("q", {n(c)}, 1);
        run(0);
        std::vector<uint64_t> of[3];
        for (int i = 0; i < 3 * steps; i++) {
            const int64_t c = kept + i;
            change("q", {n(c)}, 1);
            if (i % 3 < 2) change("u2", {n(c)}, 1);
            if (i % 3 < 1) change("u1", {n(c)}, 1);
            run(1 + 2 * i);
            change("k.ask", {n(c), n(100'000)}, 1);
            of[i % 3].push_back(run(2 + 2 * i));
        }
        fmt::print("  of one open fact: median {} instr; of two: {}; of three: {}; {} acts\n", median(of[0]), median(of[1]), median(of[2]), acted);
    }
    else {
        const Word f[] = {s("f0"), s("f1"), s("f2"), s("f3"), s("f4"), s("f5")}, yes = s("yes"), no = s("no");
        uint64_t dice = 1;
        const auto roll = [&](uint64_t of) {
            dice = dice * 6364136223846793005u + 1442695040888963407u;
            return int64_t((dice >> 33) % of);
        };
        const auto levels = [&](int64_t c) {
            int64_t sum = 0;
            for (int k = 0; k < 6; k++) {
                const int64_t v = 1 + roll(9);
                sum += k < 3 ? v : -v;
                change("level", {n(c), f[k], n(v)}, 1);
            }
            return sum;
        };
        for (int c = 0; c < kept; c++) {
            const int64_t sum = levels(c);
            change("decided", {n(c), sum > 0 ? yes : no}, 1);
        }
        run(0);
        std::vector<uint64_t> back;
        for (int i = 0; i < steps; i++) {
            levels(kept + i);
            change("asked", {n(kept + i)}, 1);
            first.push_back(run(1 + 2 * i));
            change("asked", {n(kept + i)}, -1);
            second.push_back(run(2 + 2 * i));
        }
        fmt::print("  a case is asked about: median {} instr; and no longer: {}\n", median(first), median(second));
    }
    return 0;
}
