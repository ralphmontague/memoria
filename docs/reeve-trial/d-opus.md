## 1. Payouts

```
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
const pause = interval("10 minutes");
const asks = 60;

// What the bank says to `pay` and to `status`.
// GUESS: both give {result: "paid" | "refused" | "unknown", why}; a refusal is an answer, not an error
schema Answer { result: text, why: text?, .. }

fn is_final(a: Answer) { return a.result == "paid" or a.result == "refused"; }

fn reason(a: Answer) {
    if a.why == null { return ""; }
    return a.why;
}

actor account {
    event paid_in(amount: numeric);
    event payout(ref: text, amount: numeric, recipient: text);
    event settled(ref: text, result: text, why: text);

    state owner(code: text, address: text, desk: text);
    pub state balance(amount: numeric);
    // status: sent, unclear (the bank is being asked), person (the desk was told), paid, refused
    pub state payment(ref: text, recipient: text, amount: numeric, status: text, why: text);

    timer enquiry(at: timestamptz, ref: text, n: int);
    timer alarm_again(at: timestamptz, desk: text, ref: text, body: text);

    // code: the account's number, unique in the bank; address: the client's; desk: the person's who is told
    on new(code, address, desk) {
        sql insert into owner values ($code, $address, $desk);
        sql insert into balance values (0);
    }

    on paid_in(amount) {
        if amount <= 0 { reject("the amount must be positive"); }
        sql update balance set amount = amount + $amount;
    }

    // A refusal is a reply and not a reject: the client gets it as an answer, not as an error.
    on payout(ref, amount, recipient) {
        let left = value(sql select amount from balance);
        if amount <= 0 {
            reply(@{accepted: false, reason: "the amount must be positive"});
        } else if exists(sql select 1 from payment where ref = $ref) {
            reply(@{accepted: false, reason: "the reference was used already"});
        } else if left < amount {
            reply(@{accepted: false, reason: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payment values ($ref, $recipient, $amount, 'sent', '');
            do transfer(ref, key_of(ref), amount, recipient);
            reply(@{accepted: true, balance: ${left - amount}});
        }
    }

    // An error of `transfer` may have come after the bank took the order,
    // so `failed` says as little about the money as `unknown` does.
    on transfer.failed(ref, key, amount, recipient, why) { doubt(ref, why); }
    on transfer.unknown(ref, key, amount, recipient) { doubt(ref, "cut off"); }

    on enquiry(at, ref, n) {
        if exists(sql select 1 from payment where ref = $ref and status = 'unclear') {
            if n > asks {
                sql update payment set status = 'person' where ref = $ref;
                do alarm(desk(), ref, "It is not known whether payout ${key_of(ref)} was paid. The money is still held.");
            } else {
                do enquire(ref, key_of(ref));
                sql insert into enquiry values (${now() + minute}, $ref, ${n + 1});
            }
        }
    }

    // May come twice, or late: only a payment that is not settled yet is changed.
    on settled(ref, result, why) {
        let n = sql update payment set status = $result, why = $why
            where ref = $ref and status not in ('paid', 'refused');
        if n == 1 and result == "refused" {
            let p = row(sql select amount, recipient from payment where ref = $ref);
            sql update balance set amount = amount + $p.amount;
            do letter(value(sql select address from owner), ref,
                "The bank refused your payout ${ref} of ${p.amount} to ${p.recipient}: ${why}. The money is back on your account.");
        }
    }

    rules {
        alarm(d, r, cat("The client could not be told that the payout was refused: ", w)) :-
            letter.failed(_, r, _, w), owner(_, _, d).
        +alarm_again(t + $pause, d, r, b) :- alarm.failed(d, r, b, _), now(t).
        alarm(d, r, b) :- alarm_again(_, d, r, b).
    }

    // `once`: the bank is not known to recognise an order that comes twice.
    do transfer(ref: text, key: text, amount: numeric, recipient: text) once within "2 minutes" {
        let a = bank.pay(@{key: $key, amount: $amount, to: $recipient}) as Answer;
        if not is_final(a) { fail("no_answer", "the bank said ${a.result}"); }
        send self.settled(ref, a.result, reason(a));
    }

    // Shorter than a minute, so that two enquiries for one payment do not overlap.
    // An enquiry that fails needs no handler: the timer asks again.
    do enquire(ref: text, key: text) retry 1 within "50 seconds" {
        let a = bank.status(@{key: $key}) as Answer;
        if is_final(a) { send self.settled(ref, a.result, reason(a)); }
    }

    do letter(address: text, ref: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $address, body: $body, key: $action.id});
    }

    do alarm(desk: text, ref: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $desk, body: "Payout ${ref}: ${body}", key: $action.id});
    }

    fn key_of(ref: text) { return value(sql select code from owner) || "/" || ref; }
    fn desk() { return value(sql select desk from owner); }

    fn doubt(ref: text, why: text) {
        let n = sql update payment set status = 'unclear', why = $why where ref = $ref and status = 'sent';
        if n == 1 { sql insert into enquiry values (${now() + minute}, $ref, 1); }
    }
}

// {accepted: true, balance} or {accepted: false, reason}
pub task pay(a: actor, ref: text, amount: numeric, recipient: text) {
    return call a.payout(ref, amount, recipient);
}

// GUESS: the column `actor` is compared with a value of type actor
fn balance_of(a: actor) { return value(sql select amount from payouts.account_balance where actor = $a); }
fn status_of(a: actor, ref: text) {
    return value(sql select status from payouts.account_payment where actor = $a and ref = $ref);
}

test "too little money: refused, and the bank hears nothing" {
    let orders = 0;
    stub bank { fn pay(m) { orders = orders + 1; return @{result: "paid"}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(10.00);
    pass(interval("1 second"));

    let r = pay(a, "r1", 25.00, "Bob");
    assert(r == @{accepted: false, reason: "not enough money"});
    pass(interval("1 minute"));
    assert(orders == 0);
    assert(balance_of(a) == 10.00);
    assert(status_of(a, "r1") == null);
}

test "the bank refuses: the money is back and the client gets a mail" {
    let letters = @[];
    stub bank { fn pay(m) { return @{result: "refused", why: "account closed"}; } }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    let r = pay(a, "r1", 25.00, "Bob");
    assert(r.accepted and r.balance == 75.00);
    pass(interval("1 second"));
    assert(status_of(a, "r1") == "refused");
    assert(balance_of(a) == 100.00);
    assert(letters == @["ann@example.org"]);
}

test "not known at first, then paid: ordered once, money gone once" {
    let orders = 0;
    let asked = 0;
    let letters = @[];
    stub bank {
        fn pay(m) { orders = orders + 1; fail("timeout", "no answer"); }
        fn status(m) {
            asked = asked + 1;
            if asked < 3 { return @{result: "unknown"}; }
            return @{result: "paid"};
        }
    }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    assert(pay(a, "r1", 25.00, "Bob").accepted);
    pass(interval("150 seconds"));
    assert(asked == 2 and status_of(a, "r1") == "unclear");
    pass(interval("1 minute"));
    assert(asked == 3 and status_of(a, "r1") == "paid");

    let again = pay(a, "r1", 25.00, "Bob");
    assert(again.reason == "the reference was used already");
    pass(interval("2 hours"));
    assert(orders == 1 and asked == 3 and len(letters) == 0);
    assert(balance_of(a) == 75.00);
}

test "never known: after an hour a person is told, the money stays held" {
    let asked = 0;
    let letters = @[];
    stub bank {
        fn pay(m) { fail("timeout", "no answer"); }
        fn status(m) { asked = asked + 1; return @{result: "unknown"}; }
    }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    pay(a, "r1", 25.00, "Bob");
    pass(interval("2 hours"));
    assert(asked == 60);
    assert(status_of(a, "r1") == "person");
    assert(letters == @["desk@example.org"]);
    assert(balance_of(a) == 75.00);
}
```

## 2. Courses

```
module courses;

// `student` has one column: the students that are asked about.
pub rules plan(requires: relation, same_as: relation, passed: relation, wishes: relation, student: relation) {
    course(c) :- requires(c, _).
    course(c) :- requires(_, c).
    course(c) :- same_as(c, _).
    course(c) :- same_as(_, c).
    course(c) :- passed(_, c).
    course(c) :- wishes(_, c).

    twin(a, b) :- same_as(a, b).
    twin(a, b) :- same_as(b, a).

    // passed, itself or by a course that counts as it
    has(s, c) :- student(s), passed(s, c).
    has(s, c) :- has(s, b), twin(b, c).

    // c needs n directly, and s does not have it
    lacks(s, c, n) :- student(s), requires(c, n), !has(s, n).

    may(s, c) :- student(s), course(c), !has(s, c), !lacks(s, c, _).

    missing(s, w, n) :- wishes(s, w), !has(s, w), lacks(s, w, n).
    missing(s, w, m) :- missing(s, w, n), lacks(s, n, m).
}

// `lacks(course, needs)`: only the needs that nothing can satisfy.
rules circles(lacks: relation, same_as: relation) {
    needs(c, n) :- lacks(c, n).
    needs(c, n) :- needs(c, m), same_as(m, n).
    needs(c, n) :- needs(c, m), same_as(n, m).
    needs(c, n) :- needs(c, m), lacks(m, n).
    circle(c) :- needs(c, c).
}

fn plan_for(passed: relation, student: relation) {
    // GUESS: what a call of rules gives can be returned, and its relations taken from it later
    return plan(table("requires"), table("same_as"), passed, table("wishes"), student);
}

fn takeable(passed: relation, student: int) {
    let may = plan_for(passed, sql { select $student as s }).may;
    return sql select c as course from $may order by c;
}

// (b) A relation (course).
pub fn may_take(student: int) {
    return takeable(table("passed"), student);
}

// (c) A wish that is passed already is not in the answer: nothing is missing for it.
pub fn blocked_wishes() {
    let gaps = plan_for(table("passed"), sql { select distinct student from wishes }).missing;
    return rows(sql select s as student, w as course, array_agg(n order by n) as missing
        from $gaps group by s, w order by s, w);
}

// `passed` of an imaginary student 0
fn only(got: [text]) {
    return sql select 0 as student, c as course from unnest($got) as g(c);
}

// (d) A relation (course).
// A circle does no harm when one of its courses has a twin that can be taken. So an imaginary
// student first passes all that can be passed; circles are looked for in what is left.
pub fn circular() {
    let got = @[];
    while true {
        let more = rows(takeable(only(got), 0));
        if len(more) == 0 { break; }
        for m in more { got.push(m.course); }
    }
    let lacks = plan_for(only(got), sql { select 0 as s }).lacks;
    let circle = circles(sql { select c, n from $lacks }, table("same_as")).circle;
    return sql select c as course from $circle order by c;
}

// (e) A relation (course). Writes nothing: the new courses are added in the query.
pub fn could_take(student: int, extra: [text]) {
    let after = sql select student, course from passed
        union select $student, c from unnest($extra) as x(c);
    return takeable(after, student);
}

test "courses" {
    sql {
        delete from requires;
        delete from same_as;
        delete from passed;
        delete from wishes;
        insert into requires values
            ('algebra2', 'algebra1'), ('analysis', 'algebra2'),
            ('chicken', 'egg'), ('egg', 'chicken'),
            ('knot1', 'knot2'), ('knot2', 'knot1');
        insert into same_as values
            ('algebra1', 'maths1'), ('basics', 'maths1'), ('knot2', 'way_out');
        insert into passed values (1, 'basics');
        insert into wishes values
            (1, 'algebra2'), (1, 'analysis'), (1, 'egg'), (1, 'maths1'), (2, 'analysis');
    }

    // basics counts as algebra1 through maths1
    assert(@[r.course for r in rows(may_take(1))] == @["algebra2", "way_out"]);

    assert(blocked_wishes() == @[
        @{student: 1, course: "analysis", missing: @["algebra2"]},
        @{student: 1, course: "egg", missing: @["chicken", "egg"]},
        @{student: 2, course: "analysis", missing: @["algebra1", "algebra2"]}
    ]);

    // knot1 and knot2 need each other, but way_out counts as knot2
    assert(@[r.course for r in rows(circular())] == @["chicken", "egg"]);

    assert(@[r.course for r in rows(could_take(1, @["algebra2"]))] == @["analysis", "way_out"]);
    assert(count(sql select 1 from passed) == 1);
}
```

## 3. Reading

1. `f1()` returns 1: `cheap` is a query that runs at `count`, after the update, when the prices are 8, 12 and 24 and only 'a' is below 10.
2. `f2()` returns `@{a: 3, b: 2, n: 2}`: `push` gives a longer array to `a` only, and `q` keeps the value 5 that `least` had where the query was written, so 'b' (6) and 'c' (12) count.
3. `f3()` returns `@{n: 11, rows: 3}`: `catch` undoes the insert, while the variable keeps its 1 and gets 10 more.
4. `f4()` returns "neither": `value` gives null for no row, `null < 5` is null, `not null` is null too, and a null condition counts as false.
5. The first returns null, because the missing field `note: text?` becomes null. The second returns nothing: `d as Line` fails with an error that names the path `colour`, because the schema does not name that field and does not end with `..`.
6. `lit` becomes empty at second 60: the first `off` takes out every row of `lit`, the one of second 30 included (the `off` of second 90 finds nothing). `tell` is ordered 2 times, because each press puts in a new row with another time, and so `+lit(_)` holds in both steps.
7. `log` has 2 rows for it: each SQL statement of an action is a transaction of its own, so the row of the failed first try stays and the second try adds another.

The module `wrong`:

1. `return sql select * from people where town = city;` `city` without `$` is a column. If `people` has no such column, this is an error (at definition if the tables are known then, otherwise at the run). If it has one, the result is wrong without an error.
   `return sql select * from people where town = $city;`
2. `pub fn invite(id: int) {` calls a service in a function. Refused at definition.
   `pub task invite(id: int) {`
3. `mail.send(@{to: who.email, ..});` A field inside a literal needs `$`. Refused at definition.
   `mail.send(@{to: $who.email, body: "Come, ${who.name}"});`
   Besides, `who` is null for an unknown id, which fails at the run; a line before it should be `if who == null { fail("no_person", "no person ${id}"); }`.
4. `pub fn lend(lib: actor, book: text) {` uses `call`, which only a task or an action may. Refused at definition.
   `pub task lend(lib: actor, book: text) {`
5. `let n = count(sql select 1 from $t, 2);` The query is not in braces, so `, 2` belongs to its FROM: a syntax error, refused at definition. Braces alone do not help, since `count` takes one argument. From the function's name I take the 2 for a factor.
   `let n = count(sql select 1 from $t) * 2;`
6. `insert into seen values ($n);` The word `sql` is missing. Refused at definition.
   `sql insert into seen values ($n);`
7. `sql insert into visits values ($n);` in `on hit`: a step has no access to the database's tables. Refused at definition, I assume. The action `save`, which nobody orders, does this.
   `do save(n, "hit");`
8. `+total(x + n) :- hit(n), total(x).` Wrong result without an error, in two ways. `total` is empty at first, so the rule never fires. With a first row, the old totals would stay beside the new ones, and each hit would add to all of them.
   `on new() { sql insert into total values (0); }`
   `+total(x + n) :- hit(n), total(x), n != 0.`
   `-total(x) :- hit(n), total(x), n != 0.`
9. `warn("many") :- total(x), x > 100.` orders an action with nothing momentary in the body. Refused at definition. The phase is needed because `total` is changed by a rule.
   `.phase after`
   `warn("many") :- +total(x), x > 100.`
10. `note(n, "failed") :- save.failed(n).` `failed` has all arguments of `save` and the reason, three in all. Refused at definition.
    `note(n, "failed") :- save.failed(n, _, _).`
11. `do warn(what: text) { .. }` says neither `retry n` nor `once`. Refused at definition.
    `do warn(what: text) retry 3 { mail.send(@{to: "me", body: $what, key: $action.id}); }`
12. `do note(..) retry 3 { sql insert into seen values ($n); }` An action cannot touch the state. Refused at definition.
    `do note(n: int, what: text) retry 3 { send self.noted(n); }`
    with `event noted(n: int);` and `on noted(n) { sql insert into seen values ($n); }`

The line `do save(..) once { .. }` is valid, but nothing handles `save.unknown`, so a visit whose fate is unknown is lost silently.

## Notes

### 1. Silent, ambiguous, contradictory

- **`within` that runs out.** Is it `failed` or, for a `once`, `unknown`? I treat both alike in `transfer`.
- **`failed` of a `once`.** "Failed for good" reads as "did not happen", but an error of `bank.pay` can be a timeout after the bank has paid. A refund in `on transfer.failed` would be the obvious bug. The description should warn of it.
- **`retry n`.** `n` repeats or `n` tries in all? Question 7 has the same answer either way.
- **`+s` in a body for a change made by a rule.** "Seen after the next `.phase`, or in the next step": does `+total(x)` still hold in the next step if there is no later phase? I added `.phase after` in the corrected module.
- **`-total(x)` and `+total(x)` of the same row in one step.** Which wins? I avoided it with `n != 0`.
- **When SQL names are checked.** "Refused at definition or fails when it runs" cannot be decided from the text for an unknown column or a table read in a step.
- **`send` in a test.** It "goes when the sender's transaction commits", and a test never commits. I put `pass(interval("1 second"))` after each `send`. Whether `call` overtakes an undelivered `send` is not said.
- **Service answers.** Nothing says whether a refusal is a document or an error. I assumed `{result, why}`.
- **Result of `rules`.** Can `plan(..)` be returned and `.may` taken later, and are unused relations computed? I assumed the first. I moved `circles` into its own `rules` because of the second.
- **Types from SQL.** `array_agg` should become an array in `rows(..)`. An empty `@[]` passed as `[text]` should work in `unnest`. I relied on both.
- **Task 2.** I took a course as passed if a twin is passed, and left out wishes that are passed already.

### 2. Could not write, or awkward

- **Private events.** `settled` is only for the actor's own actions, but anyone who holds the actor can `send a.settled("r1", "refused", "")` and get money back. I wanted `private event settled(..)`.
- **Keys on states.** I wanted `state payment(ref: text key, ..)`. Uniqueness is now an `exists` in the handler.
- **One-row states.** `balance` and `owner` are tables of one row, read by `value(sql select amount from balance)`. A plain field would be shorter.
- **A default for null.** `reason(a)` exists only because there is no `a.why? else ""`.
- **Outcome handlers repeat all arguments.** `on transfer.failed(ref, key, amount, recipient, why)` uses two of five. `_` is shown in rules only.
- **"For all" in recursion.** "Can be taken if all its needs can be" is not expressible in the rules directly, hence the `while` loop in `circular`.
- **Test set-up.** Three lines repeat in four tests. I did not know whether a `fn` may call `account.new` and `pass`.

### 3. Habits corrected

- `return;` early in `on payout`, as in a function. The text shows no `return` in handlers, so I nested `else if`.
- `reject("not enough money")` first. It is an error at the `call`, and the client was to get an answer, so it became `reply(@{accepted: false, ..})`.
- `action.id` as the bank's key. A later enquiry is another action with another id, so the key is made of the account's code and the reference.
- `state` as a column's and a field's name. It is a word of the language, so I wrote `status` and `result`.
- `same(a, a) :- course(a).` as the first rule. The first head names the columns, which would be `a, a`. The relation then proved unnecessary.
