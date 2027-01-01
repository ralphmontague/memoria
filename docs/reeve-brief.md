# Reeve in brief

**Status:** draft 2026-12-26, for trials of the language on paper, changed after [two of them](reeve-trial.md). Built: modules, functions, SQL, rules, tasks, tests, actors, services, their streams and objects, in the same process and over HRPC, a module as a service. The design and its reasons are in [reeve-design.md](reeve-design.md).

Reeve is a small dynamic language inside a database. It joins control flow, SQL (PostgreSQL's dialect) and Datalog (Soufflé's dialect). A program is a **module**.

## The base

- `module m;` first. Then in any order: `use other.module as x;`, `use service mail;`, `const n = ..;`, `schema`, `fn`, `task`, `rules`, `actor`, `test`. Everything is closed, that is, known only inside its module, unless `pub` stands before it.
- `let x = 1;` makes a variable, `x = 2;` changes it. `if c { } else if d { } else { }`, `while c { }`, `for x in seq { }`, `for i in 0..n { }` (without `n`), `break`, `continue`, `return`. No parentheses are needed around conditions.
- `fn f(a: int, b) { .. }`: types are optional and are checked at the call. `fn f(a: int) -> int` says what it gives. A function is a value: `fn(x) { return x + 1; }`.
- Types: `bool int float numeric text bytes uuid date timestamptz interval relation any`, `[T]`, a schema's name, `actor`. `T?` may be null.
- Operators are SQL's: `+ - * / %`, `< <= > >=`, `and or not`, `||` joins texts, `7 / 2` is 3. `==` and `!=` treat null as a value and compare documents by content. `and` and `or` stop when the answer is known. A null in a condition counts as false.
- `"text with ${expr}"`. `now()`, `interval("3 days")`, `"2030-01-07 10:00+00" as timestamptz`, `len(x)`, `x as int`, `coalesce(x, 0)`. Comments: `//` and `/* */`.
- `fail("kind", "message", data)` raises an error. `try { .. } catch e { .. }` undoes what was written to the database in it (variables keep their values) and gives `e.kind`, `e.message`, `e.data`. `fail(e)` raises it again.
- A function runs in the transaction of its caller. An error that nobody catches undoes all of it.
- `task t(a: int) { .. }` is like a function but runs outside a transaction: each of its SQL statements is a transaction of its own, `transaction { .. }` joins several. A client, an action or another task may start it, a function may not. A function that it calls is one transaction. `try` in it does not undo what is committed already.

## Documents (Writ)

- `@{id: 1, tags: @["a", "b"], who: $name, sum: ${a + b}}`. Inside a literal a variable is `$name`, a field `$x.field`, an expression `${..}`. `@{}` and `@[]` are empty.
- `d.id`, `d.tags[0]`. A missing field is an error; `d.note?` gives null instead. Documents never change; `@{..$d, note: "new"}` and `@[..$list, $x]` make new ones. `list.push(x);` gives the variable a longer array, `list[i..j]` is a part (without `j`).
- `@[x * x for x in list if x > 0]` is a comprehension.
- `schema Item { sku: text, qty: int, note: text? }`; `d as Item` checks and gives the document, or fails with the path of what does not fit. A field `T?` that is missing becomes null; a field that the schema does not name is an error, unless the schema ends with `..`.
- `match d { @{kind: "a", id} => { .. }  @{kind: "b", ..} => { .. }  other => { .. } }`. A name in a pattern takes the field's value. Fields not named in the pattern are allowed only with `..`.

## SQL

- **All SQL begins with the word `sql`**: `sql insert into t values ($x, ${x + 1});`, or several: `sql { create table t (a int); create index on t (a); }`.
- `$x`, `$x.field` and `${expr}` are values, never text. In FROM `$x` is a relation or an array of documents. An array of texts or numbers is an SQL array: `any($a)`, `unnest($a)`. `@[]` is an array of what stands at its place, of texts if that is no array; for a document write `to_jsonb($a)`. A name without `$` is a column. `//` and `--` are comments.
- **A query is a value, a relation.** It is not run where it is written. It can be passed to functions, returned, and used in FROM of another query; it reads the tables when it is used, with the values that its `$x` had where it was written. `for r in q { .. r.id .. }` runs it, and so do `rows(q)` (an array of documents), `row(q)` (one, or null), `value(q)` (one row, one column, or null), `exists(q)`, `count(q)`. `keep(q)` takes the rows now.
- A statement that writes runs at once. Its value is the number of rows, or with RETURNING the rows: `let id = value(sql insert into t (a) values (1) returning id);`.
- As one of several arguments a query stands in braces: `f(sql { select a from t }, 3)`.
- `let t = table(name);` is the table whose name is in a text. `$t` then stands wherever SQL wants a table: `sql create table if not exists $t (a int);`, `sql insert into $t ..`.

## Rules (Datalog)

- `rules reach(road: relation) { r(a, b) :- road(a, b).  r(a, c) :- r(a, b), road(b, c). }`. A call gives its relations: `reach(q).r`. Arguments go by position; the columns have the names of the variables in the first head. `reach(sql { .. })` takes any query; a null in it is an error. A `numeric` in rules is only equal or not, and loses its zeros at the end; compare, add and round in SQL before or after.
- **Rules read tables** of the database without being given them, and name the columns that they want: `late(o, n) :- orders(id: o, customer: c), customers(id: c, name: n).` A variable is a value, so a row with a null there is left out; `orders(id: o, customer: null)` asks for those. The columns of a parameter and of what the rules derive can be named too. An actor's rules read no tables: an event brings what they need.
- `!p(x)` is negation, `x != y` compares, `n = sum s : { p(_, s) }` and `n = count : { p(x, _) }` count, `cat(a, b)` joins texts, `to_string(n)` makes one of a number. `$name` and `${expr}` are the program's values; a parameter may be a plain value, too: `rules r(road: relation, from: text)`, then `$from`.

## Exceptions, and what is not known

- **One row for each key.** `.decl care(room: text, what: text) key room` and rules with names: `usual: care(r, "call") :- rooms(r, _).`, `sauna: care(r, "leave") :- rooms(r, "sauna").`, and `.over sauna usual`: where both give a row for a room, that of `sauna` counts. If none is over the other, neither row is certain, and both may be. `.decl far(a: text, km: int) least km` keeps the smallest.
- **Certain and possible.** In a body `may r(x)` is what may be so, `gap r(x)` what may be so and is not certain. A rule that orders an action takes what is certain only, unless it says `may` or `gap`.
- **An open state** of an actor, `state hot(room: text) open;`, can know that a row is not so. Rules write `+hot(r)` (it is so), `+!hot(r)` (it is not), `-hot(r)` (not known any more), and `!hot(r)` in a body is true only where that is known. `may hot(r) :- rooms(r, _).` tells what can be so at all; without it nothing more than what is known. For handlers it is two tables, `hot` and `not_hot`.
- **The library.** `.use time` at the start of the rules, then `.init heat = time.Held<text>(hot)`: what `hot` was without a break. `heat.span($long).` asks for a length of time, a `const long = interval("10 minutes")`, and `heat.came(r, _)` is there in the step in which a row has been there so long. Its text, and what else the component has, is in `select name, text from m.library()` once the module is made.
- A module's `rules f(..)` can do this too, without open states and without what lasts over time: `.use tree` and `tree.Tree<text>(..)` work there, `time.Held` is for actors.
- **Why.** `select reeve_actor_why(id, 'care("bath", _)')` gives the reasons of a row of an actor, or what is missing for it, as a text. `select reeve_actor_would(id, 'told("bath", "true").')` gives what a message would change, and changes nothing. For a module's rules: `select reeve_why('m.care(sql select * from room).care', '{"room": "bath"}')`.

## Actors

An actor is an instance with a state and one queue of messages. It takes them one by one; taking one is a **step**, a transaction of its own.

- `pub event e(..);` a message, which others can send because of the `pub`; an event for the actor's own use has none. `state s(..);` rows that stay, a set; with `pub` others can SELECT them from `module.actor_s`, with a first column `actor`. `timer t(at: timestamptz, ..);` a row put in waits, and at its time it is there for one step like an event.
- `rules { .. }`: `+s(x) :- ..` puts a row into a state or a timer, `-s(x) :- ..` takes it out. `now(t)` is the step's time. An action is ordered by its name in the head: `mail(x) :- e(x).` In a body `+s(x)` means that the row has just come, `-s(x)` that it has just gone. A rule that orders an action or sets a timer needs something momentary in its body: an event, a timer, `now`, `+s` or `-s`. Changes made by rules are seen in the next step, or in the next phase: `.phase know` and, further down, `.phase act` put the rules after them into two. Both have to be named, since rules that stand before the first `.phase` belong to it. A row wished in and out at once is in.
- `on e(x) { .. }` is a handler of an event, a timer, or an action's outcome (`on mail.failed(x, why)`), with all its columns; `return` leaves it. It reads and writes states and timers by SQL; `now()` is the step's time; it orders an action by `do mail(x);`. Handlers run before the rules, and the rules see their changes, also as `+s(x)`. `on new(a, b)` gets the arguments of `clerk.new(a, b)`. `next_id()` gives a new number. `reject("why")` refuses the message and undoes the step.
- Steps (`rules` and `on`) have no access to the database's tables, to services or to `random()`, in SQL neither. A step may take 10 seconds; what takes long is an action.
- A state is looked for by its first column: `where id = $id` is cheap. That column holds no more than some 1,700 bytes. Without `order by` the rows come in an order that means nothing.
- A state's column of the type `any` takes documents, `$x`; of a value of any kind write `to_jsonb($x)`.
- `do mail(x: text) retry 3 { .. }` is an **action**. It runs after the step, may take long, may use the database's tables and services, and cannot touch the state; what it found it sends: `send self.sent(x);`. It says `retry n` or `once`: after an error or a crash a `retry` runs again, a `once` does not. `within "5 minutes"` after it limits the time of all tries. When it failed for good the actor has the event `mail.failed(x, why)`; a `once` that broke off, by a crash, by `within` or without an answer of the service, gives `mail.unknown(x)`, since nobody knows whether it happened; what it had sent before that may be there already. Both have all the action's arguments. `action.id` is the same in each try. As in a `task`, each of its SQL statements is a transaction of its own. Several actions run side by side.
- `cancel mail(x);` in a handler, `-mail(x) :- ..` in a rule, stop an action; `_` is any argument.
- A `fn` inside an actor sees its state; called by a handler it may write and order actions. From outside: `let c = clerk.new();`, `send c.e(1);`, and `ask c.f()` for an `fn` that only reads; the actor, the event and the `fn` have to be `pub` for that. `let r = call c.e(1);` sends, waits for the step, and gives what the step said by `reply(x)`; a `reject` is an error there. `ask` and `call` are not allowed in a step; `call` only in a `task` or an action. What is sent goes when the sender's transaction commits.
- From SQL, for an actor `clerk` of a module `shop`: `select shop.clerk_new(..)` makes one and gives its uuid; `select shop.clerk_e(id, 1)` or `insert into shop.clerk_e values (id, 1)` sends the event `e`; `select shop.clerk_f(id)` asks a `pub fn f`; `select .. from shop.clerk_s where actor = id` reads a `pub state s`. Actors live in msqld, in a database that is a file, and in tests. A message goes when the transaction is committed, and surely; with `set actor_send = async` the COMMIT does not wait for it. A message whose step failed is in `reeve_refused`, with the reason.
- `create or replace module` gives the new version to actors that live; a message sent after its COMMIT is taken by the new one. States and timers that are still there by name, columns and types keep their rows; a new column has to be `T?`. For others the text needs `on upgrade(old, other) { .. }`: its arguments are the former states' names, each a list of documents (null if there is nothing to carry over), and it writes the new states: `for r in old { sql insert into fresh values (${r.id}); }`. Without it the statement is refused as long as there are actors. A test makes an actor out of former rows: `let a = clerk.upgraded(@{old: @[@{id: 1}]});`.

## Services

`use service mail;` names a service that an administrator has set up. A call is `mail.send(@{to: $a, body: $b})`: one document in, one document out. `select * from reeve_methods` tells what each takes and gives.
Some methods give a stream: `let s = llm.stream(@{prompt: $p}); for part in s { .. } let used = s.result();`. It is read once, by `for` or by `rows(s)`; `s.result()` is the method's answer, after the end. An error of the service comes in the loop, after the messages before it. Leaving the loop ends the call. A field that is a stream to the service takes an array or a query: `speech.hear(@{language: "de", audio: ${sql select piece from pieces order by n}})`. A stream cannot be stored or sent, `rows(s)` can.
One of several kinds is a document with one field: `@{Paid: @{receipt: "r1", cents: 5}}`. What a service refuses is an error with `e.kind` (the name of its error, else `service_error`) and `e.data`; `unavailable`: it was not reached; `no_answer`, `bad_answer`: it is not known what it did.
Some methods give an object of the service, a value with methods of its own: `let snap = store.snapshot(@{at: 5}); let name = snap.users().find(@{id: 1});`. `reeve_methods` has them as `Snapshot.users`. It lives as long as this run: keep it in variables and documents, compare it, give it back to the same service as an argument; it cannot be stored, sent or given to SQL. `unavailable` of a call on it: the object is gone too, ask the service for a new one.
Services are called in actions and tasks only, and not inside `transaction { .. }`.
A module is a service too, for the modules of other databases: its `pub` functions and tasks, called as `shop.order(@{item: "nut", n: 2})`. A function `-> [Row]` with a closed schema gives a stream. So give the parameters of a `pub` function types. `select reeve_interface('shop')` shows what others see.

## Tests

`test "name" { .. }` runs and is rolled back. `assert(cond, "message")`. `error_of(fn() { .. })` gives the error or null and undoes what was written. For actors: `stub mail { fn send(m) { return @{ok: true}; } }` in place of the service (a method that gives a stream: `return stream(@[..], result);`; one that gives an object: a document of functions, `return @{at: fn() { return 5; }};`), and `pass(interval("3 days"));` delivers what was sent (a `call` does so too), moves the clock and makes all that is due on the way. In a test `call` and tasks are allowed.

# Seven programs

## 1. Orders

```
module orders;

schema Item  { sku: text, qty: int, price: numeric }
schema Order { id: int, customer: text, items: [Item], note: text? }

fn take(sku: text, qty: int) {
    let n = sql update stock set amount = amount - $qty where sku = $sku and amount >= $qty;
    if n == 0 { fail("no_stock", "not enough of ${sku}", @{sku: $sku, wanted: $qty}); }
}

pub fn accept(msg: any) {
    match msg {
        @{kind: "order", body} => {
            let o = body as Order;
            sql insert into orders (id, customer, note) values ($o.id, $o.customer, $o.note);
            for i in o.items { take(i.sku, i.qty); }
            sql insert into lines (order_id, sku, qty, price) select $o.id, sku, qty, price from $o.items;
            return @{ok: true, total: ${value(sql select sum(qty * price) from $o.items)}};
        }
        @{kind: "cancel", id} => {
            for l in rows(sql delete from lines where order_id = $id returning sku, qty) {
                sql update stock set amount = amount + $l.qty where sku = $l.sku;
            }
            return @{ok: true};
        }
        other => { fail("bad_message", "unknown message", other); }
    }
}

test "an order without stock leaves nothing" {
    sql insert into stock values ('A1', 0);
    let e = error_of(fn() {
        accept(@{kind: "order", body: @{id: 1, customer: "Ann", items: @[@{sku: "A1", qty: 1, price: 2.0}]}});
    });
    assert(e.kind == "no_stock");
}
```

## 2. Roads

```
module roads;

pub fn recent(t: relation, days: int) {
    return sql select * from $t where at > now() - $days * interval '1 day';
}

pub rules routes(road: relation) {
    reach(a, b) :- road(a, b).
    reach(a, c) :- reach(a, b), road(b, c).
    degree(a, n) :- road(a, _), n = count : { road(a, _) }.
}

pub fn stuck(city: text) {
    let open = recent(table("crm.roads"), 7);
    let ok = routes(sql { select a, b from $open where passable }).reach;
    return sql select id, dest from orders o
        where not exists (select 1 from $ok r where r.a = $city and r.b = o.dest);
}
```

## 3. A clerk who reminds

```
module shop;
use service mail;
const period = interval("3 days");

pub actor clerk {
    pub event placed(id: int, amount: numeric, address: text);
    pub event paid(id: int);
    pub state open(id: int, amount: numeric, address: text);
    state undelivered(address: text);
    timer remind(at: timestamptz, id: int);

    on placed(id, amount, address) {
        if amount <= 0 { reject("the amount must be positive"); }
        if exists(sql select 1 from open where id = $id) { reject("order ${id} is there already"); }
        reply(@{total: ${debt() + amount}});
    }

    rules {
        +open(i, s, a) :- placed(i, s, a).
        +remind(t + $period, i) :- placed(i, _, _), now(t).
        -open(i, s, a) :- paid(i), open(i, s, a).
        letter(a, cat("Still open: ", to_string(i))) :- remind(_, i), open(i, _, a).
        +remind(t + $period, i) :- remind(_, i), open(i, _, _), now(t).
        +undelivered(a) :- letter.failed(a, _, _).
    }

    do letter(address: text, body: text) retry 3 {
        mail.send(@{to: $address, body: $body, key: $action.id});
    }

    pub fn debt() { return value(sql select coalesce(sum(amount), 0) from open); }
}

pub task place(c: actor, id: int, amount: numeric, address: text) {
    let r = call c.placed(id, amount, address);
    return r.total;
}

test "a letter after three days, none after payment" {
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let c = clerk.new();
    assert(place(c, 1, 10.50, "ann@example.org") == 10.50);
    pass(interval("4 days"));
    assert(sent == @["ann@example.org"]);
    send c.paid(1);
    pass(interval("10 days"));
    assert(len(sent) == 1 and ask c.debt() == 0);
}
```

## 4. A robot's head

```
module robot;
use service llm;  use service arm;  use service speech;
const patience = interval("1500 ms");
schema Proposal { act: text, object: text }

pub actor head {
    pub event heard(id: int, who: text, words: text);
    pub event saw(o: text, kind: text, place: text, sure: int);
    event proposed(id: int, act: text, o: text);
    event arm_done(id: int);
    state at(o: text, kind: text, place: text);
    state thinks(id: int);
    state running(id: int, act: text, o: text);
    timer late(at: timestamptz, id: int);

    rules {
        .phase sense
        -at(o, k, p) :- saw(o, _, q, c), c >= 60, at(o, k, p), p != q.
        +at(o, k, p) :- saw(o, k, p, c), c >= 60.
        -thinks(j) :- heard(i, _, _), thinks(j), j < i.
        +thinks(i) :- heard(i, _, _).
        +late(t + $patience, i) :- heard(i, _, _), now(t).

        .phase judge
        danger(cat(o, " is near the arm")) :- at(o, "child", "table").
        refused(i, "I do not see it") :- proposed(i, _, o), !at(o, _, _).
        refused(i, "that is no longer asked") :- proposed(i, _, _), !thinks(i).
        refused(i, "the arm is busy") :- proposed(i, _, _), running(_, _, _).
        refused(i, w) :- proposed(i, _, _), danger(w).

        .phase act
        think(i, w, t) :- heard(i, w, t).
        move(i, a, o) :- proposed(i, a, o), !refused(i, _).
        +running(i, a, o) :- proposed(i, a, o), !refused(i, _).
        -thinks(i) :- proposed(i, _, _), thinks(i).
        -running(i, a, o) :- arm_done(i), running(i, a, o).
        -running(i, a, o) :- +danger(_), running(i, a, o).
        stop(i, w) :- +danger(w), running(i, _, _).
        speak(cat("I will not: ", w)) :- refused(_, w).
        speak("one moment") :- late(_, i), thinks(i).
        speak(cat("I do not know whether I did it: ", o)) :- move.unknown(_, _, o).
    }

    do think(id: int, who: text, words: text) retry 2 {
        let scene = rows(ask self.scene());
        let p = llm.answer(@{who: $who, words: $words, scene: $scene}) as Proposal;
        send self.proposed(id, p.act, p.object);
    }
    do move(id: int, act: text, o: text) once {
        arm.perform(@{id: $action.id, act: $act, object: $o});
        send self.arm_done(id);
    }
    do stop(id: int, why: text) retry 5 { arm.stop(@{why: $why}); }
    do speak(words: text) once { speech.say(@{text: $words}); }

    fn scene() { return sql select o, kind, place from at; }
}
```

## 5. An import

```
module imports;

schema Person { email: text, born: date, tags: [text] }

pub fn prepare() {
    sql {
        create table if not exists people (email text primary key, born date, tags text[]);
        create table if not exists rejected (line int, why text, data jsonb);
    }
}

pub fn load(lines: [any], limit: int) {
    let bad = 0;
    for i in 0..len(lines) {
        try {
            let p = lines[i] as Person;
            sql insert into people values ($p.email, $p.born, $p.tags)
                on conflict (email) do update set born = excluded.born, tags = excluded.tags;
        } catch e {
            bad = bad + 1;
            sql insert into rejected values (${i + 1}, $e.message, ${lines[i]});
            if bad > limit { fail("too_many", "more than ${limit} bad lines", @{at: ${i + 1}}); }
        }
    }
    return @{read: ${len(lines)}, bad: $bad};
}
```

## 6. A model with a memory

```
module assistant;
use service llm;

pub actor talk {
    pub event asked(n: int, words: text);
    event part(n: int, piece: text);
    event done(n: int, words: text);
    pub event stopped();
    pub state answer(n: int, words: text);
    state busy(n: int, words: text);

    on asked(n, words) {
        for b in rows(sql select n, words from busy) { cancel reply(b.n, b.words); }
        sql delete from busy;
        sql insert into busy values ($n, $words);
        sql insert into answer values ($n, '');
        do reply(n, words);
    }
    on part(n, piece) { sql update answer set words = words || $piece where n = $n; }
    on done(n, words) {
        sql delete from busy where n = $n;
        sql update answer set words = $words where n = $n;    // the parts of a try that broke off are in it
    }

    rules {
        -reply(n, w) :- stopped(), busy(n, w).
        -busy(n, w) :- stopped(), busy(n, w).
        -busy(n, w) :- reply.failed(n, w, _), busy(n, w).
    }

    do reply(n: int, words: text) retry 1 {
        let known = rows(sql select fact from facts order by similarity(fact, $words) desc limit 5);
        let all = "";
        for p in llm.stream(@{prompt: $words, facts: $known}) {
            send self.part(n, p.text);
            all = all || p.text;
        }
        sql insert into talks (question, answer) values ($words, $all);
        send self.done(n, all);
    }
}

test "an answer comes in parts, and once, though the line breaks" {
    sql create extension if not exists pg_trgm;
    sql { create table facts (fact text); create table talks (question text, answer text); }
    let tries = 0;
    stub llm {
        fn stream(p) {
            tries = tries + 1;
            if tries == 1 { return stream(@[@{text: "It is "}], fn() { fail("no_answer", "the line is dead"); }); }
            return stream(@[@{text: "It is "}, @{text: "noon."}]);
        }
    }
    let t = talk.new();
    send t.asked(1, "What is the time?");
    pass(interval("1 hour"));
    assert(value(sql select answer from talks) == "It is noon.");
    assert(value(sql select words from assistant.talk_answer where actor = $t) == "It is noon.");
}
```

## 7. A house

What a sensor says is known, what a silent one said is not. A rule with an exception, a library for time, and a question that is answered with reasons.

```
module house;
const long = interval("10 minutes");

pub actor watcher {
    pub event room(name: text, kind: text);
    pub event told(room: text, hot: bool);
    pub event silent(room: text);
    state rooms(name: text, kind: text);
    pub state hot(room: text) open;

    rules {
        .use time
        .phase know
        +rooms(r, k) :- room(r, k).

        // Hot, not hot, or not known: a silent sensor takes back what it said.
        +hot(r) :- told(r, "true").
        +!hot(r) :- told(r, "false").
        -hot(r) :- silent(r).
        may hot(r) :- rooms(r, _).

        // One word for each room; where two rules say different ones, the one that is over the other counts.
        .decl care(room: text, what: text) key room
        usual: care(r, "call") :- rooms(r, _).
        sauna: care(r, "leave") :- rooms(r, "sauna").
        .over sauna usual

        .init heat = time.Held<text>(hot)
        heat.span($long).
        warn(r, "hot for ten minutes") :- heat.came(r, _), care(r, "call").

        .phase look
        warn(r, "the sensor is silent, have a look") :- silent(r), gap hot(r), care(r, "call").
    }

    do warn(room: text, why: text) retry 3 { sql insert into call values ($room, $why); }
}

test "a hot kitchen is told of, a hot sauna is not" {
    let w = watcher.new();
    send w.room("kitchen", "room");
    send w.room("bath", "sauna");
    send w.told("kitchen", true);
    send w.told("bath", true);
    pass(interval("9 minutes"));
    assert(count(sql select from call) == 0);
    pass(interval("2 minutes"));
    assert(rows(sql select room, why from call) == @[@{room: "kitchen", why: "hot for ten minutes"}]);
    let why = value(sql select reeve_actor_why($w, 'care("bath", _)'));
    assert(strpos(why, "'sauna' is over 'usual'") > 0, why);
}

test "silence is not cold" {
    let w = watcher.new();
    send w.room("hall", "room");
    send w.told("hall", true);
    pass(interval("5 minutes"));
    send w.silent("hall");
    pass(interval("1 hour"));
    assert(value(sql select why from call) == "the sensor is silent, have a look");
    send w.told("hall", false);
    pass(interval("1 minute"));
    let why = value(sql select reeve_actor_why($w, 'hot("hall")'));
    assert(strpos(why, "!hot(\"hall\")") > 0, why);
}
```
