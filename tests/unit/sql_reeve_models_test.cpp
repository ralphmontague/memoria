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


// Reeve for models (docs/reeve-design.md, 11): a piece of code tried and undone, its report, DO,
// a run's steps, an item put into a module.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <format>
#include <random>
#include <string>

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
std::string error(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    return r ? std::string("none") : sqlstate(r.error()) + " " + sql_message(r.error());
}
// A piece tried: what of its report the path gives.
std::string tried(Database& db, std::string_view code, std::string_view path = "$.value")
{
    return rows(db, std::format("select jsonb_path_query_array(reeve_try($reeve${}$reeve$), '{}')", code, path));
}
void module(Database& db, std::string_view text) { exec(db, "create or replace module as $reeve$" + std::string(text) + "$reeve$"); }

Database shop(std::optional<StoreKind> kind = {}, const std::string& path = {})
{
    auto db = kind ? Database::open(path, *kind) : Database::open();
    REQUIRE(db);
    exec(*db, "create table orders (id int primary key, who text not null, sum numeric, note text)");
    exec(*db, "create table log (what text)");
    exec(*db, "insert into orders values (1, 'ann', 10, null), (2, 'bob', 20, 'x'), (3, 'cat', 30, null)");
    module(*db, R"(
module shop;
pub schema Item { sku: text, qty: int }
fn half(n: int) { return n / 2; }
pub fn total(who: text) -> numeric {
    return value(sql select coalesce(sum(o.sum), 0) from orders o where o.who = $who);
}
// Takes an order.
pub fn take(id: int, items: [Item]) {
    let n = 0;
    for x in items {
        let each = x.qty * 2;
        n = n + 100 / x.qty;
    }
    sql insert into orders values ($id, 'new', $n);
    return n;
}
pub task nightly() { sql insert into log values ('one'); sql insert into log values ('two'); }
test "half" { assert(half(4) == 2, "half of 4"); }
)");
    return std::move(*db);
}

}

TEST_CASE("reeve: a piece of code is tried and undone", "[reeve]")
{
    auto db = shop();
    // Its value: the last expression's, return's, a query's rows.
    CHECK(tried(db, "1 + 2") == "[3]");
    CHECK(tried(db, "let a = 2; let b = a * 3; b + 1;") == "[7]");
    CHECK(tried(db, "for x in @[1, 2, 3] { if x == 2 { return x; } }") == "[2]");
    CHECK(tried(db, "sql select id, who from orders order by id limit 2") == R"([[{"id": 1, "who": "ann"}, {"id": 2, "who": "bob"}]])");
    CHECK(tried(db, "sql insert into log values ('a'), ('b')") == "[2]");
    CHECK(tried(db, "let x = 1; x = 2;") == "[null]");
    CHECK(rows(db, "select count(*) from log") == "0");
    // Declarations among the statements; the database's modules without `use`.
    CHECK(tried(db, R"(
fn twice(x) { return x * 2; }
schema P { a: int }
const k = 10;
rules up(r: relation) { p(a, b) :- r(a, b). p(a, c) :- p(a, b), r(b, c). }
let p = @{a: 4} as P;
@[${twice(p.a)}, $k, ${count(up(sql { select * from (values (1, 2), (2, 3)) v(a, b) }).p)}, ${shop.total("bob")}]
)") == "[[8, 10, 3, 20]]");
    // What it changed in the end: triggers and what a `try` undid told right.
    CHECK(tried(db, "sql update orders set note = 'n' where id < 3; sql delete from orders where id = 3; sql insert into log values ('x'); sql delete from log;", "$.changes")
          == R"([[{"rows": [{"now": {"id": 1, "sum": 10, "who": "ann", "note": "n"}, "was": {"id": 1, "sum": 10, "who": "ann", "note": null}}, )"
             R"({"now": {"id": 2, "sum": 20, "who": "bob", "note": "n"}, "was": {"id": 2, "sum": 20, "who": "bob", "note": "x"}}, )"
             R"({"was": {"id": 3, "sum": 30, "who": "cat", "note": null}}], "table": "public.orders", "deleted": 1, "updated": 2, "inserted": 0}]])");
    CHECK(tried(db, "try { sql delete from orders; fail(\"no\", \"no\"); } catch { sql insert into log values ('kept'); }", "$.changes[*].table") == R"(["public.log"])");
    CHECK(tried(db, "sql update orders set id = id + 1", "$.changes[*].rows[*].was.id") == "[1, 2, 3]");
    CHECK(tried(db, "sql update orders set id = id + 1", "$.changes[*].rows[*].now.id") == "[2, 3, 4]");
    CHECK(tried(db, "sql truncate orders", "$.changes[*].deleted") == "[3]");
    CHECK(tried(db, "sql insert into log select 'a' from generate_series(1, 25000)", "$.changes[*].inserted") == "[25000]");
    CHECK(tried(db, "sql insert into log select 'a' from generate_series(1, 25000)", "$.changes[*].more") == "[true]");
    CHECK(rows(db, "select string_agg(id::text, ',' order by id) from orders") == "1,2,3");
    // Tasks run in it, and nothing is committed.
    CHECK(tried(db, "shop.nightly(); value(sql select count(*) from log)") == "[2]");
    CHECK(tried(db, "transaction { sql insert into log values ('t'); }", "$.changes[*].inserted") == "[1]");
    CHECK(rows(db, "select count(*) from log") == "0");
    CHECK(tried(db, "log(\"a ${1 + 1}\"); log(@[1])", "$.log") == R"([["a 2", "[1]"]])");
    // A constraint that waits for the commit does not wait here.
    exec(db, "create table line (order_id int references orders (id) deferrable initially deferred)");
    CHECK(tried(db, "sql insert into line values (77)", "$.error.kind") == R"(["23503"])");
    CHECK(tried(db, "sql insert into line values (1)", "$.ok") == "[true]");
}

TEST_CASE("reeve: a piece's errors have the place and the values", "[reeve]")
{
    auto db = shop();
    // The frames from the place out, each with its variables that are there.
    CHECK(tried(db, "let items = @[@{sku: \"a\", qty: 5}, @{sku: \"b\", qty: 0}];\nshop.take(9, items);", "$.error.kind") == R"(["22012"])");
    CHECK(tried(db, "let items = @[@{sku: \"a\", qty: 5}, @{sku: \"b\", qty: 0}];\nshop.take(9, items);", "$.error.frames[*].function") == R"x(["shop.take", "(code)"])x");
    CHECK(tried(db, "let items = @[@{sku: \"a\", qty: 5}, @{sku: \"b\", qty: 0}];\nshop.take(9, items);", "$.error.frames[0]")
          == R"([{"line": 13, "text": "n = n + 100 / x.qty;", "vars": {"n": 20, "x": {"qty": 0, "sku": "b"}, "id": 9, "each": 0, "items": [{"qty": 5, "sku": "a"}, {"qty": 0, "sku": "b"}]}, "function": "shop.take"}])");
    CHECK(tried(db, "{ let gone = 1; } let here = 2; for i in 0..3 { let inner = i; } fail(\"k\", \"m\", @{a: 1}); let later = 3;", "$.error.frames[*].vars") == R"([{"here": 2}])");
    CHECK(tried(db, "let k = 2; let f = fn(x) { return x / 0 + k; }; f(7);", "$.error.frames[0].vars") == R"([{"k": 2, "x": 7}])");
    CHECK(tried(db, "@[10 / x for x in @[1, 0]]", "$.error.frames[0].vars") == R"([{"x": 0}])");
    CHECK(tried(db, "match @{a: 1} { @{a} => { return a / 0; } }", "$.error.frames[0].vars") == R"([{"a": 1}])");
    CHECK(tried(db, "let q = sql select 1; let long = \"x\"; for i in 0..12 { long = long || long; } fail(\"a\")", "$.error.frames[0].vars.q") == R"(["<sql select 1>"])");
    // What was caught leaves none.
    CHECK(tried(db, "try { shop.take(1, 5); } catch { } error_of(fn() { fail(\"z\"); }); 1 / 0", "$.error.frames[*].function") == R"x(["(code)"])x");
    // Names that are near.
    CHECK(tried(db, "rows(sql select * from ordrs)", "$.error.hint") == R"(["is `orders` meant?"])");
    CHECK(tried(db, "rows(sql select whoo from orders)", "$.error.hint") == R"(["is `who` meant?"])");
    // Errors of the text come together.
    CHECK(tried(db, "let a = ;\nlet b = c;\n}", "$.error.errors[*].line") == "[1, 2, 3]");
    CHECK(tried(db, "shop.half(2)", "$.error.message") == R"(["`half` is closed in the module `shop`"])");
    CHECK(tried(db, "sql select 1; 2", "$.error.errors[0].message") == R"(["a query by itself: its rows go nowhere"])");
    CHECK(tried(db, "") == "[null]");
    // The tests of a module have the frames too.
    module(db, "module bad; test \"t\" { let a = 5; assert(a == 6, \"six\"); }");
    CHECK(rows(db, "select ok, error -> 'frames' from bad.test()") == R"(f|[{"line": 1, "text": "module bad; test \"t\" { let a = 5; assert(a == 6, \"six\"); }", "vars": {"a": 5}, "function": "bad.test \"t\""}])");
    CHECK(error(db, "begin read only; select reeve_try('1')") == "25006 cannot execute reeve_try() in a read-only transaction");
    exec(db, "rollback");
    CHECK(tried(db, "sql select reeve_try('1')", "$.error.message") == R"(["a run that is watched does not begin another"])");
}

TEST_CASE("reeve: DO runs a piece and keeps it", "[reeve]")
{
    auto db = shop();
    CHECK(rows(db, "select reeve_report()") == "null");
    exec(db, "do $$ sql insert into log values ('done'); shop.total(\"ann\") $$ language reeve");
    CHECK(rows(db, "select what from log") == "done");
    CHECK(rows(db, "select reeve_report() -> 'value', reeve_report() -> 'kept', reeve_report() #> '{changes,0,inserted}'") == "10|true|1");
    // One transaction: an error undoes all of it.
    CHECK(error(db, "do $$ sql insert into log values ('no'); let z = 1; z / 0; $$ language reeve") == "22012 division by zero");
    CHECK(rows(db, "select count(*) from log") == "1");
    CHECK(rows(db, "select reeve_report() -> 'ok', reeve_report() -> 'changes', reeve_report() #> '{error,frames,0,vars}'") == R"(false|[]|{"z": 1})");
    // With a task in it each statement is one of its own.
    CHECK(error(db, "do $$ shop.nightly(); fail(\"late\"); $$ language reeve") == "P0001 late");
    CHECK(rows(db, "select count(*) from log") == "3");
    CHECK(rows(db, "select reeve_report() #> '{changes,0,inserted}'") == "2");
    CHECK(error(db, "begin; do $$ shop.nightly(); $$ language reeve").starts_with("2D000"));
    exec(db, "rollback");
    CHECK(error(db, "do $$ let a = ; $$ language reeve") == "42601 line 1:10: an expression expected, not `;`");
    // The session's last runs, ten of them.
    for (int i = 0; i < 12; i++) CHECK(tried(db, std::to_string(i)) == std::format("[{}]", i));
    CHECK(rows(db, "select count(*), max(run) - min(run) from reeve_runs") == "10|9");
}

TEST_CASE("reeve: a run's steps are a relation", "[reeve]")
{
    auto db = shop();
    CHECK(tried(db, "let t = 0;\nfor x in @[1, 2] { t = t + x; }\ntry { shop.take(4, @[@{sku: \"a\", qty: 0}]); } catch e { t = 9; }\nshop.total(\"bob\")") == "[20]");
    CHECK(rows(db, "select step, depth, function, line, kind, name, value, rows from reeve_steps where kind <> 'x' order by step") ==
R"x(1|0|(code)|1|call|(code)|{}|null
2|0|(code)|1|set|t|0|null
3|0|(code)|2|set|x|1|null
4|0|(code)|2|set|t|1|null
5|0|(code)|2|set|x|2|null
6|0|(code)|2|set|t|3|null
7|1|shop.take|9|call|shop.take|{"id": 4, "items": [{"sku": "a", "qty": 0}]}|null
8|1|shop.take|10|set|n|0|null
9|1|shop.take|11|set|x|{"sku": "a", "qty": 0}|null
10|1|shop.take|12|set|each|0|null
11|1|shop.take|13|sql|select $1 / $2|[100, 0]|null
12|1|shop.take|13|error|caught|"division by zero"|null
13|0|(code)|3|set|e|{"kind": "22012", "message": "division by zero", "data": null, "detail": null, "hint": null, "where": "Reeve function shop.take line 13\nReeve function (code) line 3"}|null
14|0|(code)|3|set|t|9|null
15|1|shop.total|5|call|shop.total|{"who": "bob"}|null
16|1|shop.total|6|sql|select coalesce(sum(o.sum), 0) from orders o where o.who = $1|["bob"]|1
17|1|shop.total|6|return|null|20|null
18|0|(code)|4|return|null|20|null)x");
    CHECK(tried(db, "let s = 0; for i in 0..20000 { s = s + i; } s") == "[199990000]");
    CHECK(rows(db, "select steps, (select count(*) from reeve_steps s where s.run = r.run) from reeve_runs r order by run desc limit 1") == "40003|10000");
}

TEST_CASE("reeve: an item put into a module", "[reeve]")
{
    auto db = shop();
    exec(db, R"(create module as $$module m;

// Old words.
pub fn a() { return 1; }

// Of b.
fn b() { return 2; }
test "x" { assert(true); }
$$)");
    auto with = [&](std::string_view piece) { return rows(db, std::format("select reeve_with('m', $p${}$p$)", piece)); };
    CHECK(with("pub fn a() { return b(); }") == "module m;\n\n// Old words.\npub fn a() { return b(); }\n\n// Of b.\nfn b() { return 2; }\ntest \"x\" { assert(true); }\n");
    CHECK(with("// New.\npub fn a() { return 3; }\ntest \"x\" { }\nconst c = 1;") ==
          "module m;\n\n// New.\npub fn a() { return 3; }\n\n// Of b.\nfn b() { return 2; }\ntest \"x\" { }\n\nconst c = 1;\n");
    CHECK(error(db, "select reeve_with('m', 'fn a( { }')").starts_with("42601 line 1:7: "));
    CHECK(error(db, "select reeve_with('m', '')") == "42601 line 1:1: nothing to put into the module");
    CHECK(error(db, "select reeve_with('none', 'fn a() { }')") == "3F000 there is no module `none`");
}

TEST_CASE("reeve: the program as relations", "[reeve]")
{
    auto db = shop();
    exec(db, "create table notes (order_id int, body text); create view v as select id, who from orders; create function plus(a int) returns int language sql as 'select a + 1'");
    module(db, R"(module lib;
pub schema Note { order_id: int, body: text }
pub const most = 10;
pub fn note(n: Note) { sql insert into notes(order_id, body) values (${n.order_id}, ${n.body}); }
fn closed() { }
pub fn two(a: int, b: int) -> int { return a + b; }
)");
    module(db, R"(module m;
use lib;

// The sum of one.
pub fn total(who: text) -> numeric {
    return value(sql select sum(o.sum) from orders o where o.who = $who);
}
fn joined(q: relation) {
    return rows(sql select o.id from orders o join $q x on x.id = o.id);
}
pub task all_(id: int) {
    sql update orders set sum = sum + 1 where id = $id;
    sql delete from notes where order_id = $id;
    lib.note(@{order_id: $id, body: "b"});
    let n = total("ann") + lib.most + plus(1);
    log(upper("x"));
}
rules far(r: relation) { p(a) :- r(a). }
test "far" {
    let q = far(sql select plus(id) as id from v).p;
    sql { create table made (a int); insert into made values (1); }
    assert(count(sql select plus(a) from made) == 1);
    assert(exists(table("orders")));
}
)");
    CHECK(rows(db, "select name, functions, tests, error from reeve_modules where name <> 'shop' order by 1") == "lib|3|0|null\nm|3|1|null");
    CHECK(rows(db, "select name, kind, open, arguments, result, line, last_line from reeve_functions where module = 'm' order by line") ==
          "total|fn|t|who: text|numeric|5|7\njoined|fn|f|q: relation|null|8|10\nall_|task|t|id: int|null|11|17\nfar|rules|f|r: relation|null|18|18\nfar|test|f|null|null|19|24");
    CHECK(rows(db, "select text from reeve_functions where module = 'lib' and name = 'closed'") == "fn closed() { }");
    CHECK(rows(db, "select function, line, callee_module, callee, kind, problem from reeve_calls where module = 'm' order by line, callee") ==
          "all_|14|lib|note|fn|null\nall_|15|lib|most|const|null\nall_|15|null|plus|sql|null\nall_|15|m|total|fn|null\nall_|16|null|upper|sql|null\nfar|20|m|far|rules|null");
    CHECK(rows(db, "select function, line, does, schema, relation, \"column\", problem from reeve_uses where module = 'm' order by line, does, relation, \"column\"") ==
          "total|6|read|public|orders|sum|null\ntotal|6|read|public|orders|who|null\n"
          "joined|9|read|public|orders|null|null\n"
          "all_|12|read|public|orders|id|null\nall_|12|read|public|orders|sum|null\nall_|12|write|public|orders|sum|null\n"
          "all_|13|read|public|notes|order_id|null\nall_|13|write|public|notes|null|null\n"
          "far|20|call|public|plus|null|null\nfar|20|read|public|v|null|null\n"
          "far|21|make|null|made|null|null\nfar|21|write|null|made|null|null\n"
          "far|22|read|null|made|null|null\n"
          "far|23|read|public|orders|null|null");
    // What breaks if a column goes, and what broke when it went.
    CHECK(rows(db, "select module, function, line from reeve_uses where relation = 'notes' and \"column\" = 'body' and does = 'write'") == "lib|note|4");
    exec(db, "alter table notes drop column body; alter table orders rename column who to whom; drop function plus");
    CHECK(rows(db, "select module, function, line, problem from reeve_uses where problem is not null and module <> 'shop' order by 1, 3") ==
          "lib|note|4|column \"body\" of relation \"notes\" does not exist\nm|total|6|column o.who does not exist (is `whom` meant?)\nm|far|20|function plus(integer) does not exist");
    CHECK(rows(db, "select function, line, problem from reeve_calls where problem is not null") == "all_|15|there is no function `plus`, neither here nor in SQL");
    module(db, "module lib;\npub fn nota() { }\nfn most() { }\npub fn note(a: int, b: int) { }");
    CHECK(rows(db, "select line, problem from reeve_calls where module = 'm' and callee_module = 'lib' order by 1") ==
          "14|`lib.note` takes 2 arguments, 1 given\n15|the module `lib` has no `most`");
    exec(db, "drop module lib");
    CHECK(rows(db, "select distinct problem from reeve_calls where module = 'm' and callee_module = 'lib'") == "there is no module `lib`");
}

TEST_CASE("reeve: what a statement uses, by the binder", "[reeve]")
{
    auto db = shop();
    exec(db, "create table logged (id int, was text, at int default 0)");
    auto uses = [&](std::string_view sql) {
        module(db, "module u;\nfn f(i: int, x) {\n    sql " + std::string(sql) + ";\n}\n");
        return rows(db, "select string_agg(concat_ws(' ', does, relation, \"column\", problem), ', ' order by does nulls last, relation, \"column\" nulls first) from reeve_uses where module = 'u'");
    };
    const std::string was = rows(db, "select * from orders order by id");
    CHECK(uses("insert into logged(id, was) select id, who from orders") == "read orders id, read orders who, write logged id, write logged was");
    CHECK(uses("update orders o set sum = l.id from logged l where l.id = o.id") == "read logged id, read orders id, write orders sum");
    CHECK(uses("delete from orders using logged where logged.id = orders.id") == "read logged id, read orders id, write orders");
    CHECK(uses("merge into orders o using logged l on l.id = o.id when matched then update set who = l.was when not matched then insert (id, who) values (l.id, 'x')") ==
          "read logged id, read logged was, read orders id, write orders id, write orders who");
    CHECK(uses("with gone as (delete from logged where id = $i returning was) insert into orders(id, who) select 9, was from gone") ==
          "read logged id, read logged was, write logged, write orders id, write orders who");
    CHECK(uses("insert into orders(id, who) values (1, 'a') on conflict (id) do update set who = excluded.who") == "read orders who, write orders id, write orders who");
    CHECK(uses("update orders o set sum = 1 from (select * from logged) l join logged k using (id) where k.id = o.id").starts_with("read logged at, read logged id, read logged was, read orders "));
    CHECK(uses("update orders o set sum = 1 from logged l join logged k using (id) where k.at = o.id") == "read logged at, read logged id, read orders id, write orders sum");
    CHECK(uses("truncate logged") == "write logged");
    CHECK(uses("drop table if exists logged") == "make logged");
    CHECK(uses("create table copied as select who from orders") == "make copied, read orders");
    // Of a value without a type only names are told; with one all.
    CHECK(uses("update orders set sum = $x + 1 where id = $x") == "read orders id, write orders sum");
    CHECK(uses("update orders set sum = 1 where who = $i").contains("operator does not exist: text = integer"));
    CHECK(uses("update ordrs set sum = $x") == "write ordrs, relation \"ordrs\" does not exist (is `orders` meant?)");
    CHECK(uses("update orders set summ = $x") == "write orders, column \"summ\" of relation \"orders\" does not exist (is `sum` meant?)");
    // Nothing of it ran.
    CHECK(rows(db, "select * from orders order by id") == was);
    CHECK(rows(db, "select count(*) from logged") == "0");
    CHECK(rows(db, "select count(*) from pg_class where relname = 'copied'") == "0");
}

TEST_CASE("reeve: why a row of rules is there, and why another is not", "[reeve][looks]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "create table road (a text, b text, km int); insert into road values ('x', 'y', 3), ('y', 'z', 4), ('z', 'w', 90), ('x', 'y', 3)");
    exec(*db, "create table closed (a text, day date, cost numeric); insert into closed values ('w', '2026-12-26', 2.50)");
    module(*db, R"(module m;
pub rules routes(road: relation, most: int) {
    .decl reach(a: symbol, b: symbol)
    reach(a, b) :- road(a, b, k), k <= $most.
    reach(a, c) :- reach(a, b),
        road(b, c, k), k <= $most.
    far(a, n) :- reach(a, _), n = count : { reach(a, _) }.
}
pub rules shut(c: relation) {
    today(a, d, m) :- c(a, d, m).
}
)");
    auto why = [&](std::string_view code, std::string_view row) { return rows(*db, std::format("select reeve_why($r${}$r$, $r${}$r$)", code, row)); };
    const std::string of = "m.routes(sql { select * from road }, 10)";
    CHECK(why(of + ".reach", R"({"a": "x", "b": "z"})") ==
          "reach(\"x\", \"z\")  by line 5: reach(a, c) :- reach(a, b),\n"
          "  reach(\"x\", \"y\")  by line 4: reach(a, b) :- road(a, b, k), k <= $most.\n"
          "    road(\"x\", \"y\", 3)  given\n"
          "  road(\"y\", \"z\", 4)  given\n");
    CHECK(why(of + ".reach", R"({"a": "z"})") ==
          "no reach(\"z\", _)\n"
          "  by line 5: reach(a, c) :- reach(a, b),  lacks one condition:\n"
          "    road(\"x\", \"y\", 3)\n"
          "    MISSING  reach(\"z\", \"x\")\n"
          "  by line 4: reach(a, b) :- road(a, b, k), k <= $most.  lacks one condition:\n"
          "    road(\"z\", \"w\", 90)\n"
          "    FALSE  90 <= 10\n");
    CHECK(why(of + ".far", R"({"a": "x"})") ==
          "far(\"x\", 2)  by line 7: far(a, n) :- reach(a, _), n = count : { reach(a, _) }.\n"
          "  reach(\"x\", \"y\")  by line 4: reach(a, b) :- road(a, b, k), k <= $most.\n"
          "    road(\"x\", \"y\", 3)  given\n"
          "  count = 2 for \"x\"\n"
          "    of a match\n"
          "      reach(\"x\", \"y\")  as above\n"
          "    of a match\n"
          "      reach(\"x\", \"z\")  by line 5: reach(a, c) :- reach(a, b),\n"
          "        reach(\"x\", \"y\")  as above\n"
          "        road(\"y\", \"z\", 4)  given\n");
    CHECK(why("m.shut(sql select * from closed).today", "") ==
          "today(\"w\", \"2026-12-26\", 2.5)  by line 10: today(a, d, m) :- c(a, d, m).\n  c(\"w\", \"2026-12-26\", 2.5)  given\n");
    CHECK(why("m.shut(sql select * from closed).today", R"({"d": "2026-12-26", "m": 2.5})").starts_with("today("));
    CHECK(why("m.shut(sql select * from closed).today", R"({"d": "2026-12-27"})").starts_with("no today("));
    // Rules of the piece itself.
    CHECK(why("rules r(t: relation) { p(a) :- t(a, _, _). }\nr(sql select * from road).p", R"({"a": "y"})") ==
          "p(\"y\")  by line 1: rules r(t: relation) { p(a) :- t(a, _, _). }\n  t(\"y\", \"z\", 4)  given\n");
    CHECK(error(*db, "select reeve_why('1 + 1', '')") == "42804 the code's value is an int: one of a set of rules' relations is asked about");
    CHECK(error(*db, "select reeve_why('m.routes(sql { select * from road }, 10).reach', '{\"c\": 1}')") == "42703 `reach` has no column `c`");
    CHECK(error(*db, "select reeve_why('m.', '')").starts_with("42601 line 1:"));
    // A comma after a query without braces is told of, by the text and at a run.
    auto told = [&](std::string_view code) { return rows(*db, std::format("select coalesce(r #>> '{{error,hint}}', r #>> '{{error,errors,0,hint}}') from reeve_try($r${}$r$) r", code)); };
    const std::string comma = "a comma after a query is SQL's: beside other arguments a query stands in braces, `f(sql { .. }, x)`";
    CHECK(told("m.routes(sql select * from road, 10)") == comma);
    CHECK(told("let n = 1;\nm.routes(sql select * from road, n)") == comma);
    CHECK(told("fn f(q: relation, n: int) { }\nlet n = 1;\nf(sql select a, b from road, n)") == comma);
    CHECK(told("fn f(q: relation, n: int) { }\nf(sql select a, b from road)") == "f(q: relation, n: int)");
}

// What of Deem needs no steps, in a module's rules: they run in a machine then (docs/deem-reeve-design.md, 7).
TEST_CASE("reeve: a module's rules in a machine", "[reeve][deem][called]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "create table said (who text, room text, hot bool, at timestamptz); insert into said values ('ann', 'hall', true, '2026-01-01 00:00:00+00'), ('bob', 'hall', false, '2026-01-02 00:00:00+00'), "
              "('ann', 'attic', true, '2026-01-01 00:00:00+00'), ('bob', 'barn', true, '2026-01-01 00:00:00+00'), ('ann', 'barn', false, '2026-01-01 00:00:00+00')");
    exec(*db, "create table road (a text, b text, km int); insert into road values ('x', 'y', 3), ('y', 'z', 4), ('x', 'z', 9), ('z', 'x', 1), ('z', 'w', 2)");
    exec(*db, "create table win (a text, b text); insert into win values ('a', 'b'), ('b', 'a'), ('b', 'c'), ('d', 'e')");
    module(*db, R"(module m;
pub rules trust(s: relation, best: text) {
    .decl is(room: text, hot: bool) key room
    any: is(r, h) :- s(_, r, h, _).
    chosen: is(r, h) :- s($best, r, h, _).
    .over chosen any
    perhaps(r, h) :- gap is(r, h).
    possible(r) :- may is(r, _).
    sure(r) :- is(r, "true").
    when(r, t) :- is(r, h), s(_, r, h, t).
}
pub rules ways(road: relation, from: text) {
    .decl dist(a: text, km: number) least km
    dist(b, k) :- road($from, b, k).
    dist(c, d + k) :- dist(b, d), road(b, c, k).
}
pub rules plays(win: relation) {
    .decl wins(p: text) circular
    wins(p) :- win(p, q), !wins(q).
    draw(p) :- gap wins(p).
}
pub rules about(s: relation) {
    .decl heard(f: fact, r: text)
    .decl told(w: text, r: text)
    told(w, r) :- s(w, r, _, _).
    heard(fact told(w, r), r) :- told(w, r).
    who(w) :- heard(fact told(w, _), "barn").
}
pub fn trusted(w: text) { let t = trust(sql { select * from said }, w); return rows(sql { select i.room, i.hot, s.at from ${t.is} i join said s on s.room = i.room and s.who = $w order by 1 }); }
pub fn held() { let t = trust(sql { select * from said }, "ann"); let all = len(rows(t.is)); let w = len(rows(t.when)); let n = count(t.sure); let h = count(sql { select from ${t.is} where hot }); return @[$all, $w, $n, $h]; }
pub fn nested() { return rows(sql { select * from ${ways(sql { select room as a, 'end' as b, 1 as km from ${trust(sql { select * from said }, "ann").is} }, "hall").dist} }); }
)");
    const auto of = [&](const std::string& code) { return rows(*db, "select r ->> 'value' from reeve_try($r$return rows(" + code + ");$r$) r"); };
    const auto sorted = [&](const std::string& code) { return of("sql select * from ${" + code + "} x order by 1, 2"); };
    CHECK(sorted("m.trust(sql { select * from said }, \"ann\").is") == R"([{"hot": true, "room": "attic"}, {"hot": false, "room": "barn"}, {"hot": true, "room": "hall"}])");
    CHECK(sorted("m.trust(sql { select * from said }, \"bob\").is") == R"([{"hot": true, "room": "attic"}, {"hot": true, "room": "barn"}, {"hot": false, "room": "hall"}])");
    CHECK(sorted("m.trust(sql { select * from said }, \"bob\").perhaps") == "[]");
    // Nobody is to be preferred: both are possible.
    CHECK(sorted("m.trust(sql { select * from said }, \"eve\").is") == R"([{"hot": true, "room": "attic"}])");
    CHECK(sorted("m.trust(sql { select * from said }, \"eve\").perhaps") == R"([{"h": false, "r": "barn"}, {"h": true, "r": "barn"}, {"h": false, "r": "hall"}, {"h": true, "r": "hall"}])");
    CHECK(of("sql select * from ${m.trust(sql { select * from said }, \"eve\").possible} order by 1") == R"([{"r": "attic"}, {"r": "barn"}, {"r": "hall"}])");
    CHECK(sorted("m.trust(sql { select * from said where room = 'hall' }, \"ann\").when") == R"([{"r": "hall", "t": "2026-01-01T00:00:00+00"}])");
    CHECK(sorted("m.ways(sql { select * from road }, \"x\").dist") == R"([{"a": "w", "km": 9}, {"a": "x", "km": 8}, {"a": "y", "km": 3}, {"a": "z", "km": 7}])");
    CHECK(of("m.plays(sql select * from win).draw") == "[]");
    CHECK(of("sql select * from ${m.plays(sql select * from win).wins} order by 1") == R"([{"p": "b"}, {"p": "d"}])");
    CHECK(of("sql select * from ${m.plays(sql select * from win where b <> 'c').draw} order by 1") == R"([{"p": "a"}, {"p": "b"}])");
    CHECK(of("sql select * from ${m.about(sql select * from said).who} order by 1") == R"([{"w": "ann"}, {"w": "bob"}])");
    // A relation as any other, in a query, in an array, in other rules; each use looks at the tables as they are.
    CHECK(rows(*db, "select m.trusted('ann') -> 0 ->> 'room'") == "attic");
    CHECK(rows(*db, "select m.held()") == "[3, 3, 2, 2]");
    CHECK(rows(*db, "select m.nested()") == R"([{"a": "end", "km": 1}])");
    exec(*db, "insert into said values ('ann', 'cellar', true, now())");
    CHECK(rows(*db, "select m.held()") == "[4, 4, 3, 3]");
    // What is derived when asked for is asked for here, and a run that goes on is stopped.
    CHECK(rows(*db, "select r ->> 'value' from reeve_try($r$rules r(a: relation) { .decl d(x: int) demand d(x) :- a(x). .decl k(x: int, y: int) key x k(x, 1) :- a(x). } return rows(r(sql select 7 as n).d);$r$) r") == R"([{"x": 7}])");
    exec(*db, "set statement_timeout = 100");
    const auto began = std::chrono::steady_clock::now();
    const auto late = error(*db, "select reeve_try($r$rules r(a: relation) { .decl k(x: int, y: int) key x k(x, 0) :- a(x). c(x) :- a(x). c(x + 1) :- c(x), x < 20000000. } return count(r(sql select 7 as n).c);$r$)");
    INFO(late);
    CHECK(late.starts_with("57014 "));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(5));
    exec(*db, "set statement_timeout = 0");
    // Names of types, the module's own too, and of records' fields; what is over what.
    const auto with = [&](const std::string& rules, const std::string& rel) { return rows(*db, "select coalesce(r ->> 'value', r #>> '{error,message}') from reeve_try($r$rules r(a: relation) {\n" + rules + "\n}\nreturn rows(r(sql select 7 as n)." + rel + ");$r$) r"); };
    CHECK(with(".type int <: number\n.decl k(x: int, y: int) key x\nk(x, 1) :- a(x).", "k") == R"([{"x": 7, "y": 1}])");
    CHECK(with(".type P = [x: bigint]\n.decl h(p: P, y: number) key p\nh([x], 1) :- a(x).\nk(x) :- h([x], _).", "k") == R"([{"x": 7}])");
    CHECK(with(".type room <: text\n.decl k(x: room, y: number) key x\nk(to_string(x), 1) :- a(x).", "k") == R"([{"x": "7", "y": 1}])");
    CHECK(with(".decl k(x: int, y: int) key x\none: k(x, 1) :- a(x).\ntwo: k(x, 2) :- a(x).\n.over two one\nis(x, y) :- sys_over(x, y).", "is") == R"([{"x": "two", "y": "one"}])");
    CHECK(with(".decl k(x: int, y: int) key x\nk(x, 1) :- a(x).\nsys_x(x) :- a(x).", "k") == "rules `r`: 'sys_x': names that begin with 'sys_' are the machine's own");
    CHECK(with("sys_over(x, x) :- a(x).\nb(x) :- a(x).", "b") == "relation 'sys_over' is not declared");
    // Rules in rules run once: nothing has to run to tell what columns they have.
    exec(*db, "create sequence seq");
    CHECK(rows(*db, "select r ->> 'value' from reeve_try($r$rules one(a: relation) { .decl k(x: bigint, y: int) key x k(x, 1) :- a(x). } rules two(b: relation) { .decl k(x: bigint, y: int) key x k(x, y) :- b(x, y). } "
                    "return rows(two(one(sql select nextval('seq') as n).k).k);$r$) r") == R"([{"x": 1, "y": 1}])");
    CHECK(rows(*db, "select last_value from seq") == "1");
    // No rows come in, and none go out.
    CHECK(of("m.trust(sql { select * from said where false }, \"ann\").is") == "[]");
    // Why, by the same machine.
    auto why = [&](std::string_view code, std::string_view row) { return rows(*db, std::format("select reeve_why($r${}$r$, $r${}$r$)", code, row)); };
    CHECK(why("m.trust(sql { select * from said where room = 'hall' }, \"ann\").is", R"({"room": "hall"})") ==
          "is(\"hall\", true)  by 'chosen', line 5: chosen: is(r, h) :- s($best, r, h, _).\n"
          "  s(\"ann\", \"hall\", true, \"2026-01-01T00:00:00+00\")  given\n"
          "  wins over is(\"hall\", false)  by line 4: any: is(r, h) :- s(_, r, h, _).: 'chosen' is over 'any'\n");
    CHECK(why("m.ways(sql { select * from road }, \"x\").dist", R"({"a": "z"})") ==
          "dist(\"z\", 7)  by line 15: dist(c, d + k) :- dist(b, d), road(b, c, k).\n"
          "  dist(\"y\", 3)  by line 14: dist(b, k) :- road($from, b, k).\n"
          "    road(\"x\", \"y\", 3)  given\n"
          "  road(\"y\", \"z\", 4)  given\n");
    CHECK(why("m.trust(sql { select * from said }, \"eve\").is", R"({"hot": true, "room": "hall"})") ==
          "no is(\"hall\", true)\n"
          "  is(\"hall\", true)  by 'any', line 4: any: is(r, h) :- s(_, r, h, _)., does not win:\n"
          "    IN THE WAY  is(\"hall\", false)  by line 4: any: is(r, h) :- s(_, r, h, _).: both rules are 'any'\n");
    // What is wrong is told at its line.
    const auto failing = [&](const std::string& code) { return rows(*db, "select coalesce(r #>> '{error,message}', 'none') || coalesce(' (' || (r #>> '{error,hint}') || ')', '') from reeve_try($r$return rows(" + code + ");$r$) r"); };
    CHECK(failing("m.trust(sql { select who, room, hot, null::timestamptz as at from said }, \"ann\").is") == "a null in the column `at` of `s`, which is given to rules (rules know no null: leave such rows out, `where x is not null`, or give a value, `coalesce(x, ..)`)");
    CHECK(failing("m.trust(sql { select who, room from said }, \"ann\").is") == "rules `trust`, line 4: `s` has 2 columns (who, room), 4 given (give the rules a query with the columns they need)");
    CHECK(failing("m.trust(sql { select who, room, at as hot, at from said }, \"ann\").is") == "rules `trust`, line 4: variable h is a timestamptz here and a boolean elsewhere");
    CHECK(failing("m.about(sql select * from said).heard") == "rules `about`, line 23: `heard` is of records or facts, and SQL has no type for them (derive a relation of their columns)");
    const auto no = [&](const std::string& rules) { return error(*db, "create or replace module as $r$module n;\nrules r(e: relation) {\n" + rules + "\n}$r$"); };
    CHECK(no(".decl s(x: int) state\n+s(x) :- e(x).") == "42601 line 3:7: rules: `s` is a state, which belongs to an actor (and 1 more)");
    CHECK(no(".decl s(x: int) event\np(x) :- s(x).") == "42601 line 3:7: rules: `s` is an event, which belongs to an actor");
    CHECK(no(".decl s(x: int) action\ns(x) :- e(x).") == "42601 line 3:7: rules: `s` is an action, which belongs to an actor");
    CHECK(no("p(x) :- e(x).\n.budget p 3") == "42601 line 4:1: rules: `.budget` belongs to an actor");
    CHECK(no("p(x) :- +e(x).") == "42601 line 3:9: rules: `+e` belongs to an actor");
    CHECK(no("may p(x) :- e(x).") == "42601 line 3:1: rules: `may p` belongs to an actor");
    CHECK(no("p(x) :- e(x), now(_).") == "42601 line 3:15: rules: there is no relation `now`, and the database has no table or view of that name");
    CHECK(no(".phase one\np(x) :- e(x).") == "42601 line 2:7: rules: `.phase` belongs to an actor");
    CHECK(no("p(x) :- e(x), sys_unfinished(_, _, _).") == "42601 line 3:15: rules: there is no relation `sys_unfinished`, and the database has no table or view of that name");
}

// R5: the same rules by the batch engine and in a machine, where a relation with a key that nobody asks about brings them.
TEST_CASE("reeve: a machine gives a module's rules what the batch engine does", "[reeve][deem][called]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "create table a (x int, y int); create table b (x text, y int, d date, m numeric)");
    size_t some = 0, none = 0;
    for (uint64_t seed = 1; seed <= 60; seed++) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](int n) { return int(rnd() % uint64_t(n)); };
        exec(*db, "delete from a; delete from b");
        for (int i = dice(12); i > 0; i--) exec(*db, std::format("insert into a values ({}, {})", dice(5), dice(5)));
        for (int i = dice(8); i > 0; i--) exec(*db, std::format("insert into b values ('{}', {}, '2026-01-0{}', {}.50)", "uvw"[dice(3)], dice(5), 1 + dice(3), dice(3)));
        const auto var = [&] { return std::string(1, "xyz"[dice(3)]); };
        std::string rules = "p(x, y) :- a(x, y).\nq(x, y) :- a(x, z), a(z, y), x != $n.\nt(w, d, m) :- b(w, y, d, m), a(y, _).\n";
        for (int i = 0; i < 5; i++) {
            const std::string x = var(), y = var();
            std::string body = std::format("a({}, {}), {}({}, {})", x, y, "pq"[dice(2)], var(), var());
            if (dice(3) == 0) body += std::format(", !a({}, {})", y, x);
            if (dice(3) == 0) body += std::format(", b(_, {}, _, _)", x);
            if (dice(4) == 0) body += std::format(", {} < {}", x, y);
            rules += std::format("{}({}, {}) :- {}.\n", "pq"[dice(2)], x, dice(5) == 0 ? "(" + y + " + 1) % 5" : y, body);
        }
        rules += "s(x, n) :- a(x, _), n = count : { q(x, _) }.\nu(x, m) :- a(x, _), m = max y : { p(x, y) }.\n";
        module(*db, "module m;\npub rules one(a: relation, b: relation, n: int) {\n" + rules + "}\npub rules two(a: relation, b: relation, n: int) {\n.decl k(x: int, y: int) key x\nk(x, 0) :- a(x, _).\n" + rules + "}\n");
        INFO(rules);
        for (const std::string of: {"p", "q", "t", "s", "u"}) {
            const auto by = [&](const std::string& set) { return rows(*db, "select coalesce(r ->> 'value', r::text) from reeve_try($r$return rows(sql select * from ${m." + set + "(sql { select * from a }, sql { select * from b }, 2)." + of + "} v order by v::text);$r$) r"); };
            const auto x = by("one");
            CHECK(x.starts_with("["));
            CHECK(x == by("two"));
            (x == "[]" ? none : some)++;
        }
    }
    CAPTURE(some, none);
    CHECK(some > 150);
}

TEST_CASE("reeve: pieces one after another have their own rules", "[reeve]")
{
    // The texts of rules were kept by the program's address, which the next program got.
    auto db = shop();
    for (int i = 0; i < 20; i++) {
        const auto code = std::format("rules r(t: relation) {{ p(a) :- t(a), a > {}. }} return len(rows(r(sql select x as a from generate_series(1, 20) x).p));", i);
        CHECK(rows(db, "select reeve_try($r$" + code + "$r$) ->> 'value'") == std::to_string(20 - i));
    }
}
