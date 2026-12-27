Two programs to write in Reeve and one to read.

## 1. Rooms
An actor that keeps the bookings of the meeting rooms of one building; the rooms and their number of seats are given when it is made. Who wants a room says from when to when and for how many people, and gets the answer at once: which room it is (the smallest that fits and is free), or that there is none, with the earliest later start on the same day at which one would be free for as long. A booking has to be confirmed within 15 minutes, or it is released and the person gets a mail. If a room is released, those who were refused for a time that it now covers get a mail, once. The database's table `staff(id int, email text)` has the addresses. From outside one sees by SQL what is booked.
Outside the actor: what a client calls to book, which returns the answer, and refuses unknown persons. Write tests for: two requests for the last room; a booking not confirmed in time; confirmed in time.

## 2. Archive
What a client calls with a document: the name of a table and the name of its archive (the time column is always `at` and the key always `id bigint`); a number of days; optionally a size of a batch (1,000 if it is not said); there may be other fields in the document, which are to be ignored. Rows older than so many days are moved from the table into the archive, which is made with the same columns if it is not there. Each batch is committed by itself, so that a crash or an error in the middle loses nothing and repeats nothing. If a batch fails, it is tried once more in halves, and so on down to a single row; a single row that cannot be moved is noted in a table `archive_errors(source text, id bigint, why text, at timestamptz)` and stepped over. It returns how many were moved and the array of ids that were not. One test.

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
