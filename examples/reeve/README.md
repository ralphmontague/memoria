# Programs in Reeve

Reeve is the scripting language of stored functions in Memoria's SQL. The language on two pages: [docs/reeve-brief.md](../../docs/reeve-brief.md); its design: [docs/reeve-design.md](../../docs/reeve-design.md).

Each file stands alone: it makes its tables, its module, and runs the module's tests or a few calls.

```
build/release/dsl-engine/msql -f examples/reeve/orders.sql
```

`msql` without a file name works on a database in memory, so nothing is left behind.

| Start with | What it shows |
|---|---|
| [orders.sql](orders.sql) | documents checked by schemas, `match`, errors that undo |
| [imports.sql](imports.sql) | `try`: a bad line does not stop the others |
| [roads.sql](roads.sql) | a query as an argument, a set of rules over it |
| [parts.opus.sql](parts.opus.sql) | rules for "contains, to any depth", a table by its name |
| [archive.opus.sql](archive.opus.sql) | a `task`: each batch is a transaction of its own |
| [shop.sql](shop.sql) | an actor: events, a timer, rules, an action, and a test that passes four days |
| [house.sql](house.sql) | an actor whose rules have exceptions, know what they do not know, use the library, and answer "why" |
| [assistant.sql](assistant.sql) | a service's stream read in an action, a stop, and a test whose stub breaks off |

Files with a model's name (`parts.haiku.sql`) were written by that model from the brief alone, before the language had a compiler: [the two trials](../../docs/reeve-trial.md). They are as they were written, so one task can be compared in several hands. Programs that the compiler refuses are not here.

Actors live in msqld, in a database that is a file, and in a module's tests. `shop`, `house`, `payouts`, `rooms` and `assistant` have such tests, where `stub` takes the place of a service and `pass` moves the clock. `library`, `machine` and `robot` have none and are checked when they are defined. In msqld an action calls the service that the administrator has set up by `CREATE SERVER` ([reeve-services-design.md](../../docs/reeve-services-design.md)); until then it fails.

```
build/release/dsl-engine/msqld --data DIR &
psql -h 127.0.0.1 -p 5433 -U postgres -f examples/reeve/shop.sql
```

## A module as a service

The open functions of a module are a service over HRPC for another msqld, once the server has `--hrpc-listen`. Two servers on one machine:

```
build/release/dsl-engine/msqld --data A --listen 127.0.0.1:5433 --hrpc-listen tcp://127.0.0.1:7000 &
build/release/dsl-engine/msqld --data B --listen 127.0.0.1:5434 &
```

On the first one:

```sql
create table stock(item text primary key, n int);
insert into stock values ('nut', 5), ('bolt', 7);
create module shop as $reeve$
module shop;
pub schema Item { item: text, n: int }
pub fn all() -> [Item] { return sql select item, n from stock order by item; }
pub fn take(item: text, n: int) -> int {
    let left = row(sql update stock set n = stock.n - $n where item = $item and stock.n >= $n returning n);
    if left == null { fail("SoldOut", "there are not ${n} of ${item}"); }
    return left.n;
}
$reeve$;
```

On the second one:

```sql
create server shop foreign data wrapper hrpc options (interface 'postgres.shop', address 'tcp://127.0.0.1:7000');
create user mapping for current_user server shop options (user 'postgres');
create table seen(item text, n int);
create module desk as $reeve$
module desk;
use service shop;
pub task look() {
    let left = shop.take(@{item: "nut", n: 2});
    sql insert into seen values ('left', $left);
    for i in shop.all(@{}) { sql insert into seen values (${i.item}, ${i.n}); }
    try { shop.take(@{item: "nut", n: 100}); }
    catch e { if e.kind != "SoldOut" { fail(e); } }
}
$reeve$;
call desk.look();
select * from seen;
```

An actor of the other msqld is an object here, a value with its events and functions. On the first one:

```sql
create module baskets as $reeve$
module baskets;
pub actor basket {
    pub event put(item: text, n: int);
    pub state things(item: text, n: int);
    on put(item, n) { sql insert into things values ($item, $n); }
    pub fn size() -> int { return value(sql select coalesce(sum(n), 0) from things); }
}
$reeve$;
```

On the second one:

```sql
create server baskets foreign data wrapper hrpc options (interface 'postgres.baskets', address 'tcp://127.0.0.1:7000');
create user mapping for current_user server baskets options (user 'postgres');
create module buyer as $reeve$
module buyer;
use service baskets;
pub task fill() {
    let mine = baskets.basket_new();
    mine.put(@{item: "nut", n: 2});
    mine.put(@{item: "bolt", n: 3});
    sql insert into seen values ('in my basket', ${mine.size()});
}
$reeve$;
call buyer.fill();
```

`postgres.shop` is the database and the module. Between machines, `quic://` with certificates says who calls: [reeve-services-design.md](../../docs/reeve-services-design.md), "SV5 in detail".
