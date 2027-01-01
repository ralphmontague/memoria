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

// Reeve (docs/reeve-design.md), ML1 to ML3: modules, functions, errors and `try`, SQL with
// captured values, relations as values (R1), sets of rules (R2), tasks, a module's own tests,
// its messages, a reopen of a file store.

#include <memoria/deem/library.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/value.hpp>

#include "../../dsl-engine/sql/lib/reeve/ast.hpp"
#include "../../dsl-engine/sql/lib/reeve/rules.hpp"
#include "sql_corpus.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + sql_message(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_context(r.error()));
}

std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + sql_message(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    return out;
}

struct Told {
    std::string state = "none", message, detail, hint, context;
    int position{};
};
Told error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return {};
    return {sqlstate(r.error()), sql_message(r.error()), sql_detail(r.error()), sql_hint(r.error()), sql_context(r.error()), sql_position(r.error())};
}

void module(Database& db, std::string_view text) { exec(db, "create or replace module as $reeve$" + std::string(text) + "$reeve$"); }
Told refused(Database& db, std::string_view text) { return error_of(db, "create or replace module as $reeve$" + std::string(text) + "$reeve$"); }

// The message of a module whose function's body is `body`.
std::string wrong(Database& db, std::string_view body)
{
    const auto t = refused(db, "module w; fn f(a: int) { " + std::string(body) + " }");
    return t.message + (t.hint.empty() ? "" : " (" + t.hint + ")");
}

Database memory()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

}

TEST_CASE("reeve: functions, control flow, values", "[reeve]")
{
    auto db = memory();
    module(db, R"(
module m;
pub schema Item { sku: text, qty: int, note: text? }
const factor = 3;
pub fn add(a: int, b: int) -> int { return a + b; }
pub fn fact(n: int) -> numeric { if n <= 1 { return 1; } return n * fact(n - 1); }
pub fn odd(n: int) {
    let s = 0; let i = 0;
    while true { i = i + 1; if i > n { break; } if i % 2 == 0 { continue; } s = s + i; }
    return s;
}
pub fn count_up() { let c = 0; let inc = fn(by) { c = c + by; return c; }; inc(2); inc(factor); return c; }
pub fn what(d: any) {
    match d {
        @{kind: "a", x} => { return "a ${x}"; }
        @{kind: "b", ..rest} if len(rest) > 1 => { return keys(rest); }
        @{kind: "b", ..} => { return "b"; }
        @[first, ..others] => { return @{first: $first, others: $others}; }
        3 => { return "three"; }
        other => { return other; }
    }
}
pub fn items(l: [Item]) -> [Item] { return @[@{..$i, qty: ${i.qty + 1}} for i in l if i.qty > 0]; }
pub fn squares(n: int) -> [int] { return @[i * i for i in 0..n]; }
pub fn drafted() { let d = draft(); d.a = 1; d.b = "x"; d.a = 2; return d; }
pub fn logic(a: bool, b: bool?) { return @[${a and b}, ${a or b}, ${not a}, ${b == null}]; }
pub fn index(l: [text], i: int) { return l[i]; }
pub fn sums() { let l = @[1, 2, 3.5]; return @[${sum(l)}, ${max(l)}, ${min(3, 2)}, ${sum(@[])}]; }
pub fn each(d: any) { let s = ""; for k, v in d { s = s || "${k}=${v};"; } return s; }
)");
    CHECK(rows(db, "select m.add(2, 3), m.fact(20), m.odd(10), m.count_up()") == "5|2432902008176640000|25|5");
    CHECK(rows(db, R"(select m.what('{"kind":"a","x":7}'), m.what('{"kind":"b","p":1,"q":2}'), m.what('{"kind":"b"}'))") == R"("a 7"|["p", "q"]|"b")");
    CHECK(rows(db, R"(select m.what('[1,2,3]'), m.what('3'), m.what('"z"'))") == R"({"first": 1, "others": [2, 3]}|"three"|"z")");
    CHECK(rows(db, R"(select * from m.items('[{"sku":"A","qty":2},{"sku":"B","qty":0,"note":"n"}]'))") == "A|3|null");
    CHECK(rows(db, "select m.squares(4), m.drafted()") == R"({0,1,4,9}|{"a": 2, "b": "x"})");
    CHECK(rows(db, "select m.logic(true, null), m.logic(false, null)") == "[null, true, false, true]|[false, null, true, true]");
    CHECK(rows(db, "select m.sums(), m.each('{\"a\":1,\"b\":[2]}')") == R"([6.5, 3.5, 2, 0]|"a=1;b=[2];")");

    CHECK(error_of(db, "select m.index(array['a'], 3)").message == "there is no element 3 in an array of 1");
    CHECK(error_of(db, "select m.add(2147483647, 1)").state == "22003");
    CHECK(error_of(db, "select m.add(null, 1)").message == "a: null, int expected");
    CHECK(error_of(db, R"(select m.items('[{"sku":"A","qty":"2"}]'))").message == "l[0].qty: a text (\"2\"), int expected");
    CHECK(error_of(db, R"(select m.items('[{"sku":"A","quantity":2}]'))").message == "l[0].qty: missing, int expected");
    CHECK(error_of(db, R"(select m.items('[{"sku":"A","qty":2,"nots":"x"}]'))").hint == "is `note` meant? `..` at its end allows other fields");
}

TEST_CASE("reeve: errors and try", "[reeve]")
{
    auto db = memory();
    exec(db, "create table log (n int primary key)");
    module(db, R"(
module e;
fn put(n: int) { sql insert into log values ($n); }
pub fn tries() {
    let got = @[];
    for i in @[1, 2, 1, 3] { try { put(i); } catch e { got.push(e.kind); } }
    try { try { put(4); fail("inner", "x", @{a: 1}); } catch e { put(5); fail(e); } } catch e { got.push(e.kind); got.push(e.data); got.push(e.where); }
    return got;
}
pub fn bad() { fail("no_stock", "nothing left", @{sku: "A"}); }
pub fn state() { fail("22012", "by hand"); }
pub fn again() { let e = error_of(fn() { put(9); bad(); }); return @{kind: $e.kind, n: ${count(sql select * from log where n = 9)}}; }
pub fn deep(n: int) { return 1 + deep(n + 1); }
pub fn field(d: any) { return d.nam; }
)");
    CHECK(rows(db, "select e.tries()") == R"(["23505", "inner", {"a": 1}, "Reeve function e.tries line 7"])");
    CHECK(rows(db, "select n from log order by n") == "1\n2\n3");
    const auto t = error_of(db, "select e.bad()");
    CHECK(t.state == "P0001");
    CHECK(t.message == "nothing left");
    CHECK(t.detail == R"({"kind": "no_stock", "data": {"sku": "A"}})");
    CHECK(t.context == "Reeve function e.bad line 10");
    CHECK(error_of(db, "select e.state()").state == "22012");
    CHECK(rows(db, "select e.again()") == R"({"n": 0, "kind": "no_stock"})");
    const auto d = error_of(db, "select e.deep(0)");
    CHECK(d.state == "54001");
    CHECK(d.context == "Reeve function e.deep line 13 (10000 times)");
    CHECK(error_of(db, R"(select e.field('{"name": 1}'))").hint == "is `name` meant?");
}

TEST_CASE("reeve: relations are values", "[reeve]")
{
    auto db = memory();
    exec(db, "create table road (a text, b text, km int); insert into road values ('Riga','Tartu',250),('Tartu','Tallinn',190),('Oslo','Bergen',460)");
    module(db, R"(
module r;
pub fn longer(t: relation, km: int) { return sql select * from $t where km > $km; }
pub fn from_a(x: text) { let far = longer(table("road"), 200); return sql select b, km from $far f where f.a = $x; }
pub fn composed(d: int) { let q = sql select a, km from road; for i in 0..d { q = sql select a, km + $i as km from $q where km <> $i; } return value(sql select sum(km) from $q); }
pub fn docs(l: any) { return value(sql select sum(qty * price) from $l where qty > ${1}); }
pub fn late() { let q = sql select count(*) from road; sql insert into road values ('x', 'y', 1); let n = value(q); sql delete from road where a = 'x'; return n; }
pub fn kept() { let q = keep(sql select a from road); sql delete from road where a = 'Oslo'; return len(q); }
pub fn writes() { sql insert into road values ('w', 'w', 1); return 1; }
pub fn by_query() { return value(sql select r.writes()); }
pub fn returned() { return @[x.b for x in sql update road set km = km + 1 where a = 'Riga' returning b, km]; }
pub fn many() { return value(sql select a from road); }
pub fn text_(x: text) { return rows(sql_text("select km from road where a = $1 -- $1", @[$x])); }
pub fn text_writes() { return sql_text("delete from road where km > $1", @[100000]); }
pub fn plain() { let q = sql select a from road; return value(sql with road as (select 'wrong' as a) select count(*) from $q where a = 'wrong'); }
pub fn plain_table() { let t = table("road"); return value(sql with road as (select 'wrong' as a) select count(*) from $t, road w where w.a = 'wrong'); }
pub fn plain_in() { let q = sql select a from road; return value(sql with recursive road as (select 'wrong' as a) select count(*) from road r where r.a in (select a from $q x)); }
pub fn plain_own() { let q = sql with road as (select 'own' as a) select a from road; return value(sql with road as (select 'wrong' as a) select max(q.a || r.a) from $q q, road r); }
pub fn plain_view() { let q = sql select a from riga; return value(sql with road as (select 'wrong' as a) select count(*) from $q, road); }
pub fn plain_writes() { let q = sql select a from road; return sql with road as (select 'wrong' as a) insert into seen select a from $q; }
pub rules same(road: relation) { twice(a) :- road(a), road(a). }
pub fn from_query(x: text) { let q = sql select a from road; let t = table("seen");
    let n = sql insert into $t select a from $q where exists (select from $q z where z.a = $x);
    n = n + sql { update only $t set a = seen.a || '!' from $q z where seen.a = z.a and z.a = $x };
    return @[$n, ${sql delete from $t using $q z where seen.a = z.a || '!'}]; }
pub fn empty() { let a = @[]; return count(sql select x from unnest($a) x); }
pub fn empty_ints(a: [int]) { return value(sql select pg_typeof(array_agg(x + 1))::text from unnest($a) x); }
pub fn empty_any() { let a = @[]; return count(sql select 1 from road where km = any($a)); }
pub fn into_query() { let q = sql select a from road; return sql insert into $q values ('x'); }
pub fn plain_rules() { let q = sql select a from road; return value(sql with road as (select 'wrong' as a), reeve_in_1 as (select 1 as a) select count(*) from ${same(q).twice} t, road); }
pub fn into_(n: text) { let t = table(n); sql create table if not exists $t (a int); sql insert into $t values (1), (2); return count(t); }
)");
    // R1: a composed query gives what the query written at once gives.
    CHECK(rows(db, "select r.from_a('Riga')") == R"([{"b": "Tartu", "km": 250}])");
    CHECK(rows(db, "select r.composed(3)") == rows(db, "select to_jsonb(sum(km + 0 + 1 + 2)) from road where km <> 0 and km <> 1 and km + 1 <> 2"));
    CHECK(rows(db, R"(select r.docs('[{"qty":2,"price":1.5},{"qty":1,"price":9},{"qty":3,"price":2}]'))") == "9.0");
    // A captured query's names are its own: the outer query's WITH does not reach them.
    CHECK(rows(db, "select r.plain(), r.plain_table(), r.plain_in(), r.plain_own()") == "0|3|0|\"ownwrong\"");
    exec(db, "create view riga as with road as (select * from public.road) select a from road where a = 'Riga'; create table seen (a text)");
    CHECK(rows(db, "select r.plain_view(), r.plain_writes(), r.plain_rules()") == "1|3|3");
    // A statement that writes reads queries, and writes to tables only.
    exec(db, "truncate seen");
    CHECK(rows(db, "select r.from_query('Riga')") == "[4, 1]");
    CHECK(error_of(db, "select r.into_query()").message == "a query is no table to write to or to make");
    // An empty array has the type it was checked as, or that of texts.
    CHECK(rows(db, "select r.empty(), r.empty_ints('{}'), r.empty_any()") == "0|\"integer[]\"|0");
    CHECK(rows(db, "select r.late()") == "4");      // read where it is used
    CHECK(rows(db, "select r.returned()") == R"(["Tartu"])");
    CHECK(rows(db, "select r.kept()") == "3");
    CHECK(rows(db, "select r.text_('Riga'), r.text_writes()") == R"([{"km": 251}]|0)");
    CHECK(rows(db, "select r.into_('Some Table')") == "2");
    CHECK(rows(db, "select count(*) from \"Some Table\"") == "2");
    CHECK(rows(db, "select r.writes()") == "1");
    const auto t = error_of(db, "select r.by_query()");
    CHECK(t.state == "25006");
    CHECK(t.message == "a function called by a query executes INSERT, and a relation does not write");
    CHECK(error_of(db, "select r.many()").message == "`value` wants one row, and there are more");
}

TEST_CASE("reeve: a value that a query gives back as it is", "[reeve]")
{
    auto db = memory();
    module(db, R"(
module b;
pub fn doc_(x: any) { return value(sql select $x::jsonb); }
pub fn list(x: any) { return value(sql select $x); }
pub fn each(x: any) { let s = @[]; for r in sql select $x::jsonb as j { s.push(r.j); } return s; }
pub fn first_(x: any) { return rows(sql select $x::jsonb as j); }
test "back" {
    let l = @["abcdefghijklmnopqrstuvwxyz abcdefghijklmnopqrstuvwxyz", "x"];
    assert(doc_(@{a: 1}) == @{a: 1});
    assert(list(l) == l);
    assert(each(@{a: $l}) == @[@{a: $l}]);
    assert(first_(@{a: $l}) == @[@{j: @{a: $l}}]);
}
)");
    CHECK(rows(db, "select * from b.test()") == "back|t|null");
}

TEST_CASE("reeve: a value whose parts stand in many places", "[reeve]")
{
    auto db = memory();
    module(db, R"(
module d;
pub schema Tree { kids: [Tree] }
fn twice(n) { let a = @[1]; for i in 0..n { a = @[$a, $a]; } return a; }
pub fn same(n: int) { return twice(n) == twice(n); }
pub fn tree(n: int) { let a = @{kids: @[]}; for i in 0..n { a = @{kids: @[$a, $a]}; } let t = a as Tree; return len(t.kids); }
)");
    CHECK(rows(db, "select d.same(10), d.tree(10)") == "true|2");
    // 2^40 of them: a comparison ends when it is told to, a value of a type has a bound.
    exec(db, "set statement_timeout = 200");
    CHECK(error_of(db, "select d.same(40)").state == "57014");
    CHECK(error_of(db, "select d.tree(40)").state == "57014");
    exec(db, "set statement_timeout = 0");
    const auto t = error_of(db, "select d.tree(40)");
    CHECK((t.state == "54000" && t.message == "a value of a type takes more than 1024 MiB"));
}

TEST_CASE("reeve: a captured query's names in statements that write", "[reeve]")
{
    // The statement's WITH has the name of the table that the captured query reads. UPDATE .. FROM, DELETE .. USING and
    // MERGE are bound by queries made of theirs, in documents of their own.
    auto db = memory();
    exec(db, "create table c (k int, v int); insert into c values (1, 10), (2, 20); create table t (k int primary key, a int)");
    auto after = [&](const std::string& statement) {
        exec(db, "delete from t; insert into t values (1, 0), (2, 0), (3, 0)");
        exec(db, "create or replace module w as $$ module w;\npub fn f() { let x = sql select k, v from c; sql with c as (select 3 as k, 99 as v) " + statement + "; } $$");
        rows(db, "select w.f()");
        return rows(db, "select string_agg(k || ':' || coalesce(a::text, '-'), ' ' order by k) from t");
    };
    CHECK(after("insert into t select x.k + 10, x.v from $x x") == "1:0 2:0 3:0 11:10 12:20");
    CHECK(after("insert into t values (1, 5) on conflict (k) do update set a = (select max(x.v) from $x x)") == "1:20 2:0 3:0");
    CHECK(after("update t set a = x.v from $x x where x.k = t.k") == "1:10 2:20 3:0");
    CHECK(after("update t set a = c.v from c, $x x where c.k = t.k and x.k = 1") == "1:0 2:0 3:99");
    CHECK(after("update t set a = (select x.v from $x x where x.k = t.k)") == "1:10 2:20 3:-");
    CHECK(after("delete from t using $x x where x.k = t.k") == "3:0");
    CHECK(after("merge into t using $x x on x.k = t.k when matched then update set a = x.v") == "1:10 2:20 3:0");
    CHECK(after("merge into t using c on c.k = t.k when matched then update set a = (select max(x.v) from $x x)") == "1:0 2:0 3:20");
    CHECK(after("merge into t using (select 9 as k) z on z.k = t.k when not matched then insert values (z.k, (select max(x.v) from $x x))") == "1:0 2:0 3:0 9:20");
    CHECK(after(", d as (update t set a = x.v from $x x where x.k = t.k returning t.k) select count(*) from d") == "1:10 2:20 3:0");
}

TEST_CASE("reeve: a statement that writes knows its values' types", "[reeve]")
{
    auto db = memory();
    exec(db, "create table t(n bigint)");
    module(db, "module m; pub fn f(x) { let b = @{a: 10.5}; sql insert into t values (($b.a * 100)::bigint); sql insert into t select ($x.a * 100)::bigint; sql update t set n = n + ($b.a * 2)::int; sql delete from t where n < $b.a * 2; }");
    exec(db, "select m.f('{\"a\": 10.5}')");
    CHECK(rows(db, "select * from t") == "1071\n1071");
}

TEST_CASE("reeve: sets of rules", "[reeve]")
{
    auto db = memory();
    exec(db, "create table road (a text, b text); insert into road values ('Riga','Tartu'),('Tartu','Tallinn'),('Oslo','Bergen')");
    module(db, R"(
module g;
pub rules routes(road: relation) {
    reach(a, b) :- road(a, b).
    reach(a, c) :- reach(a, b), road(b, c).
    degree(a, n) :- road(a, _), n = count : { road(a, _) }.
}
rules from_(road: relation, x: text) { r(b) :- road($x, b).  r(c) :- r(b), road(b, c).  s(cat(b, ${"!" || x})) :- r(b). }
pub fn all_() -> [text] { let ok = routes(sql { select a, b from road }).reach; return @[r.a || "-" || r.b for r in sql select * from $ok order by 1, 2]; }
pub fn degrees() { return rows(sql select * from ${routes(table("road")).degree} order by a); }
pub fn there(x: text) -> [text] { let f = from_(table("road"), x); return @[r.b for r in sql select * from ${f.r} order by b]; }
pub fn marked(x: text) { return rows(from_(table("road"), x).s); }
pub fn of_docs() { return count(routes(@[@{a: "p", b: "q"}, @{a: "q", b: "s"}]).reach); }
pub fn none() { return routes(table("road")).reached; }
)");
    // R2: what the same program gives in SQL.
    CHECK(rows(db, "select unnest(g.all_())")
          == rows(db, "select a || '-' || b from (datalog $$.table road(a not null, b not null)\n.decl reach(a: symbol, b: symbol)\n.output reach\nreach(a, b) :- road(a, b).\nreach(a, c) :- reach(a, b), road(b, c).$$) x order by a, b"));
    CHECK(rows(db, "select g.degrees()") == R"([{"a": "Oslo", "n": 1}, {"a": "Riga", "n": 1}, {"a": "Tartu", "n": 1}])");
    CHECK(rows(db, "select g.there('Riga'), g.of_docs()") == "{Tallinn,Tartu}|3");
    CHECK(rows(db, "select jsonb_array_length(g.marked('Riga'))") == "2");
    CHECK(error_of(db, "select g.none()").hint == "is `reach` meant?");
    exec(db, "insert into road values ('Riga', null)");
    const auto t = error_of(db, "select g.degrees()");
    CHECK(t.state == "22004");
    CHECK(t.message == "a null in the column `b` of `road`, which is given to rules");
}

TEST_CASE("reeve: tasks and transactions", "[reeve]")
{
    auto db = memory();
    exec(db, "create table log (n int primary key, what text)");
    module(db, R"(
module t;
pub task many(n: int) { for i in 0..n { sql insert into log values ($i, 'task'); } fail("end", "the task fails"); }
pub task joined() {
    transaction { sql insert into log values (200, 'a'); try { sql insert into log values (200, 'b'); } catch e { } sql insert into log values (201, 'c'); }
    try { sql insert into log values (201, 'd'); } catch e { sql insert into log values (202, 'e'); }
    try { transaction { sql insert into log values (203, 'f'); fail("x", "y"); } } catch e { }
}
test "a task leaves nothing" { joined(); assert(count(sql select * from log where n >= 200) == 3); }
)");
    CHECK(rows(db, "select * from t.test()") == "a task leaves nothing|t|null");
    CHECK(rows(db, "select count(*) from log") == "0");
    CHECK(error_of(db, "call t.many(3)").message == "the task fails");
    CHECK(rows(db, "select n from log order by n") == "0\n1\n2");     // each statement was a transaction
    exec(db, "call t.joined()");
    CHECK(rows(db, "select n, what from log where n >= 200 order by n") == "200|a\n201|c\n202|e");
    exec(db, "delete from log; begin");
    CHECK(error_of(db, "call t.many(1)").state == "2D000");
    exec(db, "rollback");
}

TEST_CASE("reeve: modules in the catalog", "[reeve]")
{
    auto db = memory();
    exec(db, "create table people (name text)");
    module(db, "module a.b; pub schema P { name: text } pub const n = 2 + 3; pub fn f(p: P) { return p.name; } fn closed() { return 1; } pub fn g(t: relation) { return count(t); }");
    module(db, R"(module c; use a.b as x; use a.b;
pub fn h() { return @{f: ${x.f(@{name: "Ann"})}, n: ${b.n}, g: ${x.g(table("people"))}}; }
pub fn i() { return x.closed(); }
pub fn j() { return x.ff(1); }
test "holds" { assert(1 == 1); }
test "does not" { assert(1 == 2, "one is not two"); })");
    CHECK(rows(db, "select c.h()") == R"({"f": "Ann", "g": 0, "n": 5})");
    CHECK(error_of(db, "select c.i()").message == "`closed` is closed in the module `a.b`");
    CHECK(error_of(db, "select c.j()").state == "42883");
    CHECK(rows(db, "select test, ok, error->>'message' from c.test()") == "holds|t|null\ndoes not|f|one is not two");
    CHECK(rows(db, "select p.proname, l.lanname from pg_proc p join pg_language l on l.oid = p.prolang where p.pronamespace = '\"a.b\"'::regnamespace order by 1") == "f|reeve\nmodule|reeve\ntest|reeve");
    CHECK(rows(db, "select left(c.module(), 9)") == "module c;");

    CHECK(error_of(db, "create module as $$module c;$$").message == "the module `c` exists already");
    CHECK(error_of(db, "create module d as $$module c;$$").message == "the text is of the module `c`, and the statement says `d`");
    CHECK(refused(db, "module q; use nowhere;").message == "line 1:15: there is no module `nowhere`");
    // A change: what is gone goes, another signature is made anew.
    module(db, "module c; pub fn h(a: int) -> int { return a; }");
    CHECK(rows(db, "select c.h(4)") == "4");
    CHECK(error_of(db, "select c.i()").state == "42883");
    exec(db, "create view v as select c.h(1) as x");
    CHECK(error_of(db, "create or replace module as $$module c;$$").state == "2BP01");
    CHECK(rows(db, "select x from v") == "1");
    exec(db, "drop view v; drop module c; drop module if exists c");
    CHECK(error_of(db, "drop module c").state == "3F000");
    CHECK(rows(db, "select count(*) from pg_namespace where nspname = 'c'") == "0");
}

TEST_CASE("reeve: messages", "[reeve]")
{
    auto db = memory();
    CHECK(wrong(db, "retrun a;").starts_with("line 1:26: there is no `retrun` here"));
    CHECK(wrong(db, "return b;") == "line 1:33: there is no `b` here");
    CHECK(wrong(db, "let count_ = a; return cuont_;") == "line 1:49: there is no `cuont_` here (is `count_` meant?)");
    CHECK(wrong(db, "insert into t values (1);") == "line 1:26: SQL begins with the word `sql` (write `sql insert into ..`)");
    CHECK(wrong(db, "sql select 1;").find("goes nowhere") == std::string::npos);
    CHECK(wrong(db, "sql selec 1;").starts_with("line 1:30: SQL: syntax error"));
    CHECK(wrong(db, "return @{$a};") == "line 1:35: a field's name expected, not `$a` (write a: $a)");
    CHECK(wrong(db, "return nosuch(1);").starts_with("line 1:33: there is no function `nosuch`, neither here nor in SQL"));
    CHECK(wrong(db, "return sql select $q$it's$q$;") == "line 1:44: a text of SQL with a tag is not known in a module (write $$ .. $$)");
    CHECK(wrong(db, "transaction { }").starts_with("line 1:26: a function runs in the transaction of its caller"));
    // Several at once, each at its place.
    const auto t = refused(db, "module w;\nfn f() { return x; }\nfn g() { return y; }");
    CHECK(t.message == "line 2:17: there is no `x` here (and 1 more)");
    CHECK(t.detail == "line 2:17: there is no `x` here\nline 3:17: there is no `y` here");
    CHECK(t.position == int(std::string("create or replace module as $reeve$module w;\nfn f() { return ").size()) + 1);
    CHECK(rows(db, "select count(*) from pg_proc p join pg_language l on l.oid = p.prolang where lanname = 'reeve'") == "0");
}

namespace {

std::string read(const std::filesystem::path& p)
{
    std::ifstream in(p);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}
std::string trimmed(std::string s)
{
    while (!s.empty() && std::isspace(uint8_t(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(uint8_t(s[i]))) i++;
    return s.substr(i);
}

}

// G1 (docs/reeve-design.md, 13): what a client's SQL is, a module's SQL is. The parser is the
// same one, so the law is that a statement is cut out of the module as it stands.
TEST_CASE("reeve: G1, the SQL corpus in a module", "[reeve][g1]")
{
    size_t taken = 0, refused_ = 0;
    std::string bad;
    size_t wrong_ = 0;
    for (const auto& d: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (d.path().extension() != ".sql") continue;
        for (const auto& raw: sql_corpus::statements(read(d.path()))) {
            const std::string s = trimmed(raw);
            auto alone = parse_sql(s);
            if (!alone || alone->size() != 1) continue;
            for (const bool braces: {false, true}) {
                const std::string text = braces ? "module g; fn f() { let x = sql { " + s + " }; }" : "module g; fn f() { let x = sql " + s + "; }";
                const auto m = reeve::parse_module(text);
                if (m.module) {
                    const auto& p = m.module->fns[0]->body[0]->e->sql[0];
                    if (p.captures.empty() && trimmed(p.parts[0]) == s) {
                        taken++;
                        continue;
                    }
                }
                else if (const auto& e = m.errors[0].what; e.starts_with("a function runs in the transaction") || e.starts_with("a module has no prepared")
                         || e.starts_with("this statement is a client's") || e == "SQL's numbered parameters are not known in a module"
                         || e == "a text of SQL with a tag is not known in a module") {
                    refused_++;
                    continue;
                }
                if (++wrong_ <= 12) bad += s.substr(0, 300) + "\n    -> " + (m.module ? "cut otherwise" : m.errors[0].what) + "\n";
            }
        }
    }
    INFO(taken << " taken, " << refused_ << " refused, " << wrong_ << " wrong\n" << bad);
    CHECK(wrong_ == 0);
    CHECK(taken > 10000);
}

// The same for Datalog: a program in `rules { .. }` has the declarations, the rules and the
// types that it has alone. Its files are taken out first: rules in a module read none.
TEST_CASE("reeve: G1, the Datalog corpus in a module", "[reeve][g1]")
{
    static const std::regex io(R"((^|\n)[ \t]*\.(input|output|printsize)\b[^\n(]*(\([^)]*\))?)");
    size_t taken = 0, refused_ = 0, wrong_ = 0;
    std::string bad;
    for (const auto& d: std::filesystem::recursive_directory_iterator(MEMORIA_DATALOG_CORPUS)) {
        if (d.path().extension() != ".dl") continue;
        const std::string s = std::regex_replace(read(d.path()), io, "$1");
        auto alone = parse_datalog(s);
        if (!alone) continue;
        const auto m = reeve::parse_module("module g; rules r {\n" + s + "\n}");
        std::string why;
        if (!m.module) {
            why = m.errors[0].what;
            // `$Nil`, a constructor without parentheses, is a capture (4.6).
            if (std::regex_search(s, std::regex(R"(\$[A-Za-z_]\w*(?!\w|\s*\())"))) {
                refused_++;
                continue;
            }
        }
        else if (auto inside = parse_datalog(reeve::rules_text(m.module->rules[0]).text); !inside) why = sql_message(inside.error());
        else if (inside->rels.size() != alone->rels.size() || inside->rules.size() != alone->rules.size() || inside->records.size() != alone->records.size() || inside->adts.size() != alone->adts.size()) why = "another program";
        else {
            taken++;
            continue;
        }
        if (++wrong_ <= 40) bad += d.path().filename().string() + ": " + why.substr(0, 200) + "\n";
    }
    INFO(taken << " taken, " << refused_ << " refused, " << wrong_ << " wrong\n" << bad);
    CHECK(wrong_ == 0);
    CHECK(taken > 100);
}

// The programs of docs/reeve-brief.md: what models are shown has to be true.
TEST_CASE("reeve: the brief's programs", "[reeve]")
{
    std::ifstream in(MEMORIA_REEVE_BRIEF);
    REQUIRE(in);
    std::stringstream all;
    all << in.rdbuf();
    const std::string s = all.str();
    auto db = memory();
    db.set_library(deem::library());
    size_t n = 0;
    for (size_t at = s.find("```\nmodule "); at != std::string::npos; at = s.find("```\nmodule ", at + 1)) {
        const size_t from = at + 4, to = s.find("```", from);
        module(db, s.substr(from, to - from));
        n++;
    }
    CHECK(n == 7);
    exec(db, "create table orders (id int, customer text, note text); create table lines (order_id int, sku text, qty int, price numeric); create table stock (sku text, amount int)");
    CHECK(rows(db, "select * from orders.test()") == "an order without stock leaves nothing|t|null");
    exec(db, "insert into stock values ('A1', 5)");
    CHECK(rows(db, R"(select orders.accept('{"kind":"order","body":{"id":1,"customer":"Ann","items":[{"sku":"A1","qty":2,"price":2.5}]}}'))") == R"({"ok": true, "total": 5.0})");
    CHECK(rows(db, "select amount from stock") == "3");
    CHECK(rows(db, R"(select orders.accept('{"kind":"cancel","id":1}'))") == R"({"ok": true})");
    CHECK(rows(db, "select amount from stock") == "5");
    CHECK(rows(db, "select imports.prepare() is null") == "t");
    CHECK(rows(db, R"(select imports.load('[{"email":"a@b","born":"2000-01-02","tags":["x"]},{"email":"c"}]', 5))") == R"({"bad": 1, "read": 2})");
    CHECK(rows(db, "select email, born, tags from people") == "a@b|2000-01-02|{x}");
    CHECK(rows(db, "select line, why from rejected") == "2|born: missing, date expected");
}

// The programs of examples/reeve run, and their own tests hold. What needs an actor or a
// service may say that there is none yet, and nothing else.
TEST_CASE("reeve: the examples", "[reeve]")
{
    size_t n = 0, tests = 0;
    const std::string brief = read(MEMORIA_REEVE_BRIEF);
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_REEVE_EXAMPLES)) {
        if (f.path().extension() != ".sql") continue;
        INFO(f.path().filename().string());
        const std::string s = read(f.path());
        auto db = memory();
        db.set_library(deem::library());
        const size_t at = s.find("create module ") + 14, body = s.find("$reeve$", at) + 8, end = s.rfind("$reeve$;") + 8;
        exec(db, s.substr(0, end));
        const std::string name = s.substr(at, s.find(' ', at) - at);
        n++;
        if (s.contains("From docs/reeve-brief.md.")) CHECK(brief.contains("```\n" + s.substr(body, end - 8 - body) + "```"));
        auto st = db.prepare("select test, ok, error->>'message' from " + name + ".test()");
        REQUIRE(st);
        while (true) {
            auto more = st->step();
            REQUIRE(more);
            if (!*more) break;
            tests++;
            if (*format(st->column(1)) == "t") continue;
            INFO(*format(st->column(0)));
            const std::string why(format(st->column(2)).value_or(""));
            CHECK(why == "");
        }
        exec(db, s.substr(end));   // the calls after the module
    }
    CHECK(n == 31);
    CHECK(tests == 36);
}

TEST_CASE("reeve: rows taken stand in FROM as they were", "[reeve]")
{
    auto db = memory();
    exec(db, "create table every_ (i int, s smallint, b bigint, n numeric, r real, d float8, t text, v varchar(10), c char(4), o boolean, y date, w timestamptz, u uuid, x bytea, j json, k jsonb, a int[], z text[], e interval)");
    exec(db, "insert into every_ values (1, 2, 3, 4.50, 0.1, 1e300, 'a\"b', 'v', 'c', true, '2026-12-27', '2026-12-27 10:00+00', '00000000-0000-0000-0000-000000000001', '\\x00ff', '{\"q\": 1}', '[1, 2]', '{1,NULL,3}', '{}', '2 days'); insert into every_ (i) values (null)");
    module(db, R"(module m;
pub fn same() -> bigint {
    let q = keep(sql select * from every_);
    return value(sql select count(*) from $q x full join every_ y on x.i is not distinct from y.i
        where (x.s, x.b, x.n::text, x.r, x.d, x.t, x.v, x.c, x.o, x.y, x.w, x.u, x.x, x.k, x.a, x.z, x.e, x.j::text)
           is distinct from (y.s, y.b, y.n::text, y.r, y.d, y.t, y.v, y.c, y.o, y.y, y.w, y.u, y.x, y.k, y.a, y.z, y.e, y.j::jsonb::text)) as bigint;
}
pub fn made() {
    let q = @[@{a: 1, b: "x"}, @{b: "y", c: 2.5}, @{a: 3000000000, c: @{d: null}}];
    return rows(sql select a, b, c from $q order by b nulls last);
}
pub fn twice(n: int) {
    let q = keep(sql select g from generate_series(1, $n) g);
    let r = value(sql select count(*) from $q p join $q s on p.g = s.g);
    if n > 1 { return @[$r, ${twice(n - 1)}]; }
    return r;
}
)");
    CHECK(rows(db, "select m.same()") == "0");
    CHECK(rows(db, "select m.made()") == R"([{"a": 1, "b": "x", "c": null}, {"a": null, "b": "y", "c": 2.5}, {"a": 3000000000, "b": null, "c": {"d": null}}])");
    CHECK(rows(db, "select m.twice(3)") == "[3, [2, 1]]");
    CHECK(error_of(db, "select * from reeve_rows(1::bigint) as x(a int)").message == "reeve_rows is for the statements that Reeve makes");
    module(db, "module n;\npub fn odd() { let q = @[@{a: 1}]; return rows(sql select * from $q p, reeve_rows(1::bigint) as x(a text)); }");
    CHECK(error_of(db, "select n.odd()").state == "22023");
}

TEST_CASE("reeve: a module after a reopen", "[reeve]")
{
    const auto path = std::filesystem::temp_directory_path() / std::format("memoria_reeve_{}.db", ::getpid());
    std::filesystem::remove(path);
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        module(*db, "module m; pub fn f(a: int) -> int { return a * 2; } pub task t() { } ");
    }
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        CHECK(rows(*db, "select m.f(21)") == "42");
        exec(*db, "call m.t()");
    }
    std::filesystem::remove(path);
}

// docs/heap-stack-design.md, HS3. So many values in one another ended the process: they were destroyed by recursion.
TEST_CASE("reeve: values in values, as deep as a program makes them", "[reeve]")
{
    auto db = memory();
    module(db, R"(
module d;
pub schema Tree { kids: [Tree], n: int? }
fn arrays(n) { let a = @[]; for i in 0..n { a = @[$a]; } return a; }
pub fn nest(n: int) -> int { return len(arrays(n)); }
pub fn docs(n: int) -> int { let a = @{z: 1}; for i in 0..n { a = @{k: $a}; } return len(a); }
pub fn drafts(n: int) -> int { let a = @{z: 1}; for i in 0..n { let d = draft(); d.a = a; a = d; } return len(a); }
pub fn fns(n: int) -> int { let f = fn() { return 0; }; for i in 0..n { let g = f; f = fn() { return g; }; } return 1; }
pub fn queries(n: int) -> int { let q = sql select 1 as a; for i in 0..n { let p = q; q = sql select * from $p; } return 1; }
pub fn same(n: int) -> bool { return arrays(n) == arrays(n); }
pub fn other(n: int) -> bool { return arrays(n) == arrays(n + 1); }
pub fn text(n: int) -> int { return len("${arrays(n)}"); }
pub fn wide(n: int) -> int { let a = @[1]; for i in 0..n { a = @[$a, $a]; } return len("${a}"); }
fn trees(n, last) { let t = last; for i in 0..n { t = @{kids: @[$t]}; } return t; }
pub fn tree(n: int) -> int { let t = trees(n, @{kids: @[], n: 5}) as Tree; for i in 0..n { t = t.kids[0]; } return t.n; }
pub fn no_tree(n: int) -> int { let t = trees(n, @{kids: 3}) as Tree; return 1; }
pub actor basket {
    pub event put(x: any);
    pub state sizes(n: int);
    on put(x) { sql insert into sizes values (${len("${x}")}); }
    pub fn size() -> int { return value(sql select coalesce(sum(n), 0) from sizes); }
}
test "a deep message" { let b = basket.new(); send b.put(arrays(2000)); pass(interval("1 second")); assert(ask b.size() == 4002, "${ask b.size()}"); }
)");
    for (const auto* f: {"nest", "docs", "drafts", "fns", "queries"}) {
        INFO(f);
        CHECK(rows(db, std::format("select d.{}(1500000)", f)) == "1");
    }
    CHECK(rows(db, "select d.same(300000), d.other(300000), d.text(300000), d.tree(20000)") == "t|f|600002|5");
    CHECK(rows(db, "select d.tree(3), d.same(0), d.same(1)") == "5|t|t");
    // The place of a fault is told as before.
    const auto refused = [&](std::string_view sql) {
        auto r = db.exec(sql);
        return r ? std::string() : sqlstate(r.error()) + " " + sql_message(r.error());
    };
    CHECK(refused("select d.no_tree(2)").contains("kids[0].kids[0].kids: an int, [Tree] expected"));
    CHECK(refused("select d.no_tree(20000)").starts_with("42804 kids[0].kids[0]."));
    CHECK(refused("select d.no_tree(20000)").ends_with("..: an int, [Tree] expected"));
    CHECK(refused("select d.wide(40)").starts_with("54000 "));
    CHECK(rows(db, "select ok, error->>'message' from d.test()") == "t|null");
}

// `@[]` is an array of what the statement takes at its place, and the statement runs once.
TEST_CASE("reeve: an empty array in SQL", "[reeve]")
{
    auto db = memory();
    exec(db, "create table j(n int, v jsonb); create table a(n int, v int[]); create table t(n int, v text)");
    auto told = [&](std::string_view body) -> std::string {
        auto r = db.exec("do $r$ let x = @[]; " + std::string(body) + " $r$ language reeve");
        return r ? "" : sqlstate(r.error()) + " " + sql_message(r.error());
    };
    CHECK(told("sql insert into j select 1, to_jsonb($x); sql insert into j values (2, jsonb_build_object('a', $x)), (3, jsonb_build_array($x, 1));") == "");
    CHECK(rows(db, "select v from j order by n") == "[]\n{\"a\": []}\n[[], 1]");
    // As with an array that has something: it is no document by itself. It was `{}`.
    CHECK(told("sql insert into j values (4, $x);") == "42804 column \"v\" is of type jsonb but expression is of type text[]");
    CHECK(told("sql insert into j select 4, $x;") == "42804 column \"v\" is of type jsonb but expression is of type text[]");
    CHECK(told("sql update j set v = $x;") == "42804 column \"v\" is of type jsonb but expression is of type text[]");
    CHECK(told("sql insert into a values (1, $x); sql insert into a select 2, $x; sql update a set v = $x where n = 2;") == "");
    CHECK(rows(db, "select n, v, cardinality(v) from a order by n") == "1|{}|0\n2|{}|0");
    CHECK(told("let n = value(sql select count(*) from a where n = any($x)); let c = count(sql select * from unnest($x) u); let k = value(sql select cardinality($x || $x)); let s = \"${n} ${c} ${k}\"; sql insert into t values (1, $s);") == "");
    CHECK(rows(db, "select v from t") == "0 0 0");

    // One run, whatever it ends with: what failed was run once more, with an array of texts, and that run went well.
    exec(db, "create sequence s; create table log(n int); create table w(n int, v text[]);"
             "create function touch() returns trigger language plpgsql as $$ begin insert into log values (new.n); if nextval('s') = 2 then raise exception 'the second'; end if; return new; end $$;"
             "create trigger tr before insert on w for each row execute function touch()");
    CHECK(told("sql insert into w select g, $x from generate_series(1, 3) g;") == "P0001 the second");
    CHECK(rows(db, "select (select count(*) from w), (select count(*) from log), (select last_value from s)") == "0|0|1");
    exec(db, "create procedure pay(v int[]) language plpgsql as $$ begin insert into log values (cardinality(v)); if nextval('s') = 1 then raise exception 'paid'; end if; end $$");
    CHECK(told("sql call pay($x);") == "P0001 paid");
    CHECK(rows(db, "select (select count(*) from log), (select last_value from s)") == "0|1");
}
