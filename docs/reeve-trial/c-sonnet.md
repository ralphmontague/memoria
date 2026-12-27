## 1. Rooms

```
module rooms;
use service mail;

const hold = interval("15 minutes");

schema Room { name: text, seats: int }

actor desk {
    event want(who: int, starts: timestamptz, ends: timestamptz, people: int);
    event confirm(id: int, who: int);

    state room(name: text, seats: int);
    state counter(n: int);
    pub state booking(id: int, room: text, who: int, people: int,
                      starts: timestamptz, ends: timestamptz, confirmed: bool);
    state waiting(id: int, who: int, people: int, starts: timestamptz, ends: timestamptz);
    timer lapse(at: timestamptz, id: int);

    // GUESS: `new` may declare a typed array parameter
    on new(list: [Room]) {
        sql insert into room select name, seats from $list;
        sql insert into counter values (0);
    }

    on want(who, starts, ends, people) {
        if ends <= starts or people < 1 { reject("bad time or number of people"); }
        let id = value(sql update counter set n = n + 1 returning n);
        let fit = row(sql select r.name from room r
            where r.seats >= $people
              and not exists (select 1 from booking b
                  where b.room = r.name and b.starts < $ends and b.ends > $starts)
            order by r.seats, r.name limit 1);
        if fit != null {
            sql insert into booking values ($id, $fit.name, $who, $people, $starts, $ends, false);
            sql insert into lapse values (${now() + hold}, $id);
            reply(@{id: $id, room: $fit.name, earliest: null});
        } else {
            let length = ends - starts;
            let later = value(sql select min(b.ends) from booking b, room r
                where r.name = b.room and r.seats >= $people and b.ends > $starts
                  and date_trunc('day', b.ends) = date_trunc('day', $starts)
                  and not exists (select 1 from booking o
                      where o.room = b.room and o.starts < b.ends + $length and o.ends > b.ends));
            sql insert into waiting values ($id, $who, $people, $starts, $ends);
            reply(@{id: null, room: null, earliest: $later});
        }
    }

    on confirm(id, who) {
        let n = sql update booking set confirmed = true where id = $id and who = $who;
        if n == 0 { reject("there is no such booking"); }
        reply(@{ok: true});
    }

    // GUESS: a timer's handler gets all its columns, `at` included
    on lapse(at, id) {
        let b = row(sql select * from booking where id = $id and not confirmed);
        // GUESS: `return` leaves a handler
        if b == null { return; }
        sql delete from booking where id = $id;
        do released(b.who, b.room, b.starts);
        let t = now();
        for w in rows(sql select w.id, w.who, w.starts from waiting w
                where w.starts > $t and w.starts < $b.ends and w.ends > $b.starts
                  and w.people <= (select seats from room where name = $b.room)
                  and not exists (select 1 from booking o
                      where o.room = $b.room and o.starts < w.ends and o.ends > w.starts)) {
            do freed(w.who, b.room, w.starts);
            sql delete from waiting where id = $w.id;
        }
    }

    do released(who: int, place: text, starts: timestamptz) retry 3 {
        let email = value(sql select email from staff where id = $who);
        mail.send(@{to: $email, key: $action.id,
                    body: ${"Your booking of ${place} at ${starts} was not confirmed and is released."}});
    }

    do freed(who: int, place: text, starts: timestamptz) retry 3 {
        let email = value(sql select email from staff where id = $who);
        mail.send(@{to: $email, key: $action.id,
                    body: ${"Room ${place} is now free at ${starts}."}});
    }
}

fn known(who: int) {
    if not exists(sql select 1 from staff where id = $who) {
        fail("unknown_person", "nobody has id ${who}", @{who: $who});
    }
}

pub task book(d: actor, who: int, starts: timestamptz, ends: timestamptz, people: int) {
    known(who);
    return call d.want(who, starts, ends, people);
}

pub task confirm_booking(d: actor, id: int, who: int) {
    known(who);
    return call d.confirm(id, who);
}

fn office() {
    sql insert into staff values (1, 'ann@example.org'), (2, 'bob@example.org');
    return desk.new(@[@{name: "A", seats: 4}]);
}

test "two requests for the last room" {
    let d = office();
    let ten = "2030-01-07 10:00+00" as timestamptz;
    let eleven = "2030-01-07 11:00+00" as timestamptz;
    let a = book(d, 1, ten, eleven, 3);
    let b = book(d, 2, ten, eleven, 3);
    assert(a.room == "A");
    assert(b.room == null and b.earliest == eleven);
}

test "a booking not confirmed in time is released" {
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let d = office();
    let ten = "2030-01-07 10:00+00" as timestamptz;
    let eleven = "2030-01-07 11:00+00" as timestamptz;
    book(d, 1, ten, eleven, 3);
    book(d, 2, ten, eleven, 3);
    pass(interval("16 minutes"));
    assert(len(sent) == 2 and sent[0] != sent[1]);
    assert(count(sql select 1 from rooms.desk_booking where actor = $d) == 0);
    pass(interval("1 day"));
    assert(len(sent) == 2);
}

test "a booking confirmed in time stays" {
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let d = office();
    let ten = "2030-01-07 10:00+00" as timestamptz;
    let eleven = "2030-01-07 11:00+00" as timestamptz;
    let a = book(d, 1, ten, eleven, 3);
    pass(interval("10 minutes"));
    confirm_booking(d, a.id, 1);
    pass(interval("1 day"));
    assert(sent == @[]);
    assert(count(sql select 1 from rooms.desk_booking where actor = $d and confirmed) == 1);
}
```

## 2. Archive

```
module archive;

schema Job { table: text, archive: text, days: int, batch: int?, .. }

// ids are sorted and distinct
task shift(src, dst, source: text, ids: [int]) {
    try {
        // GUESS: a writing WITH statement is allowed and its value is the rows inserted
        let n = sql with gone as (delete from $src where id = any($ids) returning *)
            insert into $dst select * from gone;
        return @{moved: $n, failed: @[]};
    } catch e {
        if len(ids) == 1 {
            sql insert into archive_errors values ($source, ${ids[0]}, $e.message, now());
            return @{moved: 0, failed: $ids};
        }
    }
    let middle = ids[len(ids) / 2];
    let low = shift(src, dst, source, @[x for x in ids if x < middle]);
    let high = shift(src, dst, source, @[x for x in ids if x >= middle]);
    return @{moved: ${low.moved + high.moved}, failed: @[..$low.failed, ..$high.failed]};
}

pub task archive_old(msg: any) {
    let j = msg as Job;
    let size = j.batch;
    if size == null { size = 1000; }
    if size < 1 or j.days < 0 { fail("bad_job", "batch or days out of range", msg); }

    let src = table(j.table);
    let dst = table(j.archive);
    sql {
        create table if not exists $dst (like $src including all);
        create table if not exists archive_errors (source text, id bigint, why text, at timestamptz);
    }

    let cutoff = now() - j.days * interval("1 day");
    let after = null;
    let moved = 0;
    let failed = @[];
    while true {
        let ids = @[r.id for r in rows(sql select id from $src
            where at < $cutoff and ($after is null or id > $after)
            order by id limit $size)];
        if len(ids) == 0 { break; }
        let done = shift(src, dst, j.table, ids);
        moved = moved + done.moved;
        for id in done.failed { failed.push(id); }
        after = ids[len(ids) - 1];
    }
    return @{moved: $moved, failed: $failed};
}

test "old rows move and a bad row is noted" {
    sql {
        create table events (id bigint primary key, at timestamptz, what text);
        create table events_old (id bigint primary key, at timestamptz,
                                 what text check (what <> 'bad'));
        insert into events values
            (1, now() - interval '40 days', 'a'),
            (2, now() - interval '40 days', 'bad'),
            (3, now() - interval '40 days', 'c'),
            (4, now(), 'd');
    }
    let r = archive_old(@{table: "events", archive: "events_old", days: 30, extra: true});
    assert(r.moved == 2 and r.failed == @[2]);
    assert(count(sql select 1 from events) == 2);
    assert(count(sql select 1 from events_old) == 2);
    assert(value(sql select id from archive_errors where source = 'events') == 2);
}
```

## 3. Reading

1. `f1()` returns 1, because `cheap` is read only at `count`, after the update, when only `a` (8) is under 10.
2. `f2()` returns `{a: 3, b: 2, n: 2}`, because `push` changes only the variable `a`, and `q` keeps `least = 5`, so it finds `b` and `c`.
3. `f3()` returns `{n: 11, rows: 3}`, because `try` undoes the insert but variables keep their values.
4. `f4()` returns `"neither"`, because `x` is null, both `x < 5` and `not (x < 5)` are null, and null counts as false.
5. The first call returns null, because a missing `text?` field becomes null. The second fails, because `Line` does not name `colour` and has no `..`.
6. `lit` becomes empty at second 60, because the first timer removes every row of `lit`, including the one from second 30. `tell` is ordered twice, because each press adds a new row (a different `since`), so `+lit` holds in two steps.
7. `log` has 2 rows, because each SQL statement in an action commits by itself and the retry runs the insert again.

Module `wrong`, with the corrected lines:

1. `return sql select * from people where town = city;` reads `city` as a column.
   `return sql select * from people where town = $city;`
2. `pub fn invite(id: int) {` calls a service from a function.
   `pub task invite(id: int) {`
3. `mail.send(@{to: who.email, ...});` uses a field inside a literal without `$`.
   `mail.send(@{to: $who.email, body: "Come, ${who.name}"});`
   (An unknown `id` also makes `who` null and this line fail; a check `if who == null { fail(..); }` would say so properly.)
4. `pub fn lend(lib: actor, book: text) {` uses `call` in a function.
   `pub task lend(lib: actor, book: text) {`
5. `let n = count(sql select 1 from $t, 2);` puts `2` into the SQL (or passes `count` a second argument with an unbraced query).
   `let n = count(sql select 1 from $t) * 2;`
6. `insert into seen values ($n);` lacks `sql`.
   `sql insert into seen values ($n);`
7. `sql insert into visits values ($n);` touches a database table in a step.
   `do save(n, "hit");` (the action `save` does the insert)
8. `+total(x + n) :- hit(n), total(x).` never removes the old total, and there is no first row.
   Keep it, add `-total(x) :- hit(_), total(x).`, and add `on new() { sql insert into total values (0); }`.
9. `warn("many") :- total(x), x > 100.` orders an action with nothing momentary.
   `warn("many") :- +total(x), x > 100.`
10. `note(n, "failed") :- save.failed(n).` has too few arguments.
    `note(n, "failed") :- save.failed(n, _, _).`
11. `do warn(what: text) {` says neither `retry` nor `once`.
    `do warn(what: text) once {`
12. `do note(n: int, what: text) retry 3 { sql insert into seen values ($n); }` touches the state from an action.
    `do note(n: int, what: text) retry 3 { send self.noted(n); }` with `event noted(n: int);` and `on noted(n) { sql insert into seen values ($n); }`.

## Notes

(1) Silent or ambiguous:
- The column syntax of `state` is shown only by example (`name: type`).
- `pub` is listed for `fn`, `task`, `rules`, not `actor`. I left the actor private and assumed `rooms.desk_booking` is still readable through its `pub state`.
- Whether `new` is delivered before the first `call` in a test. I assumed queue order.
- What a `fn` called from a task does about transactions: "the transaction of its caller", which is none. I assumed each statement commits alone.
- Whether `try` in a task opens a transaction. My `try` holds one statement, so it does not matter.
- Whether a test lets a task's commits happen and still rolls them back.
- `retry 2`: two tries or two retries.
- Whether `$t` works in `like $t` and in a `with` statement.
- Timestamps inside documents: I assumed they stay timestamps and compare with `==`.
- Text to `timestamptz` with `as`: assumed to be a cast, although `as` also checks schemas.
- Whether `actor = $d` works against the view's `actor` column.
- `catch` takes every error, so a lost connection or a cancel would split a batch and note good rows as bad. No list of error kinds is given.

(2) Wanted or awkward:
- A step cannot read `staff`, so the person check sits in a task, and anyone who can `send` to the actor bypasses it.
- `error_of` takes a `fn`, and a `fn` may not start a task, so I could not test the refusal of an unknown person that way.
- No array slice or `pop`; I split the batch by comparing with the middle id.
- `push` on a parameter does not reach the caller, so `shift` returns a document.
- No way to make ids is described, hence the `counter` state.
- A crash between a failed row and its note, or a second run, notes the row again.

(3) Habits corrected:
- I first thought of refusing "no room" with `reject`, which would have undone the step and lost the waiting row. It is a `reply`.
- I reached for a Python-like slice `ids[..half]`, and replaced it with a comprehension with `if`.
- I wanted to pass `failed` into `shift` and push to it, as with references. It returns the ids.
- `from` and `to` as column names became `starts` and `ends`.
