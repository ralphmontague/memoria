Two programs to write in Reeve and one to read.

## 1. Payouts
An actor for one account. A client asks to pay an amount to a recipient under a reference of its own, and gets the answer at once: accepted, with the balance that is left, or refused, with the reason (not enough money, the reference was used already). Money is paid in by another message. An accepted payout goes to a service `bank`; it must not be paid twice, whatever crashes. The bank can also be asked for the state of a payment by its key: paid, not known, refused. If the bank refuses, the money is back on the account and the client's address gets a mail. If it is not known what became of a payment, the bank is asked every minute for up to an hour, and after that a person is told. No payment may keep an action busy for longer than 2 minutes. From outside one sees by SQL the balance and the payments with their state.
Outside the actor: what a client calls to pay, which returns the answer. Write tests for: too little money; a payment that the bank refuses; one whose fate is not known at first and is paid as it turns out.

## 2. Courses
Tables `requires(course text, needs text)`, `same_as(a text, b text)` (two courses count as each other, in both directions and through others), `passed(student int, course text)`, `wishes(student int, course text)`.
Write: (a) the rules; (b) a function that gives a student's courses that may be taken now: not passed yet, and all that they need is passed (or a course that counts as it is); (c) a function that says for each wish of all students that is not possible now which needed courses are missing, directly or at any depth, as an array of documents {student, course, missing: [..]}; (d) a function that finds the courses which can never be taken since they need themselves in a circle; (e) a function that gets an array of courses and says what the student could take after passing them, without changing anything. One test.

## 3. Reading

Table `goods(sku text primary key, price numeric)` has three rows: ('a', 4), ('b', 6), ('c', 12). Table `log(what text)` is empty. Each question starts from this state.

```
module quiz;
use service mail;
const minute = interval("1 minute");
schema Line { sku: text, qty: int, note: text? }

fn f1() {
    let cheap = sql select sku from goods where price < 10;
    sql update goods set price = price * 2;
    return count(cheap);
}

fn f2() {
    let a = @[1, 2];
    let b = a;
    a.push(3);
    let least = 5;
    let q = sql select sku from goods where price > $least;
    least = 100;
    return @{a: ${len(a)}, b: ${len(b)}, n: ${count(q)}};
}

fn f3() {
    let n = 0;
    try {
        sql insert into goods values ('d', 1);
        n = n + 1;
        fail("stop", "enough");
    } catch e {
        n = n + 10;
    }
    return @{n: $n, rows: ${count(sql select 1 from goods)}};
}

fn f4() {
    let x = value(sql select price from goods where sku = 'zz');
    if x < 5 { return "less"; }
    if not (x < 5) { return "not less"; }
    return "neither";
}

fn f5(d: any) {
    let l = d as Line;
    return l.note;
}

actor lamp {
    event press();
    state lit(since: timestamptz);
    timer off(at: timestamptz);

    on press() { sql insert into lit values (now()); }

    rules {
        +off(t + $minute) :- press(), now(t).
        -lit(s) :- off(_), lit(s).
        tell("lit") :- +lit(_).
    }

    do tell(what: text) retry 2 {
        sql insert into log values ($what);
        mail.send(@{to: "me", body: $what});
    }
}
```

Answer in your file, each with one sentence of reason:

1. What does `f1()` return? 2. What does `f2()` return? 3. What does `f3()` return? 4. What does `f4()` return?
5. What do `f5(@{sku: "a", qty: 1})` and `f5(@{sku: "a", qty: 1, colour: "red"})` return?
6. The lamp is pressed at second 0 and at second 30, then never again. When does `lit` become empty? How many times is `tell` ordered?
7. The service `mail` fails at the first try of `tell` and works at the second. How many rows has `log` then for this action?

And this module is wrong in several places. Name every line that is wrong, whether it is refused at definition or fails when it runs or gives a wrong result without an error, and give the corrected line.

```
module wrong;
use service mail;

pub fn in_city(city: text) {
    return sql select * from people where town = city;
}

pub fn invite(id: int) {
    let who = row(sql select name, email from people where id = $id);
    mail.send(@{to: who.email, body: "Come, ${who.name}"});
}

pub fn lend(lib: actor, book: text) {
    let r = call lib.wanted(book);
    return r.ok;
}

pub fn double(t: relation) {
    let n = count(sql select 1 from $t, 2);
    return n;
}

actor counter {
    event hit(n: int);
    event done(n: int);
    state seen(n: int);
    state total(n: int);

    on hit(n) {
        insert into seen values ($n);
        sql insert into visits values ($n);
    }

    rules {
        +total(x + n) :- hit(n), total(x).
        warn("many") :- total(x), x > 100.
        note(n, "failed") :- save.failed(n).
    }

    do save(n: int, why: text) once { sql insert into visits values ($n); send self.done(n); }
    do warn(what: text) { mail.send(@{to: "me", body: $what}); }
    do note(n: int, what: text) retry 3 { sql insert into seen values ($n); }
}
```
