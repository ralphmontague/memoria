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

// The Datalog core of the SQL engine (docs/sql-engine-design.md, 5.2): the front
// end's diagnostics, the analysis, and the semi-naive evaluation on the core (5.5).
// Soufflé's corpus runs as CTest tests, label datalog (tests/datalog).

#include <memoria/ee/batch.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace memoria;
using Catch::Matchers::ContainsSubstring;

namespace {

// The error of the first stage that fails: parse, analysis or run.
std::string error_of(std::string_view source)
{
    auto p = sql::parse_datalog(source, "t.dl");
    if (!p) {
        return to_string(p.error());
    }
    auto a = ee::analyse(std::move(*p));
    if (!a) {
        return to_string(a.error());
    }
    sql::DatalogEngine in(std::move(*a));
    if (auto r = in.run(); !r) {
        return to_string(r.error());
    }
    return {};
}

sql::DatalogEngine run(std::string_view source)
{
    auto p = sql::parse_datalog(source, "t.dl");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    if (!a) {
        FAIL(to_string(a.error()));
    }
    sql::DatalogEngine in(std::move(*a));
    auto r = in.run();
    REQUIRE(r);
    return in;
}

using Lines = std::vector<std::string>;

}

TEST_CASE("datalog: syntax errors name the place", "[datalog]")
{
    CHECK_THAT(error_of("\n  // here\n  (a :- b.\n"), ContainsSubstring("t.dl:3:3: syntax error near '('"));
    CHECK_THAT(error_of(".decl a(x: number)\n/* no end\n"), ContainsSubstring("t.dl:"));
    CHECK_THAT(error_of(".decl a(x: number)\na(1) :- .\n"), ContainsSubstring("t.dl:2:"));
    CHECK_THAT(error_of(".decl a(x: number)\na(1) :- .\n"), ContainsSubstring("syntax error"));
    CHECK_THAT(error_of(".decl a(x: number) frobnicate\n"), ContainsSubstring("relation qualifier 'frobnicate' is not supported"));
    CHECK_THAT(error_of(".decl a(x: number) eqrel\n"), ContainsSubstring("an eqrel relation has two attributes of one type"));
    CHECK_THAT(error_of(".type t = a | b\n"), ContainsSubstring("type 'a' is not declared"));
}

TEST_CASE("datalog: semantic errors", "[datalog]")
{
    CHECK_THAT(error_of(".decl a(x: number)\na(x) :- b(x).\n"), ContainsSubstring("relation 'b' is not declared"));
    CHECK_THAT(error_of(".decl a(x: number)\na(1, 2).\n"), ContainsSubstring("relation 'a' has 1 attributes, not 2"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(s: symbol)\na(x) :- b(x).\n"), ContainsSubstring("variable x"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(y) :- b(x).\n"),
               ContainsSubstring("variable y in the head is not grounded"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), !c(y).\n.decl c(x: number)\n"),
               ContainsSubstring("is not grounded"));
    CHECK_THAT(error_of(".decl a(x: number)\na(x) :- x = foo(1).\n"), ContainsSubstring("functor 'foo' is not known"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), !a(x).\nb(x) :- a(x).\n"),
               ContainsSubstring("through a negation or an aggregate in a recursion"));
    CHECK_THAT(error_of(".decl a(x: number)\n.decl b(x: number)\na(x) :- b(x), x + range(1, 2) > 0.\n"),
               ContainsSubstring("only as `X = range(...)`"));
}

TEST_CASE("datalog: transitive closure, semi-naive", "[datalog]")
{
    std::string src = ".decl e(x: number, y: number)\n.decl tc(x: number, y: number)\n"
                      "tc(x, y) :- e(x, y).\ntc(x, z) :- tc(x, y), e(y, z).\n";
    const int n = 64;
    for (int i = 0; i < n; i++) {
        src += std::format("e({}, {}).\n", i, i + 1);
    }
    auto in = run(src);
    CHECK(in.size("tc") == size_t(n * (n + 1) / 2));
    // A chain of n edges: paths of length 2..n, one round each, and the last finds
    // none; the facts count as derived.
    CHECK(in.stats().iterations == uint64_t(n));
    CHECK(in.stats().derived == uint64_t(n + n * (n + 1) / 2));
}

TEST_CASE("datalog: tuples from the API", "[datalog]")
{
    auto p = sql::parse_datalog(".decl e(x: number, y: number)\n.decl r(x: number)\nr(y) :- e(1, y).\nr(y) :- r(x), e(x, y).\n");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    REQUIRE(a);
    sql::DatalogEngine in(std::move(*a));
    for (auto [x, y]: std::vector<std::pair<int64_t, int64_t>>{{1, 2}, {2, 3}, {3, 1}, {5, 6}}) {
        const sql::Value t[] = {sql::Value::of_int(sql::TypeId::int8, x), sql::Value::of_int(sql::TypeId::int8, y)};
        REQUIRE(in.add_tuple("e", t));
    }
    const sql::Value bad[] = {sql::Value::of_int(sql::TypeId::int8, 1)};
    const sql::Value text[] = {sql::Value::of_text(sql::TypeId::text, "a"), sql::Value::of_int(sql::TypeId::int8, 1)};
    CHECK_FALSE(in.add_tuple("e", text));
    CHECK_FALSE(in.add_tuple("e", bad));
    CHECK_FALSE(in.add_tuple("nope", bad));
    REQUIRE(in.run());
    CHECK(in.lines("r") == Lines{"1", "2", "3"});
}

TEST_CASE("datalog: stratified negation", "[datalog]")
{
    auto in = run(".decl node(x: symbol)\n.decl e(x: symbol, y: symbol)\n.decl reach(x: symbol)\n.decl unreach(x: symbol)\n"
                  "node(\"a\"). node(\"b\"). node(\"c\"). node(\"d\").\n"
                  "e(\"a\", \"b\"). e(\"b\", \"c\").\n"
                  "reach(\"a\").\nreach(y) :- reach(x), e(x, y).\n"
                  "unreach(x) :- node(x), !reach(x).\n");
    CHECK(in.lines("reach") == Lines{"a", "b", "c"});
    CHECK(in.lines("unreach") == Lines{"d"});
}

TEST_CASE("datalog: aggregates", "[datalog]")
{
    auto in = run(".decl v(g: symbol, x: number)\n.decl g(g: symbol)\n"
                  ".decl s(g: symbol, c: number, s: number, lo: number, hi: number)\n"
                  ".decl m(g: symbol, m: float)\n.decl none(x: number)\n.decl cnt0(x: number)\n"
                  ".decl w(g: symbol, x: number)\n"
                  "v(\"a\", 1). v(\"a\", 5). v(\"a\", 3). v(\"b\", -2).\ng(\"a\"). g(\"b\"). g(\"c\").\n"
                  "s(k, c, t, lo, hi) :- g(k), c = count : { v(k, _) }, t = sum x : { v(k, x) },\n"
                  "    lo = min x : { v(k, x) }, hi = max x : { v(k, x) }.\n"
                  "m(k, y) :- g(k), y = mean x : { v(k, x) }.\n"
                  "none(y) :- y = min x : { v(\"zzz\", x) }.\n"
                  "cnt0(c) :- c = count : { v(\"zzz\", _) }.\n"
                  // a witness: the group that holds the maximum
                  "w(k, y) :- y = max x : { v(k, x) }.\n");
    // min and max of nothing give nothing; count and sum give zero.
    CHECK(in.lines("s") == Lines{"a\t3\t9\t1\t5", "b\t1\t-2\t-2\t-2"});
    CHECK(in.lines("m") == Lines{"a\t3", "b\t-2"});
    CHECK(in.lines("none").empty());
    CHECK(in.lines("cnt0") == Lines{"0"});
    CHECK(in.lines("w") == Lines{"a\t5"});
}

TEST_CASE("datalog: functors", "[datalog]")
{
    auto in = run(".decl r(s: symbol, n: number, f: float, u: unsigned)\n"
                  "r(cat(\"ab\", to_string(12)), strlen(\"hello\") + 2 * 3, to_float(7) / 2, 2u ^ 10u).\n"
                  ".decl q(x: number)\nq(x) :- x = range(0, 10), x % 3 = 0, x != 6.\n"
                  ".decl d(x: number)\nd(x) :- x = 1 / 0.\n"
                  ".decl t(s: symbol)\nt(substr(\"datalog\", 4, 3)). t(substr(\"x\", 5, 1)).\n");
    CHECK(in.lines("r") == Lines{"ab12\t11\t3.5\t1024"});
    CHECK(in.lines("q") == Lines{"0", "3", "9"});
    // A division by zero fails the tuple, not the program.
    CHECK(in.lines("d").empty());
    CHECK(in.lines("t") == Lines{"", "log"});
}

TEST_CASE("batches: consolidation, merge, compactify, both formats", "[datalog][batch]")
{
    using namespace memoria::ee;
    const BatchLayout layout({Phys::i64, Phys::var});
    for (Format f: {Format::rows, Format::columns}) {
        BatchBuilder ab(layout, f), bb(layout, f);
        auto add = [&](BatchBuilder& x, int64_t k, std::string_view s, int64_t w) {
            const uint64_t c[2] = {uint64_t(k), x.intern(s)};
            x.append(c, w);
        };
        add(ab, 2, "b", 1); add(ab, 1, "z", 1); add(ab, 2, "b", 2); add(ab, 3, "c", 1); add(ab, 3, "c", -1);
        add(bb, 1, "z", -1); add(bb, 4, "d", 1); add(bb, 2, "a", 1);
        auto a = ab.seal();
        auto b = bb.seal();
        REQUIRE(a);
        REQUIRE(b);
        // Equal tuples' weights summed, zero weights dropped, sorted.
        REQUIRE(a->size() == 2);
        CHECK(a->slot(0, 0) == 1);
        CHECK(a->slot(1, 0) == 2);
        CHECK(a->weight(1) == 3);
        auto m = merge(*a, *b);
        REQUIRE(m);
        auto c = m->compacted();
        REQUIRE(c);
        std::vector<std::string> got;
        for (size_t i = 0; i < c->size(); i++) {
            got.push_back(std::format("{} {} {}", int64_t(c->slot(i, 0)), c->text(var_of(c->slot(i, 1)).index), c->weight(i)));
        }
        CHECK(got == std::vector<std::string>{"2 a 1", "2 b 3", "4 d 1"});
        CHECK(c->values() <= 3);
        CHECK(Batch::var_equal(*c, c->slot(1, 1), *a, a->slot(1, 1)));
        CHECK_FALSE(Batch::var_equal(*c, c->slot(0, 1), *a, a->slot(1, 1)));
    }
}

TEST_CASE("datalog: incremental steps (8.2)", "[datalog]")
{
    auto in = run(".decl e(x: number, y: number)\n.decl tc(x: number, y: number)\n.decl n(x: number)\n"
                  ".decl blocked(x: number)\n.decl ok(x: number)\n.decl cnt(c: number)\n"
                  "tc(x, y) :- e(x, y).\ntc(x, z) :- tc(x, y), e(y, z).\n"
                  "ok(x) :- n(x), !blocked(x).\ncnt(c) :- c = count : { e(_, _) }.\n");
    auto num = [](int64_t v) { return sql::Value::of_int(sql::TypeId::int8, v); };
    std::vector<std::string> seen;
    in.subscribe("tc", [&](const sql::DatalogDelta& d) {
        seen.push_back(std::format("{}{}-{}", d.weight > 0 ? '+' : '-', d.tuple[0].i, d.tuple[1].i));
    });
    using C = sql::DatalogChange;

    // Insertions into a recursion.
    auto d = in.step(std::vector<C>{{"e", {num(1), num(2)}, 1}, {"e", {num(2), num(3)}, 1}, {"n", {num(7)}, 1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    CHECK(in.lines("ok") == Lines{"7"});
    CHECK(in.lines("cnt") == Lines{"2"});
    CHECK(seen.size() == 3);

    // A deletion; the negation's change.
    seen.clear();
    d = in.step(std::vector<C>{{"e", {num(1), num(2)}, -1}, {"blocked", {num(7)}, 1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"2\t3"});
    CHECK(in.lines("ok").empty());
    CHECK(in.lines("cnt") == Lines{"1"});
    std::sort(seen.begin(), seen.end());
    CHECK(seen == Lines{"-1-2", "-1-3"});

    // Again: the dead tuple revived; a change of nothing is none.
    d = in.step(std::vector<C>{{"e", {num(1), num(2)}, 1}, {"blocked", {num(7)}, -1}, {"n", {num(9)}, -1}});
    REQUIRE(d);
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    CHECK(in.lines("ok") == Lines{"7"});
    CHECK(in.size("tc") == 3);

    CHECK_FALSE(in.step(std::vector<C>{{"e", {num(5), num(6)}, 1}, {"nope", {num(1)}, 1}}));
    CHECK_FALSE(in.step(std::vector<C>{{"e", {num(1)}, 1}}));
    // A failed step changed nothing.
    CHECK(in.lines("tc") == Lines{"1\t2", "1\t3", "2\t3"});
    REQUIRE(in.step(std::vector<C>{{"e", {num(3), num(4)}, 1}}));
    CHECK(in.size("tc") == 6);
}

TEST_CASE("datalog steps: records, lists and ord go over to the circuit and back", "[datalog][steps]")
{
    auto in = run(".type List = [head: symbol, tail: List]\n.type T = A {x: number} | B {l: List, y: float} | C {}\n"
                  ".decl e(l: List, t: T)\n.input e\n"
                  ".decl first(x: symbol, t: T)\nfirst(x, t) :- e([x, _], t).\n"
                  ".decl longer(l: List)\nlonger([\"z\", l]) :- e(l, $B(l, _)).\n"
                  ".decl number(x: symbol, n: number)\nnumber(x, ord(x)) :- first(x, _).\n");
    auto row = [&](std::string_view l, std::string_view t, int w) {
        const std::string_view f[] = {l, t};
        auto v = in.parse_tuple("e", f);
        REQUIRE(v);
        return sql::DatalogChange{"e", *v, w};
    };
    using C = std::vector<sql::DatalogChange>;
    REQUIRE(in.step(C{row("[a, [b, nil]]", "$B([a, [b, nil]], 2.5)", 1), row("[b, nil]", "$A(7)", 1), row("[c, nil]", "$C", 1)}));
    CHECK(in.lines("first") == Lines{"a\t$B([a, [b, nil]], 2.5)", "b\t$A(7)", "c\t$C"});
    CHECK(in.lines("longer") == Lines{"[z, [a, [b, nil]]]"});
    CHECK(in.size("number") == 3);
    auto d = in.step(C{row("[a, [b, nil]]", "$B([a, [b, nil]], 2.5)", -1)});
    REQUIRE(d);
    CHECK(d->size() == 4);
    CHECK(in.lines("longer").empty());
    CHECK(in.lines("first") == Lines{"b\t$A(7)", "c\t$C"});

    // A long list is no recursion of calls.
    std::string deep;
    for (int i = 0; i < 50'000; i++) deep += "[x, ";
    deep += "nil" + std::string(50'000, ']');
    REQUIRE(in.step(C{row(deep, "$C", 1)}));
    CHECK(in.size("first") == 3);
    REQUIRE(in.step(C{row(deep, "$C", -1)}));
    CHECK(in.lines("first") == Lines{"b\t$A(7)", "c\t$C"});
}

TEST_CASE("datalog steps: a program the circuit does not take", "[datalog][steps]")
{
    auto in = run(".decl e(x: number)\n.decl a(x: number, n: number)\ne(1).\na(x, autoinc()) :- e(x).\n");
    const sql::DatalogChange ch[] = {{"e", {sql::Value::of_int(sql::TypeId::int8, 2)}, 1}};
    CHECK_THAT(to_string(in.step(ch).error()), ContainsSubstring(":4:6: autoinc() gives another value each time"));
    CHECK(in.lines("a") == Lines{"1\t0"});
    CHECK(in.lines("e") == Lines{"1"});
}

TEST_CASE("datalog steps: a step that fails is none", "[datalog][steps]")
{
    auto a = sql::parse_datalog(".decl last(x: number)\n.decl n(x: number)\nlast(3).\nn(1).\nn(x + 1) :- n(x), !last(x).\n", "t.dl");
    REQUIRE(a);
    auto an = ee::analyse(std::move(*a));
    REQUIRE(an);
    sql::DatalogEngine in(std::move(*an), {.rounds = 100});
    REQUIRE(in.run());
    auto last = [](int64_t x, int w) { return sql::DatalogChange{"last", {sql::Value::of_int(sql::TypeId::int8, x)}, w}; };
    using C = std::vector<sql::DatalogChange>;
    for (int i = 0; i < 2; i++) {       // by the first step, which makes the circuit, and by a later one
        CHECK_THAT(to_string(in.step(C{last(3, -1)}).error()), ContainsSubstring("100"));
        CHECK(in.lines("n") == Lines{"1", "2", "3"});
        CHECK(in.lines("last") == Lines{"3"});
        auto d = in.step(C{last(5, 1), last(3, -1)});
        REQUIRE(d);
        CHECK(in.lines("n") == Lines{"1", "2", "3", "4", "5"});
        CHECK(d->size() == 4);
        REQUIRE(in.step(C{last(5, -1), last(3, 1)}));
        CHECK(in.lines("n") == Lines{"1", "2", "3"});
    }
    // One row's changes in a step: the last of them counts.
    auto d = in.step(C{last(3, -1), last(3, 1), last(9, 1), last(9, -1)});
    REQUIRE(d);
    CHECK(d->empty());
}


// ---------------------------------------------------------------- M-R13 (docs/memoria-review.md)

TEST_CASE("M-R13: an aggregate in a rule's head is an error", "[datalog][memoria-review]")
{
    // It was not resolved: the type check read relation -1 (a segfault).
    CHECK_THAT(error_of(".decl a(x: number)\n.decl e(x: number)\ne(1).\na(count : { e(_) }).\n"),
               ContainsSubstring("an aggregate in the head"));
}

TEST_CASE("M-R13: deep nesting and huge bodies are errors, not crashes", "[datalog][memoria-review]")
{
    const std::string head = ".decl r(x: number)\n";
    CHECK_THAT(error_of(head + "r(" + std::string(20000, '(') + "1" + std::string(20000, ')') + ").\n"),
               ContainsSubstring("nests deeper"));
    CHECK_THAT(error_of(head + "r(" + std::string(20000, '-') + "1).\n"), ContainsSubstring("nests deeper"));
    std::string sum = "1";
    for (int i = 0; i < 200000; i++) sum += "+1";
    CHECK_THAT(error_of(head + "r(x) :- x = " + sum + ".\n"), ContainsSubstring("operators"));
    std::string body;
    for (int i = 0; i < 26; i++) body += std::string(i ? ", " : "") + "(x = 0 ; x = 0)";
    CHECK_THAT(error_of(head + "r(x) :- x = range(0, 1), " + body + ".\n"), ContainsSubstring("alternatives"));
    // Within the bounds: fine.
    CHECK(error_of(head + "r(x) :- x = ((((1)))) + -(-2).\n").empty());
}

TEST_CASE("M-R13: '_' in an expression is an error", "[datalog][memoria-review]")
{
    // It was taken for 0 or "".
    const std::string decl = ".decl e(x: number)\n.decl r(x: number)\ne(1).\n";
    CHECK_THAT(error_of(decl + "r(x) :- e(x), x != _.\n"), ContainsSubstring("'_' in an expression"));
    CHECK_THAT(error_of(decl + "r(y) :- e(x), y = _ + 5.\n"), ContainsSubstring("'_' in an expression"));
    // As an argument, and for an aggregate's witnesses: fine.
    CHECK(error_of(decl + "r(x) :- e(x), e(_).\n").empty());
    CHECK(error_of(decl + "r(c) :- c = count : { e(_) }.\n").empty());
}

TEST_CASE("M-R13: ranges at the edges of their types", "[datalog][memoria-review]")
{
    auto in = run(".decl r(x: number)\nr(x) :- x = range(-9223372036854775807, 9223372036854775807, 9223372036854775807).\n"
                  ".decl s(x: number)\ns(x) :- x = range(3, -9223372036854775807, -9223372036854775807).\n");
    CHECK(in.lines("r") == Lines{"-9223372036854775807", "0"});
    CHECK(in.lines("s") == Lines{"-9223372036854775804", "3"});
    // A float step that does not change the value: an error, not a hang.
    CHECK_THAT(error_of(".decl f(x: float)\nf(x) :- x = range(1.0e16, 1.0e16 + 10.0, 1.0).\n"),
               ContainsSubstring("does not change"));
}

TEST_CASE("M-R13: integers out of range and conversions", "[datalog][memoria-review]")
{
    // A literal out of its type's range is an error (it wrapped).
    CHECK_FALSE(error_of(".decl r(x: number)\nr(9223372036854775808).\n").empty());
    CHECK_FALSE(error_of(".decl r(x: unsigned)\nr(-1).\n").empty());
    auto in = run(".decl r(x: number)\nr(-9223372036854775808).\nr(0xFFFFFFFFFFFFFFFF).\n"
                  ".decl p(x: number)\np(3 ^ 4). p(2 ^ 62). p(2 ^ -1). p((-1) ^ 3).\n"
                  ".decl c(x: number)\nc(to_number(1.0e300)). c(to_number(-1.0 / 0.0)). c(to_number(2.5)).\n"
                  ".decl u(x: unsigned)\nu(to_unsigned(-2.0)). u(to_unsigned(7.9)).\n");
    CHECK(in.lines("r") == Lines{"-9223372036854775808", "-1"});
    CHECK(in.lines("p") == Lines{"-1", "0", "81", "4611686018427387904"});
    // Out of range: the tuple fails, as a division by zero.
    CHECK(in.lines("c") == Lines{"2"});
    CHECK(in.lines("u") == Lines{"7"});
}

// Series 14, R5.
TEST_CASE("datalog: an aggregate's own variables are bound in it", "[datalog]")
{
    const std::string a = ".decl a, c(x: number)\na(3). a(4).\n";
    CHECK_THAT(error_of(a + "c(x) :- x = max x : a(_).\n"), ContainsSubstring("t.dl:3:17: variable x that the aggregate is of is not grounded"));
    CHECK_THAT(error_of(a + "c(x) :- a(y), x = sum x + y : a(y).\n"), ContainsSubstring("variable x that the aggregate is of is not grounded"));
    CHECK_THAT(error_of(a + "c(x) :- x = count : { a(y), x > y }.\n"), ContainsSubstring("t.dl:3:31: variable x in a constraint is not grounded"));
    CHECK_THAT(error_of(a + "c(y) :- 0 < min x : { a(x), 0 < count : { a(y), y > x } }.\n"), ContainsSubstring("variable y in the head is not grounded"));
    CHECK_THAT(error_of(a + ".decl w(x: number, y: number)\nw(x, y) :- x = min z : { a(z), 0 < count : { a(y) } }.\n"),
               ContainsSubstring("t.dl:4:16: variable y in the head is not grounded by the aggregate that has it"));
    CHECK(run(a + "c(x) :- x = max x : a(x).\n").lines("c") == Lines{"4"});
    CHECK(run(a + "c(y) :- a(x), y = max x : { a(z), z < 4 }.\n").lines("c") == Lines{"3", "4"});
}

// Series 14, R6.
TEST_CASE("datalog: an atom's argument of what the atom binds itself", "[datalog]")
{
    const std::string t = ".decl t(x: number, y: number)\nt(1, 2). t(3, 1). t(2, 4). t(5, 3).\n.decl s(s: symbol)\ns(\"1\").\n.decl r(x: number, y: number)\n";
    CHECK(run(t + "r(x, 0) :- t(x, x + 1).\n").lines("r") == Lines{"1\t0"});
    CHECK(run(t + "r(x, 0) :- s(n), t(x, x + to_number(n)).\n").lines("r") == Lines{"1\t0"});
    // Each of two waits for the other.
    CHECK(run(t + "r(x, y) :- t(x, y + 1), t(y, x + 1).\n").lines("r") == Lines{"1\t1"});
    CHECK(run(t + "r(x, y) :- t(x, y - 1), t(y, x).\n").lines("r") == Lines{"1\t3"});
    CHECK(run(t + "r(x, c) :- t(x, _), c = count : { t(y, y + x) }.\n").lines("r") == Lines{"1\t1", "2\t1", "3\t0", "5\t0"});
}

TEST_CASE("datalog: the least and the greatest of texts", "[datalog]")
{
    CHECK(run(".decl t(x: symbol, y: symbol)\nt(\"b\", \"ab\"). t(\"\", \"z\").\n.decl r(x: symbol, y: symbol, z: symbol)\n"
              "r(min(x, y), max(x, y, \"c\"), z) :- t(x, y), z = max(\"a\", x).\n").lines("r") == Lines{"\tz\ta", "ab\tc\tb"});
}

TEST_CASE("datalog: a rule's kinds do not depend on the order of its literals", "[datalog]")
{
    const std::string r = ".decl f(x: float)\nf(1.5).\n.decl r(s: symbol)\n";
    for (const char* n: {"n = 1", "n = 3 - 2", "n = range(1, 2)", "n = m, m = 1", "m = 1, n = m"}) {
        INFO(n);
        CHECK(run(r + "r(s) :- s = to_string(n), " + n + ".\n").lines("r") == Lines{"1"});
        CHECK(run(r + "r(s) :- " + n + ", s = to_string(n).\n").lines("r") == Lines{"1"});
    }
    // Something says otherwise.
    CHECK(run(r + "r(s) :- s = to_string(n), n = 1, n < x, f(x).\n").lines("r") == Lines{"1.000000"});
    CHECK(run(r + "r(s) :- s = to_string(n), n = 1, n < m, m = 1.5.\n").lines("r") == Lines{"1.000000"});
}

TEST_CASE("datalog: what a variable without a value waits for", "[datalog]")
{
    const std::string t = ".decl t(x: number, y: number)\nt(1, 2).\n.decl r(x: number, y: number)\n";
    const std::string witness = "t.dl:4:3: variable a in the head is not grounded: it waits for y, which is read outside the aggregate too and bound nowhere";
    CHECK_THAT(error_of(t + "r(a, y) :- a = max x : { t(y, x) }, y > 1.\n"), ContainsSubstring(witness));
    CHECK_THAT(error_of(t + "r(a, y) :- a = count : { t(y, _) }, y > 1.\n"), ContainsSubstring(witness));
    CHECK_THAT(error_of(t + "r(a, 1) :- a = b + 1, b = c.\n"), ContainsSubstring("variable a in the head is not grounded: it waits for c"));
    CHECK_THAT(error_of(t + "r(a, 1) :- a = a.\n"), ContainsSubstring("variable a in the head is not grounded: it waits for itself"));
    CHECK_THAT(error_of(t + "r(a, 1) :- a = b, b = a.\n"), ContainsSubstring("variable a in the head is not grounded: it waits for b, in a circle"));
    CHECK_THAT(error_of(t + "r(1, y) :- a = max x : { t(y, x) }, b = min z : { t(y, z) }.\n"),
               ContainsSubstring("t.dl:4:41: variable y in the head is of two aggregates"));
}

TEST_CASE("datalog: what stands for a record is one", "[datalog]")
{
    const std::string p = ".type list = [x: number, y: list]\n.type tree = Leaf {n: number} | Node {l: tree, r: tree}\n.decl p(x: list)\n.decl n(x: number)\n.decl t(x: tree)\n";
    CHECK_THAT(error_of(p + "p([1, 7]).\n"), ContainsSubstring("t.dl:6:7: 7 is a number, where 'y' is of the type 'list'"));
    CHECK_THAT(error_of(p + "p([1, [2, 7]]).\n"), ContainsSubstring("7 is a number, where 'y' is of the type 'list'"));
    CHECK_THAT(error_of(p + "p([a, a]) :- n(a).\n"), ContainsSubstring("variable a is"));
    CHECK_THAT(error_of(p + "p([1, a + 1]) :- n(a).\n"), ContainsSubstring("what '+' gives is a number, where 'y' is of the type 'list'"));
    CHECK_THAT(error_of(p + "p(x) :- p(x), x = 5.\n"), ContainsSubstring("5 is a number, where a value of the type 'list' is asked for"));
    CHECK_THAT(error_of(p + "t($Node(1, $Leaf(2))).\n"), ContainsSubstring("1 is a number, where 'l' is of the type 'tree'"));
    CHECK_THAT(error_of(p + "t($Leaf(x)) :- t(x).\n"), ContainsSubstring("variable x is"));
    CHECK_THAT(error_of(p + ".type id <: number\n.decl i(x: id)\np([a, a]) :- i(a).\n"), ContainsSubstring("variable a is"));
    CHECK_THAT(error_of(p + "n(x + 1) :- p(x).\n"), ContainsSubstring("variable x is a record, and '+' is not of records"));
    CHECK_THAT(error_of(p + "n(1) :- p(x), p(y), x < y.\n"), ContainsSubstring("variable x is a record, and '<' is not of records"));
    CHECK_THAT(error_of(".decl n(x: number)\nn(1).\nn(a + [b]) :- n(a), n(b).\n"), ContainsSubstring("a record, and '+' is not of records"));
    CHECK_THAT(error_of(".decl n(x: number)\nn(x) :- x = [1, 2].\n"), ContainsSubstring("a record, where 'x' is a number"));
    CHECK_THAT(error_of(p + ".type any = list | tree\n"), ContainsSubstring("union type 'any' has the record type 'list' in it"));
    CHECK(run(p + "p([1, nil]). p([2, x]) :- p(x), x = [1, _].\n").lines("p") == Lines{"[1, nil]", "[2, [1, nil]]"});
}

TEST_CASE("datalog: depth and length cost no more than they are", "[datalog]")
{
    const auto times = [](size_t n, const std::string& t) {
        std::string s;
        for (size_t i = 0; i < n; i++) s += t;
        return s;
    };
    const std::string a = ".decl a(x: number)\na(1). a(2).\n.decl b(x: number)\n";
    CHECK(run(a + "b(x) :- a(y), x = " + times(95, "(y*y+") + "y" + times(95, ")") + ".\n").lines("b") == Lines{"96", "382"});
    std::string sums = "b(x) :- x = ";
    for (int i = 0; i < 60; i++) sums += std::format("sum y{0} : {{ y{0} = ", i);
    CHECK(run(a + sums + "count : { a(_) }" + times(60, " }") + ".\n").lines("b") == Lines{"2"});
    // Each variable's type is known by the next one's.
    std::string chain = ".decl f(x: float)\nf(1).\nb(1) :- ";
    for (int i = 0; i < 40; i++) chain += std::format("x{} = x{}, ", i, i + 1);
    CHECK(run(a + chain + "f(x40), x0 > 0.\n").lines("b") == Lines{"1"});
    // Types of types, and each in the last one twice.
    std::string types, unions;
    for (int i = 0; i < 900; i++) types += std::format(".type t{} = t{}\n", i, i + 1);
    for (int i = 0; i < 200; i++) unions += std::format(".type u{0} = u{1} | u{1}\n", i, i + 1);
    CHECK(run(types + ".type t900 = number\n" + unions + ".type u200 = number\n.decl c(x: t0, y: u0)\nc(1, 2).\n").lines("c") == Lines{"1\t2"});
    CHECK_THAT(error_of(".type t = u | u\n.type u = t | t | number\n"), ContainsSubstring("is defined by itself"));
    // Relations one after another.
    std::string rels;
    for (int i = 0; i < 30'000; i++) rels += std::format(".decl r{0}(x: number)\nr{0}(x) :- r{1}(x).\n", i, i + 1);
    CHECK(run(rels + ".decl r30000(x: number)\nr30000(7).\n").lines("r0") == Lines{"7"});
}

TEST_CASE("datalog: an expression deeper than the stack is an error", "[datalog]")
{
    std::string sum = "x";
    for (int i = 0; i < 1500; i++) sum += "+x";
    CHECK_THAT(error_of(".decl a(x: number)\na(1).\n.decl b(x: number)\nb(" + sum + ") :- a(x).\n"), ContainsSubstring("stack depth limit exceeded"));
}

TEST_CASE("datalog: -0 is 0, equal rows give the least witnesses", "[datalog]")
{
    const std::string a = ".decl a(x: float)\na(0).\n.decl r(n: number, x: float, s: symbol)\n";
    CHECK(run(a + "r(1, -x, to_string(-x)) :- a(x).\nr(2, x * -1, to_string(x * -1)) :- a(x).\nr(3, x / -5, to_string(x / -5)) :- a(x).\n"
              "r(4, y, to_string(y)) :- a(x), y = -x.\n").lines("r") ==
          Lines{"1\t0\t0.000000", "2\t0\t0.000000", "3\t0\t0.000000", "4\t0\t0.000000"});
    CHECK(run(".decl s(x: number, t: symbol, n: number)\ns(5, \"z\", 1). s(5, \"b\", 9). s(5, \"b\", 7). s(4, \"a\", 0).\n"
              ".decl m(x: number, t: symbol, n: number)\nm(x, t, n) :- x = max y : s(y, t, n).\n").lines("m") == Lines{"5\tb\t7"});
}

// Series 14, R4: it was equal to itself by a join and by <=, and != to itself as well; its text had a sign or had none.
TEST_CASE("datalog: a NaN is one value", "[datalog]")
{
    auto in = run(".decl f(a: float, b: float)\nf(0.0 / 0.0, 0.0 / 0.0). f(1, 0.0 / 0.0). f(0.0, -0.0). f(-(0.0 / 0.0), 1).\n"
                  ".decl eq(a: float, b: float)\neq(a, b) :- f(a, b), a = b.\n.decl ne(a: float, b: float)\nne(a, b) :- f(a, b), a != b.\n"
                  ".decl le(a: float, b: float)\nle(a, b) :- f(a, b), a <= b.\n.decl s(x: symbol)\ns(to_string(a)) :- f(a, _), a >= a + 1.\n");
    CHECK(in.lines("f") == Lines{"0\t0", "1\tnan", "nan\t1", "nan\tnan"});
    CHECK(in.lines("eq") == Lines{"0\t0", "nan\tnan"});
    CHECK(in.lines("ne") == Lines{"1\tnan", "nan\t1"});
    CHECK(in.lines("le") == Lines{"0\t0", "1\tnan", "nan\tnan"});
    CHECK(in.lines("s") == Lines{"nan"});
}

TEST_CASE("M-R13: an empty .input delimiter is an error", "[datalog][memoria-review]")
{
    // It was found at 0 for ever: a loop until memory ran out.
    const auto dir = std::filesystem::temp_directory_path() / std::format("mr13-dl-{}", ::getpid());
    std::filesystem::create_directories(dir);
    {
        std::ofstream f(dir / "e.facts");
        f << "1\n";
    }
    auto p = sql::parse_datalog(".decl e(x: number)\n.input e(delimiter=\"\")\n", "t.dl");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    REQUIRE(a);
    sql::DatalogEngine in(std::move(*a));
    auto r = in.load_inputs(dir.string());
    REQUIRE_FALSE(r);
    CHECK_THAT(to_string(r.error()), ContainsSubstring("empty .input delimiter"));
    std::filesystem::remove(dir / "e.facts");
    std::filesystem::remove(dir);
}

// docs/sql-engine-design.md, 5.2.1, V7.1: components and the preprocessor's #define.
TEST_CASE("datalog: components", "[datalog][components]")
{
    // Names resolve from the innermost instance out; a nested instance's
    // relations are its parent's under its name; type arguments replace parameters.
    auto in = run(".decl g(x: number)\ng(7).\n"
                  ".comp Pair<T> { .decl p(a: T, b: T)\n p(x, x) :- g(x). }\n"
                  ".comp Outer { .decl o(a: number)\n .init in = Pair<number>\n o(x) :- in.p(x, _). }\n"
                  ".init w = Outer\n");
    CHECK(in.lines("w.in.p") == Lines{"7\t7"});
    CHECK(in.lines("w.o") == Lines{"7"});
    // .override drops the inherited clauses of its relation, only those.
    auto ov = run(".comp A { .decl r(x: number) overridable\n r(1).\n .comp N { r(0). }\n .init n = N }\n"
                  ".comp B : A { .override r\n r(2). }\n.init a = A\n.init b = B\n");
    CHECK(ov.lines("a.r") == Lines{"0", "1"});
    CHECK(ov.lines("b.r") == Lines{"0", "2"});
    // The errors name the place.
    CHECK_THAT(error_of(".init x = Nope\n"), ContainsSubstring("t.dl:1:11: component 'Nope' is not defined"));
    CHECK_THAT(error_of(".comp C<T> { }\n.init x = C\n"), ContainsSubstring("component 'C' takes 1 type arguments, given 0"));
    CHECK_THAT(error_of(".comp C { .init y = C }\n.init x = C\n"), ContainsSubstring("t.dl:1:11: component 'C' instantiates itself"));
    CHECK_THAT(error_of(".comp C : C { }\n.init x = C\n"), ContainsSubstring("t.dl:1:11: component 'C' inherits itself"));
    CHECK_THAT(error_of(".comp A { .init p = B .init q = B .init r = B }\n.comp B { .init p = A .init q = A .init r = A }\n.init x = A\n"),
               ContainsSubstring("component 'A' instantiates itself, by way of others"));
    // Twice, and that one twice: no circle, and 2^40 of them.
    std::string twice = ".comp C0 { .decl r(x: number) }\n";
    for (int i = 1; i <= 40; i++) twice += std::format(".comp C{0} {{ .init a = C{1} .init b = C{1} }}\n", i, i - 1);
    CHECK_THAT(error_of(twice + ".init x = C40\n"), ContainsSubstring("the components make more than 1000000 items"));
    CHECK_THAT(error_of(".comp C { }\n.comp C { }\n"), ContainsSubstring("component 'C' is defined twice"));
}

TEST_CASE("datalog: the preprocessor's #define", "[datalog][components]")
{
    auto in = run("#define ONE 1\n#define PAIR ONE, 2\n.decl a(x: number, y: number)\na(PAIR).\n"
                  ".decl s(t: symbol)\ns(\"ONE stays\").\n");
    CHECK(in.lines("a") == Lines{"1\t2"});
    CHECK(in.lines("s") == Lines{"ONE stays"});
    std::string twice = "#define M0 1\n", deep = "#define M0 1\n";
    for (int i = 1; i <= 60; i++) twice += std::format("#define M{0} M{1} + M{1}\n", i, i - 1);
    for (int i = 1; i <= 100'000; i++) deep += std::format("#define M{0} M{1}\n", i, i - 1);
    CHECK_THAT(error_of(twice + ".decl a(x: number)\na(M60).\n"), ContainsSubstring("t.dl:63:3: the program's macros make more than 16 MB of text"));
    CHECK_THAT(error_of(deep + ".decl a(x: number)\na(M100000).\n"), ContainsSubstring("macros in one another deeper than 200"));
    CHECK_THAT(error_of("#include \"x.dl\"\n"), ContainsSubstring("t.dl:1:1: the preprocessor's directive is not supported"));
    CHECK_THAT(error_of("#define F(x) x\n"), ContainsSubstring("only an object-like #define"));
}

// A directive's word is one only where no name stands before its dot: `crm.company` is the
// relation of an instance, `p(1).types(2).` two facts, though .comp and .type begin so.
TEST_CASE("datalog: names after a dot that begin as a directive", "[datalog][components]")
{
    auto in = run(".comp C { .decl company(x: number) .decl types(x: number) .decl tables(x: number) .decl comp(x: number)\n"
                  " .decl phases(x: number) .decl inputs(x: number) company(1).types(2).tables(3).comp(4).phases(5).inputs(6). }\n"
                  ".init crm = C\n.decl r(x: number)\n"
                  "r(x) :- crm.company(x).r(x) :- crm.types(x). r(x) :- crm.tables(x); crm.comp(x).\n"
                  "r(x) :- crm.phases(x); crm.inputs(x). // .decl\n");
    CHECK(in.lines("r") == Lines{"1", "2", "3", "4", "5", "6"});
    CHECK(run(".decl s(x: symbol)\ns(\"a.decl b\").\n").lines("s") == Lines{"a.decl b"});
    // After an instance's name and in the error's text the dot is a dot.
    CHECK_THAT(error_of(".decl r(x: number)\nr(x) :- crm.company(x).\n"), ContainsSubstring("'crm.company'"));
}

TEST_CASE("datalog: an error is placed in the source as written, not as expanded", "[datalog]")
{
    CHECK_THAT(error_of("#define LONG 123456789\n.decl r(x: number)\nr(LONG) :- LONG = LONG, nope(LONG).\n"), ContainsSubstring("t.dl:3:25: "));
}

namespace {

std::string view_error(std::string_view source)
{
    auto v = sql::parse_datalog_view(source);
    if (v) return {};
    const auto& e = v.error();
    return std::format("{} {}:{} {}", e.code, e.loc.line, e.loc.column, e.what);
}

}

// docs/sql-datalog-views-design.md, 2 and 3: the program of a view.
TEST_CASE("datalog view: .table", "[datalog][view]")
{
    const std::string_view src =
        ".table Crm.\"Orders\" as orders(ID, customer as who, amount or -5, \"Closed At\" as closed not null, note as text or \"-\")\n"
        ".table items(id)\n.decl big(x: number, w: symbol)\n.output big\n"
        "big(x, \"w\") :- orders(x, _, a, _, _), items(x), a > 10.\n";
    auto v = sql::parse_datalog_view(src);
    REQUIRE(v);
    REQUIRE(v->tables.size() == 2);
    const auto& t = v->tables[0];
    CHECK(t.schema == "crm");
    CHECK(t.name == "Orders");
    CHECK(t.rel == "orders");
    CHECK(t.renamed);
    CHECK(src.substr(t.name_at, t.name_end - t.name_at) == "Crm.\"Orders\"");
    CHECK(src.substr(t.at, t.end - t.at).ends_with("\"-\")"));
    REQUIRE(t.columns.size() == 5);
    using Null = sql::DatalogTable::Column::Null;
    CHECK(t.columns[0].name == "id");
    CHECK(t.columns[1].as == "who");
    CHECK(t.columns[2].null == Null::value);
    CHECK(src.substr(t.columns[2].value_at, 2) == "-5");
    CHECK(t.columns[3].name == "Closed At");
    CHECK(t.columns[3].null == Null::out);
    CHECK(src.substr(t.columns[3].at, t.columns[3].end - t.columns[3].at) == "\"Closed At\"");
    CHECK(t.columns[4].as == "text");
    CHECK(t.columns[4].null == Null::value);
    CHECK_FALSE(v->tables[1].renamed);
    CHECK(v->program.rels[size_t(v->output)].name == "big");

    CHECK_THAT(error_of(".table t(a)\n"), ContainsSubstring("t.dl:1:1: '.table' names an SQL table that a view reads: there are none here"));
}

TEST_CASE("datalog view: what the program of a view may not have", "[datalog][view]")
{
    const std::string r = ".decl r(x: number)\n.output r\nr(1).\n";
    CHECK(view_error(r).empty());
    CHECK_THAT(view_error(".decl r(x: number)\nr(1).\n"), ContainsSubstring("42P16 0:0 the program of a view has no output"));
    CHECK_THAT(view_error(r + ".decl s(x: number)\n.output s\n"), ContainsSubstring("42P16 5:"));
    CHECK_THAT(view_error(".table t(a)\n.output t\n"), ContainsSubstring("42P16 2:"));
    CHECK_THAT(view_error(".decl r(x: unsigned)\n.output r\nr(1).\n"), ContainsSubstring("unsigned, for which SQL has no type"));
    CHECK_THAT(view_error(r + ".decl e(x: number) event\n"), ContainsSubstring("0A000 4:"));
    CHECK_THAT(view_error(r + ".decl i(x: number)\n.input i\n"), ContainsSubstring("0A000 5:"));
    CHECK_THAT(view_error(r + ".printsize r\n"), ContainsSubstring("0A000 4:"));
    CHECK_THAT(view_error(r + "r(t) :- now(t).\n"), ContainsSubstring("0A000 4:9 'now' in a view's program"));
    CHECK_THAT(view_error(r + "r(1) :- .\n"), ContainsSubstring("42601 4:"));
    CHECK_THAT(view_error(r + ".table t(a)\n.table T(a) \n"), !ContainsSubstring("42601"));
    CHECK_THAT(view_error(r + ".table t(a)\n.table t(b)\n"), ContainsSubstring("42P07 5:"));
}

// docs/sql-engine-design.md, 5.2.1, V7.2: records, as references interned by their fields.
TEST_CASE("datalog: records", "[datalog][records]")
{
    // A list built in heads and read in bodies; nil; a record bound by
    // `v = [...]` read the other way when v is bound.
    auto in = run(".type L = [h: number, t: L]\n.decl l(x: L)\n.decl n(x: number)\nn(1). n(2).\n"
                  "l(nil).\nl([x, r]) :- n(x), l(r), r = nil.\n"
                  ".decl heads(x: number)\nheads(h) :- l(r), r = [h, _].\n"
                  ".decl same(x: number)\nsame(1) :- [1, nil] = v, l(v).\n");
    CHECK(in.lines("l") == Lines{"nil", "[1, nil]", "[2, nil]"});
    CHECK(in.lines("heads") == Lines{"1", "2"});
    CHECK(in.lines("same") == Lines{"1"});

    // The records' text read back (facts) in this engine's table.
    std::vector<std::string_view> f{"[5, [6, nil]]"};
    auto t = in.parse_tuple("l", f);
    REQUIRE(t);
    CHECK(in.field_text("l", 0, (*t)[0]) == "[5, [6, nil]]");
    std::vector<std::string_view> bad{"[5]"};
    CHECK_FALSE(in.parse_tuple("l", bad));

    CHECK_THAT(error_of(".type R = [a: number]\n.decl r(x: R)\nr([1, 2]).\n"),
               ContainsSubstring("t.dl:3:3: record type 'R' has 1 fields, not 2"));
    CHECK_THAT(error_of(".decl r(x: number)\n.decl s(x: number)\ns(1) :- r([x]).\n"),
               ContainsSubstring("attribute 1 of 'r' is not a record"));
    CHECK_THAT(error_of(".type R = [a: number]\n.decl r(x: R)\nr([_]).\n"),
               ContainsSubstring("'_' in a record that is made"));
}

// docs/sql-engine-design.md, 5.2.1, V7.3: ADTs, as records of their branch's tag and fields.
TEST_CASE("datalog: algebraic data types", "[datalog][records]")
{
    auto in = run(".type E = Leaf {v: number} | Node {l: E, r: E}\n.decl t(x: E)\n"
                  "t($Node($Leaf(1), $Leaf(2))).\n.decl leaf(x: number)\n"
                  "leaf(v) :- t($Node(l, _)), l = $Leaf(v).\n"
                  ".type C = Red {} | Green {}\n.decl c(x: C)\nc($Red). c($Green()).\n"
                  ".decl first(x: C)\nfirst(x) :- c(x), c(y), x < y.\n");
    CHECK(in.lines("t") == Lines{"$Node($Leaf(1), $Leaf(2))"});
    CHECK(in.lines("leaf") == Lines{"1"});
    // An enumeration's order is its branches' names' (Soufflé's).
    CHECK(in.lines("first") == Lines{"$Green"});
    std::vector<std::string_view> f{"$Node($Leaf(3), $Leaf(4))"};
    auto t = in.parse_tuple("t", f);
    REQUIRE(t);
    CHECK(in.field_text("t", 0, (*t)[0]) == "$Node($Leaf(3), $Leaf(4))");

    CHECK_THAT(error_of(".type E = A {x: number}\n.decl t(x: E)\nt($B(1)).\n"),
               ContainsSubstring("t.dl:3:3: constructor '$B' is not declared"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.decl t(x: E)\nt($A(1, 2)).\n"),
               ContainsSubstring("branch '$A' has 1 fields, given 2"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.type F = B {x: number}\n.decl t(x: E)\nt($B(1)).\n"),
               ContainsSubstring("'$B' is a branch of 'F', not of 'E'"));
    CHECK_THAT(error_of(".type E = A {x: number}\n.type F = A {x: number}\n"),
               ContainsSubstring("branch 'A' is declared twice"));
}

// docs/sql-engine-design.md, 5.2.1, V7.4: eqrel, the closure of its pairs.
TEST_CASE("datalog: equivalence relations", "[datalog]")
{
    auto in = run(".decl e(x: symbol, y: symbol) eqrel\ne(\"a\", \"b\"). e(\"c\", \"b\"). e(\"d\", \"d\").\n"
                  ".decl n(x: symbol)\nn(x) :- e(x, \"a\").\n");
    CHECK(in.size("e") == 10);   // {a, b, c}²: 9, (d, d)
    CHECK(in.lines("n") == Lines{"a", "b", "c"});
}

// docs/sql-engine-design.md, 5.2.1, V7.5: choice-domain, the first tuple of a key stays.
TEST_CASE("datalog: choice-domain", "[datalog]")
{
    auto in = run(".decl s(x: number, y: number)\ns(1, 1). s(1, 2). s(2, 1). s(3, 3).\n"
                  ".decl one(x: number, y: number) choice-domain x\none(x, y) :- s(x, y).\n"
                  ".decl both(x: number, y: number) choice-domain x, y\nboth(x, y) :- s(x, y).\n");
    CHECK(in.size("one") == 3);
    CHECK(in.size("both") == 2);   // (1, ?) takes a y, then (2, 1) or the other is out, (3, 3)
    auto e = sql::DatalogEngine(*ee::analyse(*sql::parse_datalog(".decl a(x: number, y: number) choice-domain x\n", "t.dl")));
    REQUIRE(e.run());
    CHECK_THAT(to_string(e.step({}).error()), ContainsSubstring("relation 'a' is choice-domain: it is not incremental"));
    CHECK_THAT(error_of(".decl a(x: number, y: number) choice-domain z\n"),
               ContainsSubstring("choice-domain: relation 'a' has no attribute z"));
}

// docs/sql-engine-design.md, 5.2.1, V7: a sum of floats is exact (correctly
// rounded), the same in any order of the rows, as the incremental mode needs.
TEST_CASE("datalog: float sums do not depend on the order", "[datalog]")
{
    auto in = run(".decl f(x: float)\nf(0.1). f(3.0). f(0.2). f(-1.5).\n"
                  ".decl s(x: float)\ns(x) :- x = sum y : { f(y) }.\n"
                  ".decl m(x: float)\nm(x) :- x = mean y : { f(y) }.\n"
                  ".decl g(x: float)\ng(1.0e308). g(0.9e308). g(-1.0e308).\n"
                  ".decl gs(x: float)\ngs(x) :- x = sum y : { g(y) }.\n");
    // Naively, in this order: 1.8000000000000003, 0.45000000000000007.
    CHECK(in.lines("s") == Lines{"1.8"});
    CHECK(in.lines("m") == Lines{"0.45000000000000001"});
    // An overflow on the way is no overflow of the sum (Q-R28: it was inf, the
    // naive sum's); the mean of a sum beyond the doubles' range is a double.
    CHECK(in.lines("gs") == Lines{"9.0000000000000005e+307"});
    auto big = run(".decl g(x: float)\ng(1.0e308). g(1.7e308).\n"
                   ".decl s(x: float)\ns(x) :- x = sum y : { g(y) }.\n"
                   ".decl m(x: float)\nm(x) :- x = mean y : { g(y) }.\n"
                   ".decl z(x: float)\nz(1.0e308). z(1.7e308). z(-1.7e308). z(-1.0e308).\n"
                   ".decl zs(x: float)\nzs(x) :- x = sum y : { z(y) }.\n");
    CHECK(big.lines("s") == Lines{"inf"});
    CHECK(big.lines("m") == Lines{"1.35e+308"});
    CHECK(big.lines("zs") == Lines{"0"});
}

// Q-R28 (docs/sql-ctr-review.md): records' corners.
TEST_CASE("datalog: records, review Q-R28", "[datalog][records]")
{
    // `_` in a pattern for a bound variable reads it (it was "'_' in a record
    // that is made").
    auto in = run(".type P = [a: number, b: number]\n.decl p(x: P)\np([1, 2]). p([3, 1]).\n"
                  ".decl w(x: P)\nw(x) :- p(x), x = [_, 1].\n"
                  ".decl v(x: P)\nv(x) :- p(x), [_, 2] = x.\n");
    CHECK(in.lines("w") == Lines{"[3, 1]"});
    CHECK(in.lines("v") == Lines{"[1, 2]"});

    // Symbols in records: written as Soufflé writes them, read back quoted
    // with backslash escapes; field_text quotes them, so parse_tuple reads
    // them back (the DBSP check's `$S(x,y)` was "not a T").
    auto sy = run(R"(.type P = [a: symbol, b: number]
.type T = S {s: symbol} | N {n: number}
.decl p(x: P)
p(["a,b", 1]).
.decl t(x: T)
t($S("x)y")).
)");
    CHECK(sy.lines("p") == Lines{"[a,b, 1]"});
    CHECK(sy.lines("t") == Lines{"$S(x)y)"});
    for (auto [rel, text]: {std::pair{"p", R"x(["q\"r\\", 5])x"}, std::pair{"p", R"x(["a,b]", 6])x"}, std::pair{"t", R"x($S("x,y)"))x"}}) {
        std::vector<std::string_view> f{text};
        auto t = sy.parse_tuple(rel, f);
        REQUIRE(t);
        const std::string again_text = sy.field_text(rel, 0, (*t)[0]);
        std::vector<std::string_view> again{again_text};
        auto t2 = sy.parse_tuple(rel, again);
        REQUIRE(t2);
        CHECK((*t2)[0].i == (*t)[0].i);   // the same interned record
    }
    std::vector<std::string_view> f{R"(["q\"r", 5])"};
    auto q = sy.parse_tuple("p", f);
    REQUIRE(q);
    CHECK(sy.field_text("p", 0, (*q)[0]) == R"(["q\"r", 5])");

    // A list 20000 long, written and read: format_field and parse_record
    // recursed once a level and overflowed the stack.
    auto deep = run(".type L = [h: number, t: L]\n.decl l(x: L, n: number)\nl(nil, 0).\n"
                    "l([n, x], n + 1) :- l(x, n), n < 20000.\n.decl last(x: L)\nlast(x) :- l(x, 20000).\n");
    const auto lines = deep.lines("last");
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].starts_with("[19999, [19998, "));
    CHECK(lines[0].ends_with(", nil" + std::string(20000, ']')));
    std::vector<std::string_view> back{lines[0]};
    auto t = deep.parse_tuple("last", back);
    REQUIRE(t);
    CHECK(deep.field_text("last", 0, (*t)[0]) == lines[0]);
    std::string adt;
    for (int i = 0; i < 20000; i++) adt += "$Node(";
    adt += "$Leaf";
    adt += std::string(20000, ')');
    auto tree = run(".type T = Leaf {} | Node {l: T}\n.decl t(x: T)\n");
    std::vector<std::string_view> at{adt};
    auto ta = tree.parse_tuple("t", at);
    REQUIRE(ta);
    CHECK(tree.field_text("t", 0, (*ta)[0]) == adt);
}

// docs/datalog-reasoning-design.md, D2: rules folded into their shapes.
namespace {

sql::DatalogEngine folded(std::string_view source, size_t from = 1)
{
    auto p = sql::parse_datalog(source, "t.dl");
    REQUIRE(p);
    auto a = ee::analyse(std::move(*p));
    if (!a) FAIL(to_string(a.error()));
    sql::DatalogEngine in(std::move(*a), {.fold_from = from});
    auto r = in.run();
    if (!r) FAIL(to_string(r.error()));
    return in;
}

const std::string TAKES = ".decl takes(x: symbol, d: symbol)\n.decl risk(x: symbol, r: symbol)\n"
                          "takes(\"ann\", \"aspirin\"). takes(\"ann\", \"warfarin\"). takes(\"bob\", \"codeine\").\n";
const std::string BLEEDING = "risk(x, \"bleeding\") :- takes(x, \"aspirin\"), takes(x, \"warfarin\").\n";
const std::string SEDATION = "risk(y, \"sedation\") :- takes(y, \"codeine\"), takes(y, \"diazepam\").\n";

}

TEST_CASE("datalog shapes: rules that differ in constants are one", "[datalog][shapes]")
{
    auto in = folded(TAKES + BLEEDING + SEDATION);
    CHECK(in.stats().shapes == 1);
    CHECK(in.stats().folded == 2);
    CHECK(in.size("$shape0") == 2);
    CHECK(in.lines("risk") == Lines{"ann\tbleeding"});
    // From so many rules on, and never.
    CHECK(folded(TAKES + BLEEDING + SEDATION, 2).stats().shapes == 1);
    CHECK(folded(TAKES + BLEEDING + SEDATION, 3).stats().shapes == 0);
    CHECK(folded(TAKES + BLEEDING + SEDATION, 0).stats().shapes == 0);
    CHECK(folded(TAKES + BLEEDING + SEDATION, 3).lines("risk") == Lines{"ann\tbleeding"});
}

TEST_CASE("datalog shapes: what is a shape's own", "[datalog][shapes]")
{
    const std::string d = ".decl n(x: number, s: symbol)\n.decl f(x: float)\n.decl o(x: number)\n.decl g(x: float)\n"
                          "n(1, \"ab\"). n(5, \"b\"). n(9, \"ac\"). f(1.5). f(-2.5).\n";
    // A comparison's constant is a parameter; a pattern, an aggregate's constant, a float zero are not.
    CHECK(folded(d + "o(x) :- n(x, _), x > 4.\no(x) :- n(x, _), x > 8.\n").stats().shapes == 1);
    CHECK(folded(d + "o(x) :- n(x, _), x > 4.\no(x) :- n(x, _), x >= 8.\n").stats().shapes == 2);
    // The patterns are the shape's: these rules have no parameter and stay as they are.
    auto m = folded(d + "o(x) :- n(x, s), match(\"a.*\", s).\no(x) :- n(x, s), match(\"b\", s).\n");
    CHECK(m.stats().shapes == 0);
    CHECK(m.lines("o") == Lines{"1", "5", "9"});
    auto c = folded(d + "o(c + 10) :- c = count : { n(x, _), x > 4 }.\no(c + 20) :- c = count : { n(x, _), x > 8 }.\n");
    CHECK(c.stats().shapes == 2);
    CHECK(c.lines("o") == Lines{"12", "21"});
    auto z = folded(d + "g(x * 2.0) :- f(x), x > 0.0.\ng(x * 3.0) :- f(x), x > -0.0.\ng(x * 4.0) :- f(x), x > 0.0.\n");
    CHECK(z.stats().shapes == 2);
    CHECK(z.stats().folded == 3);
    CHECK(z.lines("g") == Lines{"3", "4.5", "6"});
}

TEST_CASE("datalog shapes: rules come and go by a step", "[datalog][shapes]")
{
    auto in = folded(TAKES + BLEEDING);
    using Deltas = std::vector<std::tuple<std::string, std::string, int>>;
    auto step = [&](std::string_view rules, int w) {
        auto ch = in.rule_changes(rules, w);
        if (!ch) FAIL(to_string(ch.error()));
        auto d = in.step(*ch);
        REQUIRE(d);
        Deltas out;
        for (const auto& x: *d) out.emplace_back(x.rel, std::string(x.tuple[0].s) + " " + std::string(x.tuple[1].s), x.weight);
        return out;
    };
    CHECK(step(SEDATION, 1).empty());   // the rules' own relation is not among the changes
    CHECK(step("takes(\"bob\", \"diazepam\").", 1) == Deltas{{"takes", "bob diazepam", 1}, {"risk", "bob sedation", 1}});
    CHECK(step(BLEEDING, -1) == Deltas{{"risk", "ann bleeding", -1}});
    // A rule is what it says: its variables' names do not matter, a second one is the same.
    CHECK(step("risk(p, \"bleeding\") :- takes(p, \"aspirin\"), takes(p, \"warfarin\").", 1) == Deltas{{"risk", "ann bleeding", 1}});
    CHECK(step(BLEEDING, 1).empty());
    CHECK(step(BLEEDING, -1) == Deltas{{"risk", "ann bleeding", -1}});
    // A rule and the fact it needs in one step.
    CHECK(step("risk(x, \"sleep\") :- takes(x, \"aspirin\"), takes(x, \"tea\").\ntakes(\"ann\", \"tea\").", 1)
          == Deltas{{"takes", "ann tea", 1}, {"risk", "ann sleep", 1}});
    CHECK(in.lines("risk") == Lines{"ann\tsleep", "bob\tsedation"});
}

TEST_CASE("datalog shapes: a rule of a recursion comes and goes", "[datalog][shapes]")
{
    // Reaching along edges of a kind the rules name.
    auto in = folded(".decl e(x: number, k: symbol, y: number)\n.decl r(x: number, y: number)\n"
                     "e(1, \"road\", 2). e(2, \"rail\", 3). e(3, \"road\", 4). e(4, \"road\", 1).\n"
                     "r(x, y) :- e(x, \"road\", y).\nr(x, z) :- r(x, y), e(y, \"road\", z).\n");
    CHECK(in.lines("r") == Lines{"1\t2", "3\t1", "3\t2", "3\t4", "4\t1", "4\t2"});
    auto add = in.rule_changes("r(x, z) :- r(x, y), e(y, \"rail\", z).", 1);
    REQUIRE(add);
    REQUIRE(in.step(*add));
    CHECK(in.size("r") == 12);   // from 1, 3 and 4 everywhere
    auto del = in.rule_changes("r(x, z) :- r(x, y), e(y, \"rail\", z).", -1);
    REQUIRE(del);
    REQUIRE(in.step(*del));
    CHECK(in.lines("r") == Lines{"1\t2", "3\t1", "3\t2", "3\t4", "4\t1", "4\t2"});
}

TEST_CASE("datalog shapes: a rule that cannot be added says why", "[datalog][shapes]")
{
    auto in = folded(TAKES + BLEEDING);
    auto why = [&](std::string_view rule) {
        auto r = in.rule_changes(rule, 1);
        return r ? std::string() : to_string(r.error());
    };
    CHECK_THAT(why("risk(x, \"a\") :- takes(x, \"b\")."), ContainsSubstring("<rule>:1:1: the program has no folded rules of this rule's shape"));
    CHECK_THAT(why("risk(x, \"a\") :- takse(x, \"b\")."), ContainsSubstring("<rule>:1:17: relation 'takse' is not declared"));
    CHECK_THAT(why("risk(x, y) :- takes(x, \"b\")."), ContainsSubstring("variable y in the head is not grounded"));
    CHECK_THAT(why("risk(x, 1) :- takes(x, \"b\")."), ContainsSubstring("1 is a number, not a symbol"));
    CHECK_THAT(why("risk(x \"a\")."), ContainsSubstring("syntax error"));
    CHECK_THAT(why(".decl z(x: number)\n"), ContainsSubstring("only rules and facts can be added"));
    // Nothing of it stays.
    CHECK(in.lines("risk") == Lines{"ann\tbleeding"});
    REQUIRE(in.step({}));
}
