# Reeve trial, Haiku 5.5

## 1. Rooms

```
module rooms;
use service mail;
const hold = interval("15 minutes");

actor building {
    event request(person: int, starts: timestamptz, ends: timestamptz, people: int);
    event confirm(id: int);
    pub state room(name: text, seats: int);
    pub state booking(id: int, room: text, person: int, starts: timestamptz, ends: timestamptz, status: text);
    state refused(id: int, person: int, starts: timestamptz, ends: timestamptz, people: int);
    timer lapse(at: timestamptz, id: int);

    // GUESS: the arguments of building.new(..) arrive as one list, untyped.
    on new(rooms) {
        for r in rooms { sql insert into room values ($r.name, $r.seats); }
    }

    on request(person, starts, ends, people) {
        let found = value(sql select r.name from room r
            where r.seats >= $people
              and not exists (select 1 from booking b
                              where b.room = r.name and b.status <> 'released'
                                and b.starts < $ends and b.ends > $starts)
            order by r.seats limit 1);
        if found != null {
            let id = value(sql select coalesce(max(id), 0) + 1 from booking);
            sql insert into booking values ($id, $found, $person, $starts, $ends, 'held');
            sql insert into lapse values (now() + $hold, $id);
            reply(@{booked: true, id: $id, room: $found});
        } else {
            let id = value(sql select coalesce(max(id), 0) + 1 from refused);
            sql insert into refused values ($id, $person, $starts, $ends, $people);
            reply(@{booked: false, later: ${later_start(starts, ends, people)}});
        }
    }

    on confirm(id) {
        if not exists(sql select 1 from booking where id = $id and status = 'held') {
            reject("no held booking with that id");
        }
        sql update booking set status = 'confirmed' where id = $id;
    }

    // GUESS: a timer's handler gets its arguments other than at.
    on lapse(id) {
        if exists(sql select 1 from booking where id = $id and status = 'held') {
            release(id);
        }
    }

    // GUESS: do may be written in a fn that a handler calls.
    fn release(id: int) {
        let b = row(sql select room, starts, ends, person from booking where id = $id);
        sql update booking set status = 'released' where id = $id;
        do tell(b.person, "your booking was not confirmed in time");
        for q in rows(sql select id, person, people from refused
                      where starts >= $b.starts and ends <= $b.ends
                        and people <= (select seats from room where name = $b.room)
                        and not exists (select 1 from booking x
                                        where x.room = $b.room and x.status <> 'released'
                                          and x.starts < ends and x.ends > starts)) {
            sql delete from refused where id = $q.id;
            do tell(q.person, "a room is free at the time you asked for");
        }
    }

    do tell(person: int, body: text) retry 3 {
        let email = value(sql select email from staff where id = $person);
        mail.send(@{to: $email, body: $body});
    }

    // GUESS: the day is compared in the database's time zone.
    fn later_start(starts: timestamptz, ends: timestamptz, people: int) {
        return value(sql select min(c.t) from (
                select b.ends as t from booking b
                where b.status <> 'released' and b.ends > $starts
            ) c, room r
            where cast(c.t as date) = cast($starts as date)
              and r.seats >= $people
              and not exists (select 1 from booking x
                              where x.room = r.name and x.status <> 'released'
                                and x.starts < c.t + ($ends - $starts) and x.ends > c.t));
    }
}

pub task book(b: actor, person: int, starts: timestamptz, ends: timestamptz, people: int) {
    if not exists(sql select 1 from staff where id = $person) {
        fail("unknown_person", "no person ${person}", @{person: $person});
    }
    return call b.request(person, starts, ends, people);
}

test "two requests for the last room" {
    sql insert into staff values (1, 'ann@example.org'), (2, 'bob@example.org');
    let b = building.new(@[@{name: "R1", seats: 4}]);
    let s = now();
    let first = book(b, 1, s, s + interval("1 hour"), 3);
    let second = book(b, 2, s, s + interval("1 hour"), 3);
    assert(first.booked == true);
    assert(second.booked == false);
    assert(second.later != null);
}

test "a booking not confirmed in time is released and the person is mailed" {
    sql insert into staff values (1, 'ann@example.org');
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let b = building.new(@[@{name: "R1", seats: 4}]);
    let r = book(b, 1, now(), now() + interval("1 hour"), 3);
    pass(interval("16 minutes"));
    // GUESS: rooms.building_booking is the table; the actor column is not filtered here.
    assert(value(sql select status from rooms.building_booking where id = $r.id) == "released");
    assert(sent == @["ann@example.org"]);
}

test "a booking confirmed in time is kept" {
    sql insert into staff values (1, 'ann@example.org');
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let b = building.new(@[@{name: "R1", seats: 4}]);
    let r = book(b, 1, now(), now() + interval("1 hour"), 3);
    send b.confirm(r.id);
    pass(interval("16 minutes"));
    assert(value(sql select status from rooms.building_booking where id = $r.id) == "confirmed");
    assert(len(sent) == 0);
}
```

## 2. Archive

```
module archive;

// GUESS: a trailing .. in a schema lets other fields through.
schema Req { table: text, archive: text, days: int, batch: int?, .. }

// Moves one batch in one transaction. Returns how many rows moved.
fn move_batch(src: relation, arc: relation, ids: [int]) {
    let n = 0;
    transaction {
        n = sql with moved as (delete from $src where id = any($ids) returning *)
                insert into $arc select * from moved;
    }
    return n;
}

// A failed batch is tried in halves; a single row that fails is noted and stepped over.
fn move_or_split(src: relation, arc: relation, name: text, ids: [int]) {
    if len(ids) == 0 { return @{moved: 0, failed: @[]}; }
    // GUESS: return inside try leaves the try at once.
    try {
        let n = move_batch(src, arc, ids);
        return @{moved: $n, failed: @[]};
    } catch e {
        if len(ids) == 1 {
            let id = ids[0];
            sql insert into archive_errors (source, id, why, at) values ($name, $id, $e.message, now());
            return @{moved: 0, failed: @[$id]};
        }
        let half = len(ids) / 2;
        let left = @[];
        let right = @[];
        // GUESS: 0..n excludes n.
        for i in 0..len(ids) {
            if i < half { left.push(ids[i]); } else { right.push(ids[i]); }
        }
        let a = move_or_split(src, arc, name, left);
        let b = move_or_split(src, arc, name, right);
        let failed = @[];
        for f in a.failed { failed.push(f); }
        for f in b.failed { failed.push(f); }
        return @{moved: ${a.moved + b.moved}, failed: $failed};
    }
}

// The next ids after last that are old. Keyset paging skips the rows that failed.
fn next_ids(src: relation, days: int, last: int, size: int) {
    let ids = @[];
    for r in rows(sql select id from $src
                  where at < now() - $days * interval '1 day' and id > $last
                  order by id limit $size) {
        ids.push(r.id);
    }
    return ids;
}

pub task archive(req: any) {
    let d = req as Req;
    let size = 1000;
    if d.batch != null { size = d.batch; }
    let src = table(d.table);
    let arc = table(d.archive);
    sql create table if not exists $arc as select * from $src with no data;
    let moved = 0;
    let failed = @[];
    let last = value(sql select coalesce(min(id), 0) - 1 from $src);
    let ids = next_ids(src, d.days, last, size);
    while len(ids) > 0 {
        let res = move_or_split(src, arc, d.table, ids);
        moved = moved + res.moved;
        for f in res.failed { failed.push(f); }
        last = ids[len(ids) - 1];
        ids = next_ids(src, d.days, last, size);
    }
    return @{moved: $moved, failed: $failed};
}

test "old rows move, a row that cannot move is noted and stepped over" {
    sql create table events (id bigint primary key, at timestamptz);
    sql create table events_old (id bigint primary key, at timestamptz check (id <> 2));
    sql create table archive_errors (source text, id bigint, why text, at timestamptz);
    sql insert into events values (1, now() - interval '10 days'), (2, now() - interval '10 days'),
                                  (3, now() - interval '10 days'), (4, now());
    let r = archive(@{table: "events", archive: "events_old", days: 5, batch: 2, extra: "ignored"});
    assert(r.moved == 2);
    assert(r.failed == @[2]);
    assert(value(sql select count(*) from events) == 2);
    assert(value(sql select count(*) from archive_errors where id = 2) == 1);
}
```

## 3. Reading

1. `f1()` returns 1. The query `cheap` is read when `count` uses it, after the update has doubled the prices, and only `a` (8) is under 10.
2. `f2()` returns `@{a: 3, b: 2, n: 2}`. `b` keeps the two elements because `a.push(3)` gives `a` a new document. `n` uses `least` as it was when the query was written (5), so `b` (6) and `c` (12) match.
3. `f3()` returns `@{n: 11, rows: 3}`. The insert is undone by the try, `n` keeps its value 1, and the catch adds 10.
4. `f4()` returns "neither". `x` is null, a null condition counts as false, and `not` of null is null, which is also false.
5. `f5(@{sku: "a", qty: 1})` returns null, because the missing optional `note` becomes null. `f5(@{sku: "a", qty: 1, colour: "red"})` raises an error, because `Line` does not name `colour` and has no `..`, so nothing is returned.
6. `lit` becomes empty at second 60, when the first timer removes both rows (lit(0) and lit(30)). `tell` is ordered 2 times, once in the step of each press, where `+lit(_)` holds.
7. `log` has 2 rows for that action. Each SQL statement of an action is a transaction of its own, so the first insert stays committed and the retry adds a second.

The module `wrong` has these faults.

- `return sql select * from people where town = city;`: `city` is a column name without `$`. Corrected: `where town = $city`. It fails at run time, or returns unrelated rows if `people` has a column `city`.
- `pub fn invite(id: int)`: services run only in actions and tasks. Corrected: `pub task invite(id: int)`, and inside it `if who == null { fail("no_person", "no person ${id}"); }` before the call.
- `mail.send(@{to: who.email, ...})`: inside a literal a variable is `$who.email`. Corrected: `to: $who.email`.
- `pub fn lend(lib: actor, book: text)`: `call` is allowed only in a task or an action. Corrected: `pub task lend(lib: actor, book: text)`.
- `let n = count(sql select 1 from $t, 2);`: the `, 2` is not SQL. Corrected: `let n = count(sql select 1 from $t);`.
- `insert into seen values ($n);` in `on hit`: every SQL begins with `sql`. Corrected: `sql insert into seen values ($n);`.
- `sql insert into visits values ($n);` in `on hit`: a step has no access to the database's tables. Remove it; the action `save` already writes `visits`.
- `+total(x + n) :- hit(n), total(x).`: the old total row stays, so the rows add up wrongly. Add `-total(x) :- hit(n), total(x).`
- `warn("many") :- total(x), x > 100.`: an action rule needs a momentary element in its body. Corrected: `warn("many") :- +total(x), x > 100.`
- `do warn(what: text) { ... }`: the action has neither `retry n` nor `once`. Corrected: `do warn(what: text) once { ... }`.
- `note(n, "failed") :- save.failed(n).`: `save.failed` carries the action's arguments and `why`, so its arity is 3. Corrected: `note(n, "failed") :- save.failed(n, _, _).`
- `do note(...) retry 3 { sql insert into seen values ($n); }`: an action cannot touch the state. Corrected: add `event noted(n: int);`, send `self.noted(n)` from the action, and add `on noted(n) { sql insert into seen values ($n); }`.
- `do save(n: int, why: text) once { ... }`: no rule orders `save`, so it never runs. Add an ordering rule or remove it.

## Notes

(1) Silent, ambiguous or contradictory places, with what I assumed.
- Actor constructor arguments: I assumed `on new(rooms)` gets the list passed to `building.new(..)`, untyped.
- Timer handlers: I assumed `on lapse(id)` gets the timer's fields other than `at`.
- Whether `do` may appear in a `fn` that a handler calls. I used it in `release`.
- Reading state from outside: `module.actor_s` has a first column `actor`. I could not tell what value it holds or how to filter one instance.
- `for i in 0..n` is printed with a missing `n`. I assumed the end is excluded.
- `schema` ending in `..` is described in words only. I used `, ..`.
- `return` inside `try`, and `transaction` inside `try`. I assumed both work as written.
- Retry: I assumed a retry runs the action body again and that the statements of the failed try stay committed. Reading 7 depends on it.
- The description says steps have no access to tables, and that handlers read and write states "by SQL". I read these together, and only states are reachable from a handler.
- `from` and `to` are SQL keywords. The description does not warn that they cannot be column names, so I used `starts` and `ends`.
- The field `table` in `Req` has the same name as the function `table(..)`. I did not know whether that clashes.

(2) What I wanted to write and could not.
- A numbered id. No sequence or auto-increment is described, so I used `max(id) + 1`, which is wrong with two writers.
- A timestamp literal. Only `now()` and `interval("..")` are shown, so the times in the tests come from `now()`.
- An array of ints from a column. I had to loop with `rows(..)` and `push`.
- Slicing or joining arrays. I wrote a loop for each.
- Cancelling a timer that has not fired. On confirmation I left the timer in place and let its handler check the status.
- The earliest later start. The SQL is long, and the search would be shorter if rules could read tables.

(3) Where I first wrote something else out of habit, and corrected it.
- I wrote `$ids[0]` inside `values (...)`. The description gives `$x` and `$x.field` only, so I bound `let id = ids[0];` first.
- I wrote `ids[0..half]` for halves. There is no slice, so I built the halves in a loop.
- I wrote `moved: a.moved + b.moved` inside a literal. An expression in a literal needs `${..}`.
- I wrote `from` and `to` as column names, out of habit from SQL. I renamed them.
