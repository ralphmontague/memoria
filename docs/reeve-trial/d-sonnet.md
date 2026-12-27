## 1. Payouts

```
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
const hour = interval("1 hour");
const duty = "payments-duty@example.org";

actor account {
    event deposit(amount: numeric);
    event request(ref: text, recipient: text, amount: numeric, address: text);
    event settled(ref: text, outcome: text);

    state owner(number: text);
    pub state balance(amount: numeric);
    pub state payments(ref: text, recipient: text, amount: numeric, address: text, status: text);
    timer recheck(at: timestamptz, ref: text, key: text, deadline: timestamptz);

    on new(number) {
        sql insert into owner values ($number);
        sql insert into balance values (0);
    }

    on deposit(amount) {
        if amount <= 0 { reject("the amount must be positive"); }
        sql update balance set amount = amount + $amount;
    }

    on request(ref, recipient, amount, address) {
        if amount <= 0 {
            reply(@{accepted: false, reason: "the amount must be positive"});
        } else if exists(sql select 1 from payments where ref = $ref) {
            reply(@{accepted: false, reason: "the reference was used already"});
        } else if money() < amount {
            reply(@{accepted: false, reason: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payments values ($ref, $recipient, $amount, $address, 'sent');
            do payout(key_of(ref), ref, recipient, amount);
            reply(@{accepted: true, balance: ${money()}});
        }
    }

    on settled(ref, outcome) {
        let p = row(sql select amount, address, status from payments where ref = $ref);
        // a second answer about a finished payment changes nothing
        if p.status == "sent" or p.status == "unknown" {
            if outcome == "paid" {
                sql update payments set status = 'paid' where ref = $ref;
            } else if outcome == "refused" {
                sql update payments set status = 'refused' where ref = $ref;
                sql update balance set amount = amount + $p.amount;
                do bounced(p.address, ref);
            } else {
                doubt(ref);
            }
        }
    }

    on payout.failed(key, ref, recipient, amount, why) { doubt(ref); }
    on payout.unknown(key, ref, recipient, amount) { doubt(ref); }

    rules {
        look(k, r) :- recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t <= d.
        +recheck(t + $minute, r, k, d) :-
            recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t <= d.
        escalate(r, k) :- recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t > d.
    }

    // once: a payment is sent to the bank at most one time
    do payout(key: text, ref: text, recipient: text, amount: numeric) once within "2 minutes" {
        // GUESS: bank.pay answers @{status: "paid" | "refused" | ..}
        let a = bank.pay(@{key: $key, to: $recipient, amount: $amount});
        send self.settled(ref, a.status);
    }

    do look(key: text, ref: text) retry 1 within "40 seconds" {
        // GUESS: bank.status answers @{status: "paid" | "not_known" | "refused"}
        let a = bank.status(@{key: $key});
        send self.settled(ref, a.status);
    }

    do bounced(address: text, ref: text) retry 5 within "2 minutes" {
        mail.send(@{to: $address, body: "The bank refused payment ${ref}. The money is back on the account.", key: $action.id});
    }

    do escalate(ref: text, key: text) retry 5 within "2 minutes" {
        mail.send(@{to: $duty, body: "Fate of payment ${ref} (key ${key}) is not known after an hour.", key: $action.id});
    }

    fn money() { return value(sql select amount from balance); }
    fn status_of(ref: text) { return value(sql select status from payments where ref = $ref); }
    fn key_of(ref: text) { return "${value(sql select number from owner)}/${ref}"; }

    fn doubt(ref: text) {
        let n = sql update payments set status = 'unknown' where ref = $ref and status = 'sent';
        if n == 1 {
            sql insert into recheck values (now() + $minute, $ref, ${key_of(ref)}, now() + $hour);
        }
    }
}

pub task pay(a: actor, ref: text, recipient: text, amount: numeric, address: text) {
    return call a.request(ref, recipient, amount, address);
}

test "too little money" {
    let a = account.new("A-1");
    send a.deposit(10);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(not r.accepted and r.reason == "not enough money");
    assert(ask a.money() == 10);
    assert(ask a.status_of("r1") == null);
}

test "the bank refuses" {
    let mails = @[];
    stub bank { fn pay(m) { return @{status: "refused"}; } }
    stub mail { fn send(m) { mails.push(m.to); return @{ok: true}; } }
    let a = account.new("A-1");
    send a.deposit(100);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(r.accepted and r.balance == 70);
    pass(interval("1 second"));
    assert(ask a.status_of("r1") == "refused");
    assert(ask a.money() == 100);
    assert(mails == @["ann@example.org"]);
}

test "not known at first, paid as it turns out" {
    let asked = 0;
    stub bank {
        fn pay(m) { fail("net", "connection lost", @{}); }
        fn status(m) {
            asked = asked + 1;
            if asked < 3 { return @{status: "not_known"}; }
            return @{status: "paid"};
        }
    }
    let a = account.new("A-1");
    send a.deposit(100);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(r.accepted);
    pass(interval("1 second"));
    assert(ask a.status_of("r1") == "unknown");
    pass(interval("10 minutes"));
    assert(ask a.status_of("r1") == "paid");
    assert(ask a.money() == 70 and asked == 3);
}
```

## 2. Courses

```
module courses;

// (a)
rules equal(same_as: relation) {
    eq(a, b) :- same_as(a, b).
    eq(a, b) :- same_as(b, a).
    eq(a, c) :- eq(a, b), eq(b, c).
}

rules study(requires: relation, eq: relation, passed: relation, wishes: relation, students: relation) {
    known(c) :- requires(c, _).
    known(c) :- requires(_, c).
    known(c) :- eq(c, _).
    known(c) :- passed(_, c).
    known(c) :- wishes(_, c).

    have(student, course) :- passed(student, course).
    have(s, d) :- passed(s, c), eq(c, d).

    blocked(student, course) :- students(student), requires(course, n), !have(student, n).
    may(student, course) :- students(student), known(course), !have(student, course), !blocked(student, course).

    lacks(student, course, missing) :-
        wishes(student, course), students(student), !have(student, course),
        requires(course, missing), !have(student, missing).
    lacks(s, c, deeper) :- lacks(s, c, m), requires(m, deeper), !have(s, deeper).
}

fn solve(passed: relation, students: relation) {
    let eq = equal(sql { select a, b from same_as }).eq;
    return study(sql { select course, needs from requires }, eq, passed,
                 sql { select student, course from wishes }, students);
}

// (b)
pub fn may_take(student: int) {
    let may = solve(sql { select student, course from passed },
                    sql { select $student as student }).may;
    return sql select course from $may order by course;
}

// (c)
pub fn impossible() {
    let lacks = solve(sql { select student, course from passed },
                      sql { select distinct student from wishes }).lacks;
    // GUESS: an SQL array in a row comes out as a document's array
    return rows(sql select student, course, array_agg(missing order by missing) as missing
                    from $lacks group by student, course order by student, course);
}

// (d) A requirement is met by the course or by one that counts as it, so a plain
// circle in `requires` may have a way round it. First find what can ever be taken.
rules round(requires: relation, eq: relation, got: relation) {
    known(course) :- requires(course, _).
    known(c) :- requires(_, c).
    known(c) :- eq(c, _).
    have(c) :- got(c).
    have(d) :- got(c), eq(c, d).
    unmet(c) :- requires(c, n), !have(n).
    can(course) :- known(course), !unmet(course).
}

rules loops(requires: relation, eq: relation, can: relation) {
    meets(n, n) :- requires(_, n).
    meets(n, d) :- requires(_, n), eq(n, d).
    link(a, b) :- requires(a, n), meets(n, b), !can(a), !can(b).
    path(a, b) :- link(a, b).
    path(a, c) :- path(a, b), link(b, c).
    circle(course) :- path(course, course).
}

pub fn never() {
    let requires = sql select course, needs from requires;
    let eq = equal(sql { select a, b from same_as }).eq;
    let got = @[];
    while true {
        let can = round(requires, eq, sql { select unnest($got) as course }).can;
        let next = @[r.course for r in rows(can)];
        if len(next) == len(got) { break; }
        got = next;
    }
    let circle = loops(requires, eq, sql { select unnest($got) as course }).circle;
    return sql select course from $circle order by course;
}

// (e)
pub fn after(student: int, extra: [text]) {
    let passed = sql select student, course from passed
                     union select $student, unnest($extra);
    let may = solve(passed, sql { select $student as student }).may;
    return sql select course from $may order by course;
}

test "courses" {
    sql {
        insert into requires values ('algebra2', 'algebra1'), ('calculus', 'algebra2'),
                                    ('x', 'y'), ('y', 'x');
        insert into same_as values ('algebra1', 'basics');
        insert into passed values (1, 'basics');
        insert into wishes values (1, 'calculus');
    }
    assert(@[r.course for r in rows(may_take(1))] == @["algebra2"]);
    assert(impossible() == @[@{student: 1, course: "calculus", missing: @["algebra2"]}]);
    assert(@[r.course for r in rows(never())] == @["x", "y"]);
    assert(@[r.course for r in rows(after(1, @["algebra2"]))] == @["calculus"]);
    assert(count(sql select 1 from passed) == 1);
}
```

## 3. Reading

1. `f1()` returns 1, because the query runs at `count`, after the update, when the prices are 8, 12 and 24.
2. `f2()` returns `@{a: 3, b: 2, n: 2}`, because `push` gives only `a` a longer array and the query keeps `$least = 5` from where it was written.
3. `f3()` returns `@{n: 11, rows: 3}`, because `catch` undoes the insert and variables keep their values.
4. `f4()` returns `"neither"`, because `x` is null, so both `x < 5` and `not (x < 5)` are null and count as false.
5. The first call returns null, since a missing `text?` field becomes null. The second fails in `d as Line`, since `colour` is not in the schema and the schema has no `..`.
6. `lit` becomes empty at second 60, because the first timer removes every `lit` row, including the one from second 30. `tell` is ordered twice, once for each step in which a `lit` row has just come.
7. `log` has 2 rows, because each SQL statement in an action commits by itself and the second try inserts again.

Wrong lines in `module wrong`:

- `return sql select * from people where town = city;` fails when run (or compares two columns), because `city` without `$` is a column. Correct: `return sql select * from people where town = $city;`
- `pub fn invite(id: int) {` is wrong because a `fn` may not call a service. Correct: `pub task invite(id: int) {`
- `mail.send(@{to: who.email, body: "Come, ${who.name}"});` is wrong because a variable's field in a literal is written `$x.field`. Correct: `mail.send(@{to: $who.email, body: "Come, ${who.name}"});`
- `pub fn lend(lib: actor, book: text) {` is wrong because `call` is allowed only in a task or an action. Correct: `pub task lend(lib: actor, book: text) {`
- `let n = count(sql select 1 from $t, 2);` is refused, because the SQL reads `, 2` as part of FROM. From the name `double` I take the intent to be: `let n = 2 * count(sql select 1 from $t);`
- `insert into seen values ($n);` is refused, because SQL begins with `sql`. Correct: `sql insert into seen values ($n);`
- `sql insert into visits values ($n);` is refused, because a step has no access to tables. Correct: `do save(n, "visit");` (the action does the insert).
- `+total(x + n) :- hit(n), total(x).` gives a wrong result, because the old row stays. Correct: `+total(x + n) :- hit(n), total(x). -total(x) :- hit(n), n != 0, total(x).` The state also starts empty, so it needs `on new() { sql insert into total values (0); }`.
- `warn("many") :- total(x), x > 100.` is refused, because an action's rule needs something momentary. Correct: `warn("many") :- +total(x), x > 100.`
- `note(n, "failed") :- save.failed(n).` is refused, because `save.failed` has both arguments and the reason. Correct: `note(n, "failed") :- save.failed(n, _, _).`
- `do warn(what: text) { .. }` is refused, because it says neither `retry n` nor `once`. Correct: `do warn(what: text) once { mail.send(@{to: "me", body: $what}); }`
- `do note(n: int, what: text) retry 3 { sql insert into seen values ($n); }` is wrong because an action cannot touch the state. Correct: `do note(n: int, what: text) retry 3 { send self.noted(n); }`, with `event noted(n: int);` and `on noted(n) { sql insert into seen values ($n); }`.

## Notes

### Silent or ambiguous

- A `once` action that raises or exceeds `within`: is it `.failed` or `.unknown`? The service may have acted either way. I treat both as unknown fate.
- "`mail.failed(x, why)` ... Both have all the action's arguments" while `mail.unknown(x)` has no `why`. I took failed = arguments plus reason, unknown = arguments only.
- The text does not say whether `return` works in an `on` handler. I used `else if` chains.
- How a service reports a business refusal (a returned field or an error) is up to the service. I assumed a `status` field.
- In a test, the text does not say when something sent is delivered. I call `pass` after every `send`, and after `call` to let actions run. I do not know whether `call` alone already ran them, which would break my `"unknown"` assertion's timing.
- Whether a state holds duplicate rows is not said. It matters for `+total`.
- Whether `-total(x)` and `+total(x)` of the same row in one step cancel is not said, hence my `n != 0`.
- Whether `if len(..) == ..` sees an empty `unnest($got)` with a known element type is not said.
- `actor` as a parameter type does not name which actor, so I assume `ask` and `call` are checked at run time.
- "not passed yet": I excluded courses that count as a passed one.

### Wanted and could not, or awkward

- (d) needs recursion through "for all requirements", which negation in one `rules` block cannot express. I wrote a `while` loop that calls `rules` until nothing changes.
- `rules` take no scalar parameter in the description, so the student goes in as a one-row relation `sql { select $student as student }`.
- A rule cannot call a `fn`, so the bank's key had to be stored in the timer.
- `known` and `eq` are repeated between rule blocks. I did not see a way to include one in another, so I pass relations.
- A query that unites `passed` with an array needs `select $student, unnest($extra)`, which is fine but indirect.

### Habits corrected

- I first wrote `bank.state(..)`; `state` is a declaration word here, so I renamed it `status`.
- I first wrote `retry 3` on the payout with `action.id` as an idempotency key. The task gives no such promise from the bank, so it became `once`.
- I first wrote `if ... { return; }` guards in handlers, as in JavaScript or Rust.