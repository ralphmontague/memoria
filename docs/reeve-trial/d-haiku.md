# Reeve trial

## 1. Payouts

```
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
// GUESS: the operator who is told when a payment stays unknown for an hour
const ops_address = "ops@example.org";

actor account {
    event deposit(amount: numeric);
    event request(ref: text, recipient: text, amount: numeric);
    event answer(ref: text, verdict: text);
    event status_is(ref: text, outcome: text);

    pub state balance(amount: numeric);
    pub state payments(ref: text, recipient: text, amount: numeric, phase: text);
    state owner(address: text);
    state unsure(ref: text, since: timestamptz);
    timer poll(at: timestamptz, ref: text);

    // GUESS: the client's address and the opening balance are the arguments of account.new
    on new(address, opening) {
        sql insert into owner values ($address);
        sql insert into balance values ($opening);
    }

    on deposit(amount) {
        sql update balance set amount = amount + $amount;
    }

    // A refusal is a reply, not a reject: reject would make the call an error.
    on request(ref, recipient, amount) {
        if exists(sql select 1 from payments where ref = $ref) {
            reply(@{refused: "the reference was used already"});
        } else if amount <= 0 {
            reply(@{refused: "the amount must be positive"});
        } else if value(sql select amount from balance) < amount {
            reply(@{refused: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payments values ($ref, $recipient, $amount, 'sent');
            do transfer(ref, recipient, amount);
            reply(@{accepted: true, left: ${value(sql select amount from balance)}});
        }
    }

    on answer(ref, verdict) {
        if verdict == "paid" {
            sql update payments set phase = 'paid' where ref = $ref;
        } else if verdict == "refused" {
            refund(ref);
            let addr = value(sql select address from owner);
            do notify(addr, "The payment ${ref} was refused. The money is back on the account.");
        }
    }

    // A failed or cut-off transfer has an unknown fate: it is asked about, never paid again.
    on transfer.failed(ref, recipient, amount, why) {
        sql insert into unsure values ($ref, now());
    }

    on transfer.unknown(ref, recipient, amount) {
        sql insert into unsure values ($ref, now());
    }

    on status_is(ref, outcome) {
        if exists(sql select 1 from unsure where ref = $ref) {
            let since = value(sql select since from unsure where ref = $ref);
            if outcome == "paid" {
                sql update payments set phase = 'paid' where ref = $ref;
                sql delete from unsure where ref = $ref;
            } else if outcome == "refused" {
                refund(ref);
                sql delete from unsure where ref = $ref;
                let addr = value(sql select address from owner);
                do notify(addr, "The payment ${ref} was refused. The money is back on the account.");
            } else if now() - since >= interval("1 hour") {
                sql update payments set phase = 'unknown' where ref = $ref;
                sql delete from unsure where ref = $ref;
                do tell_person(ref);
            }
        }
    }

    rules {
        +poll(t + $minute, r) :- +unsure(r, _), now(t).
        +poll(t + $minute, r) :- poll(_, r), unsure(r, _), now(t).
        ask_status(r) :- poll(_, r), unsure(r, _).
    }

    // GUESS: "once within" is the order of the clauses; the text gives both words, not their order.
    do transfer(ref: text, recipient: text, amount: numeric) once within "2 minutes" {
        let r = bank.pay(@{key: $ref, recipient: $recipient, amount: $amount});
        send self.answer(ref, r.outcome);
    }

    do ask_status(ref: text) retry 3 within "2 minutes" {
        let r = bank.lookup(@{key: $ref});
        send self.status_is(ref, r.outcome);
    }

    do notify(address: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $address, body: $body});
    }

    do tell_person(ref: text) retry 3 within "2 minutes" {
        mail.send(@{to: $ops_address, body: "The payment ${ref} is still not known after an hour. Check it at the bank."});
    }

    fn refund(ref: text) {
        sql update balance set amount = amount + (select amount from payments where ref = $ref);
        sql update payments set phase = 'refused' where ref = $ref;
    }

    fn money() { return value(sql select amount from balance); }
    fn phase_of(ref: text) { return value(sql select phase from payments where ref = $ref); }
}

// The client's call: it returns the actor's answer.
pub task payout(acc: actor, ref: text, recipient: text, amount: numeric) {
    let r = call acc.request(ref, recipient, amount);
    return r;
}

test "too little money" {
    let c = account.new("ann@example.org", 5);
    let r = payout(c, "r1", "shop", 10);
    assert(r.refused == "not enough money");
    assert(ask c.money() == 5);
}

test "a payment the bank refuses goes back, and the client gets a mail" {
    let sent = @[];
    stub bank {
        fn pay(m) { return @{outcome: "refused"}; }
    }
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let c = account.new("ann@example.org", 20);
    let r = payout(c, "r1", "shop", 10);
    assert(r.accepted == true);
    // GUESS: pass runs the due actions
    pass(interval("1 second"));
    assert(ask c.money() == 20);
    assert(ask c.phase_of("r1") == "refused");
    assert(sent == @["ann@example.org"]);
}

test "a payment whose fate is not known at first is paid as it turns out" {
    let asks = @[];
    stub bank {
        fn pay(m) { fail("timeout", "no answer from the bank"); }
        fn lookup(m) {
            asks.push(1);
            if len(asks) < 3 { return @{outcome: "not known"}; }
            return @{outcome: "paid"};
        }
    }
    let c = account.new("ann@example.org", 20);
    let r = payout(c, "r1", "shop", 10);
    assert(r.accepted == true);
    pass(interval("4 minutes"));
    assert(len(asks) == 3);
    assert(ask c.phase_of("r1") == "paid");
    assert(ask c.money() == 10);
}
```

## 2. Courses

```
module courses;

pub fn setup() {
    // GUESS: the tables are not created by the description, so the module creates them
    sql {
        create table if not exists requires (course text, needs text);
        create table if not exists same_as (a text, b text);
        create table if not exists passed (student int, course text);
        create table if not exists wishes (student int, course text);
    }
}

pub rules catalog(req: relation, same: relation, passed: relation, wish: relation) {
    link(a, b) :- same(a, b).
    link(a, b) :- same(b, a).
    counts(a, b) :- link(a, b).
    counts(a, c) :- counts(a, b), link(b, c).
    known(c) :- req(c, _).
    known(c) :- req(_, c).
    known(c) :- same(c, _).
    known(c) :- same(_, c).
    known(c) :- passed(_, c).
    known(c) :- wish(_, c).
    pupil(s) :- passed(s, _).
    pupil(s) :- wish(s, _).
    has(student, course) :- passed(student, course).
    has(student, course) :- passed(student, mid), counts(mid, course).
    needs(course, need) :- req(course, need).
    needs(course, need) :- needs(course, mid), req(mid, need).
    blocked(student, course) :- pupil(student), needs(course, need), !has(student, need).
    ready(student, course) :- pupil(student), known(course), !has(student, course), !blocked(student, course).
    lacks(student, course, missing) :- wish(student, course), !has(student, course), needs(course, missing), !has(student, missing).
    cycle(course) :- needs(course, course).
}

// What a student may take now: not passed yet, and all that it needs is passed or counts as passed.
pub fn may_take(student: int) {
    let r = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).ready;
    return @[x.course for x in rows(sql select course from $r where student = $student)];
}

// For each wish that is not possible now: the needed courses missing at any depth.
pub fn gaps() {
    let lacks = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).lacks;
    let out = @[];
    for p in sql select distinct student, course from $lacks {
        out.push(@{
            student: $p.student,
            course: $p.course,
            missing: @[m.missing for m in rows(sql select missing from $lacks where student = $p.student and course = $p.course)]
        });
    }
    return out;
}

// Courses that need themselves in a circle.
pub fn never_takable() {
    let c = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed },
        sql { select student, course from wishes }
    ).cycle;
    return @[x.course for x in rows(sql select distinct course from $c)];
}

// What a student could take after passing the courses in extra. Nothing is written.
pub fn could_take_after(student: int, extra: [text]) {
    let r = catalog(
        sql { select course, needs from requires },
        sql { select a, b from same_as },
        sql { select student, course from passed union all select $student, unnest($extra) },
        sql { select student, course from wishes }
    ).ready;
    return @[x.course for x in rows(sql select course from $r where student = $student)];
}

test "courses" {
    setup();
    sql {
        insert into requires values ('db', 'algo'), ('algo', 'math'), ('p', 'q'), ('q', 'p');
        insert into same_as values ('math', 'math1');
        insert into passed values (1, 'math1');
        insert into wishes values (1, 'db'), (1, 'p');
    }
    assert(may_take(1) == @["algo"]);
    assert(len(gaps()) == 2);
    assert(len(never_takable()) == 2);
    assert(could_take_after(1, @["algo"]) == @["db"]);
}
```

## 3. Reading

1. `f1()` returns 1. The query `cheap` is not run where it is written, so `count(cheap)` runs after the update, when only `a` (now 8) is below 10.
2. `f2()` returns `@{a: 3, b: 2, n: 2}`. Documents do not change, so `b` keeps `[1, 2]`, and the query kept `least` at 5 from where it was written, so `b` (6) and `c` (12) count.
3. `f3()` returns `@{n: 11, rows: 3}`. The variables keep their values (1 + 10), and the try undid the insert, so three rows remain.
4. `f4()` returns "neither". `x` is null, so `x < 5` is null and counts as false, and `not (x < 5)` is null and counts as false too.
5. `f5(@{sku: "a", qty: 1})` returns null, since the missing `note` is a `T?` field and becomes null. `f5(@{sku: "a", qty: 1, colour: "red"})` fails with an error, since the schema names no `colour` and has no `..`.
6. `lit` becomes empty at second 60, when the timer from second 0 fires and removes both rows, the one from second 0 and the one from second 30. `tell` is ordered 2 times, once for each new `lit` row.
7. `log` has 2 rows for this action. The insert is a transaction of its own that committed before `mail.send` failed, and the retry ran it again.

The module `wrong` has these errors:

- `return sql select * from people where town = city;` fails when it runs, since `city` is read as a column. Fix: `where town = $city`.
- `pub fn invite(id: int)` calls `mail.send`, which is refused at definition, since services are called in actions and tasks only. `who` can also be null, and `who.email` then fails. Fix:

  ```
  pub task invite(id: int) {
      let who = row(sql select name, email from people where id = $id);
      if who == null { fail("no_person", "no such person", @{id: $id}); }
      mail.send(@{to: $who.email, body: "Come, ${who.name}"});
  }
  ```
- `pub fn lend(lib: actor, book: text)` calls `call` in a fn, which is refused: `call` is allowed in a task or an action. Fix: `pub task lend(...)`. No actor in this module has `wanted`, so the module cannot show whether the call works at all.
- `let n = count(sql select 1 from $t, 2);` is refused at definition, since a number is not a relation. The name says "double", so the likely intent is `let n = count(sql select 1 from $t); return n * 2;`.
- `insert into seen values ($n);` in `on hit` lacks the word `sql`, so it is refused at definition. Fix: `sql insert into seen values ($n);`.
- `sql insert into visits values ($n);` in `on hit` writes a database table, which a step may not touch. Fix: remove the line and add the rule `save(n, "visit") :- hit(n).` to `rules`, so the existing action does the insert.
- `+total(x + n) :- hit(n), total(x).` never fires, since `total` has no row to start from, and gives wrong results when it does, since old rows are never removed. Fix: add `on new() { sql insert into total values (0); }` and the rule `-total(x) :- hit(n), total(x).` next to the plus rule.
- `warn("many") :- total(x), x > 100.` orders an action with nothing momentary in its body, which is refused at definition. Fix: `warn("many") :- +total(x), x > 100.`
- `note(n, "failed") :- save.failed(n).` has the wrong arity: `save` has two arguments, so the event has two. Fix: `note(n, "failed") :- save.failed(n, _).`
- `do warn(what: text) { ... }` has no `retry` or `once`, which is refused at definition. Fix: `do warn(what: text) retry 3 { ... }`.
- `do note(n: int, what: text) retry 3 { sql insert into seen values ($n); }` writes an actor state from an action, which an action may not do, and it lacks `sql`. Fix: the action sends back `do note(n: int, what: text) retry 3 { send self.noted(n); }`, with `event noted(n: int);` and `on noted(n) { sql insert into seen values ($n); }`.

## Notes

(1) Silent or ambiguous, and what I assumed.
- Whether `once within "2 minutes"` or `within` after the clause is the right order. I used `once within`.
- Whether `pass` runs due actions. The tests assume it does.
- What `on new(...)` receives. I assumed `account.new(address, opening)` gives the handler its two arguments.
- A `once` that fails with an error gives `.failed`, and one cut off gives `.unknown`. The text says a payment of unknown fate is asked about, so I handled both the same way.
- Whether `return` is allowed in an `on` handler, and whether a `fn` may order an action. I avoided both.
- Where the client's address comes from. The text does not say, so I stored it in `on new`.
- Task 2 gives tables without creating them. I added `setup()`.
- Whether `not null` is null in a condition. I read it as in SQL, so `f4` returns "neither".
- Whether `state` and `to` are reserved words. I avoided them.
- Whether a rule head can take a `$` value and arithmetic, as in `+poll(t + $minute, r)`. I copied the shape of `+remind(t + $period, i)`.

(2) Wanted, but could not write, or awkward.
- A rule gives rows, not a nested array. `gaps` needs a loop over distinct pairs and a second query for each, on the same relation.
- Rules cannot read tables, so each function repeats the four argument queries of `catalog`. I did not know whether a rule call can be stored in a function and returned for reuse.
- The one-hour limit sits in a handler, not in a rule, because I was unsure whether a rule can compare a stored time with `now()`.
- A test cannot simulate a cut-off `once`, so the unknown path is tested only through a stub that fails.
- A time limit can be given only per action. Nothing bounds a payment as a whole.

(3) Habits from other languages, corrected.
- In the actor I first named the state column `state` and the function `balance`, which clashes with the state of that name. I renamed them to `phase` and `money`.
- In the catalog calls I first wrote the queries without braces. Several arguments need braces, so I put each one in `sql { }`.
- In the corrected `invite` and the `bank` body I first wrote `to: ops_address` in a literal. A variable in a literal is `$name`, so it became `$ops_address`.
- I wrote `where town = city`, the way SQL in other languages takes host variables, and corrected it to `$city`.
