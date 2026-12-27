## 1. Rooms

```
module meetings;
use service mail;

const hold = interval("15 minutes");
// The building's time zone: it says where "the same day" ends.
const zone = "UTC";

schema Room { name: text, seats: int }

actor building {
    event wanted(person: int, starts: timestamptz, ends: timestamptz, people: int);
    event confirm(id: int, person: int);

    pub state booked(id: int, room: text, person: int, starts: timestamptz, ends: timestamptz,
                     people: int, confirmed: bool);
    pub state undelivered(person: int, body: text, why: text);
    state room(name: text, seats: int);
    state refused(person: int, starts: timestamptz, ends: timestamptz, people: int);
    state counter(last: int);
    timer expiry(at: timestamptz, id: int);

    on new(rooms) {
        sql insert into room select name, seats from $rooms;
        sql insert into counter values (0);
    }

    on wanted(person, starts, ends, people) {
        if people < 1 { reject("a booking is for one person at least"); }
        if starts >= ends { reject("a booking must end after it starts"); }
        if starts < now() { reject("this time has already begun"); }

        let free = free_rooms(starts, ends, people);
        let chosen = value(sql select name from $free order by seats, name limit 1);

        if chosen == null {
            sql delete from refused where starts <= now();
            // The same request made twice gives one mail.
            sql insert into refused select $person, $starts, $ends, $people
                where not exists (select 1 from refused r
                                  where r.person = $person and r.starts = $starts
                                    and r.ends = $ends and r.people = $people);
            // GUESS: `null` is a literal inside a document too.
            reply(@{room: null, next: ${next_start(starts, ends, people)}});
        } else {
            let id = value(sql update counter set last = last + 1 returning last);
            let until = now() + hold;
            sql insert into booked values ($id, $chosen, $person, $starts, $ends, $people, false);
            sql insert into expiry values ($until, $id);
            reply(@{room: $chosen, id: $id, confirm_by: $until});
        }
    }

    on confirm(id, person) {
        let n = sql update booked set confirmed = true where id = $id and person = $person;
        if n == 0 { reject("you have no booking ${id}, or it was released"); }
        sql delete from expiry where id = $id;
        reply(@{ok: true});
    }

    // Only bookings that were not confirmed still have their timer.
    // GUESS: a timer's handler gets all the columns, `at` first.
    on expiry(at, id) {
        let b = row(sql delete from booked where id = $id returning room, person, starts, ends);
        do letter(b.person, "Your booking of ${b.room} from ${b.starts} to ${b.ends} was not confirmed in time and is released.");

        // Whoever was refused and would now get this room is told, and forgotten.
        let again = sql delete from refused f
            where f.starts > now()
              and f.people <= (select r.seats from room r where r.name = $b.room)
              and not exists (select 1 from booked o
                              where o.room = $b.room and o.starts < f.ends and o.ends > f.starts)
            returning f.person, f.starts, f.ends;
        for r in again {
            do letter(r.person, "${b.room} is free again from ${r.starts} to ${r.ends}. It is not booked for you yet.");
        }
    }

    on letter.failed(person, body, why) {
        sql insert into undelivered values ($person, $body, $why);
    }

    do letter(person: int, body: text) retry 5 within "1 day" {
        let address = value(sql select email from staff where id = $person);
        // The person has left since: there is nobody to write to.
        if address == null { return; }
        mail.send(@{to: $address, body: $body, key: $action.id});
    }

    fn free_rooms(starts: timestamptz, ends: timestamptz, people: int) {
        return sql select r.name, r.seats from room r
            where r.seats >= $people
              and not exists (select 1 from booked b
                              where b.room = r.name and b.starts < $ends and b.ends > $starts);
    }

    // A room that is taken now becomes free when one of its bookings ends,
    // so the ends are the only starts to look at. Null if there is none that day.
    fn next_start(starts: timestamptz, ends: timestamptz, people: int) {
        let length = ends - starts;
        return value(sql select min(c.ends)
            from booked c join room r on r.name = c.room
            where r.seats >= $people
              and c.ends > $starts
              and (c.ends at time zone $zone)::date = ($starts at time zone $zone)::date
              and not exists (select 1 from booked b
                              where b.room = c.room
                                and b.starts < c.ends + $length and b.ends > c.ends));
    }
}

pub fn open_building(rooms: [Room]) {
    // GUESS: a function may make an actor; it exists when the transaction commits.
    return building.new(rooms);
}

// Gives @{room, id, confirm_by}, or @{room: null, next} where `next` may be null.
pub task book(b: actor, person: int, starts: timestamptz, ends: timestamptz, people: int) {
    if not exists(sql select 1 from staff where id = $person) {
        fail("unknown_person", "there is no person ${person}", @{person: $person});
    }
    let answer = call b.wanted(person, starts, ends, people);
    return answer;
}

pub task confirm_booking(b: actor, person: int, id: int) {
    let answer = call b.confirm(id, person);
    return answer;
}

// For the tests: an hour of tomorrow, so that no test crosses midnight.
fn tomorrow(hour: int) {
    return value(sql select (date_trunc('day', now() at time zone $zone)
                             + interval '1 day' + $hour * interval '1 hour') at time zone $zone);
}

fn bookings(b: actor) {
    // GUESS: the module's own name works here as it does from outside.
    return count(sql select 1 from meetings.building_booked where actor = $b);
}

test "two requests for the last room" {
    sql insert into staff values (1, 'ann@example.org'), (2, 'bob@example.org');
    let b = open_building(@[@{name: "Large", seats: 10}, @{name: "Small", seats: 4}]);

    // The smallest that fits comes first; eight people fit only into the large one.
    assert(book(b, 1, tomorrow(10), tomorrow(11), 3).room == "Small");
    assert(book(b, 1, tomorrow(10), tomorrow(11), 8).room == "Large");

    let second = book(b, 2, tomorrow(10), tomorrow(11), 8);
    assert(second.room == null, "the last room was given twice");
    assert(second.next == tomorrow(11));
    assert(bookings(b) == 2);

    // GUESS: a function written in a test may start a task, as the test itself may.
    let e = error_of(fn() { book(b, 99, tomorrow(14), tomorrow(15), 2); });
    assert(e.kind == "unknown_person");
}

test "a booking not confirmed in time" {
    sql insert into staff values (1, 'ann@example.org'), (2, 'bob@example.org');
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let b = open_building(@[@{name: "Small", seats: 4}]);
    let first = book(b, 1, tomorrow(10), tomorrow(12), 2);
    assert(book(b, 2, tomorrow(11), tomorrow(12), 3).room == null);

    pass(interval("14 minutes"));
    assert(bookings(b) == 1 and len(sent) == 0);

    pass(interval("2 minutes"));
    assert(bookings(b) == 0);
    // Actions run side by side, so the order of the mails is not known.
    assert(value(sql select string_agg(a, ' ' order by a) from unnest($sent) a)
           == "ann@example.org bob@example.org");
    assert(error_of(fn() { confirm_booking(b, 1, first.id); }) != null);

    pass(interval("1 day"));
    assert(len(sent) == 2, "a mail was sent twice");
}

test "a booking confirmed in time" {
    sql insert into staff values (1, 'ann@example.org');
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let b = open_building(@[@{name: "Small", seats: 4}]);
    let first = book(b, 1, tomorrow(10), tomorrow(11), 2);

    pass(interval("10 minutes"));
    confirm_booking(b, 1, first.id);
    pass(interval("1 hour"));
    assert(bookings(b) == 1);
    assert(len(sent) == 0);
}
```

## 2. Archive

```
module archives;

schema Job { source: text, archive: text, days: int, batch: int?, .. }

// Moves the rows of `source` older than `days` days into `archive`.
// Gives @{moved, stuck}: how many went, and the ids of those that could not.
pub task archive(request: any) {
    let job = request as Job;
    let size = job.batch;
    if size == null { size = 1000; }
    if size < 1 { fail("bad_request", "batch must be 1 or more", @{batch: $size}); }
    if job.days < 0 { fail("bad_request", "days must not be negative", @{days: $job.days}); }
    if job.source == job.archive { fail("bad_request", "a table cannot be its own archive", @{source: $job.source}); }

    let source = table(job.source);
    let target = table(job.archive);
    // GUESS: a table value may stand after LIKE.
    sql create table if not exists $target (like $source);
    sql create table if not exists archive_errors (source text, id bigint, why text, at timestamptz);

    let cutoff = now() - job.days * interval("1 day");
    let moved = 0;
    let stuck = @[];
    // Batches go by id, so a row that stayed behind is not met again. Null: nothing to move.
    let last = value(sql select min(id) - 1 from $source where at < $cutoff);
    while last != null {
        let found = rows(sql select id from $source
                             where at < $cutoff and id > $last order by id limit $size);
        if len(found) == 0 { break; }
        let ids = @[r.id for r in found];
        let part = move(job.source, source, target, cutoff, ids);
        moved = moved + part.moved;
        stuck = @[..$stuck, ..$part.stuck];
        last = ids[len(ids) - 1];
    }
    return @{moved: $moved, stuck: $stuck};
}

// A task, because each half has to be committed by itself.
task move(name: text, source, target, cutoff: timestamptz, ids) {
    let why = "";
    try {
        // One statement, so one transaction: a row is in one of the two tables at any time.
        // GUESS: the value of a WITH that ends in INSERT is the number of rows inserted.
        let n = sql with gone as (
                delete from $source where id = any($ids) and at < $cutoff returning *)
            insert into $target select * from gone;
        return @{moved: $n, stuck: @[]};
    } catch e {
        why = e.message;
    }

    if len(ids) == 1 {
        sql insert into archive_errors values ($name, ${ids[0]}, $why, now());
        return @{moved: 0, stuck: $ids};
    }

    let half = len(ids) / 2;
    // GUESS: a comprehension takes a range, as `for` does.
    let a = move(name, source, target, cutoff, @[ids[i] for i in 0..half]);
    let b = move(name, source, target, cutoff, @[ids[i] for i in half..len(ids)]);
    return @{moved: ${a.moved + b.moved}, stuck: @[..$a.stuck, ..$b.stuck]};
}

test "old rows go, a row that cannot is noted and stepped over" {
    sql {
        create table trial_events (id bigint primary key, at timestamptz, what text);
        create table trial_events_old (id bigint check (id <> 3), at timestamptz, what text);
        insert into trial_events
            select i, now() - interval '40 days', 'old' from generate_series(1, 6) i;
        insert into trial_events values (7, now(), 'new');
    }
    let request = @{source: "trial_events", archive: "trial_events_old", days: 30, batch: 4, asked_by: "Ann"};

    assert(archive(request) == @{moved: 5, stuck: @[3]});
    assert(count(sql select 1 from trial_events_old) == 5);
    assert(count(sql select 1 from trial_events where id in (3, 7)) == 2);
    assert(count(sql select 1 from trial_events) == 2);
    assert(count(sql select 1 from archive_errors where source = 'trial_events' and id = 3) == 1);

    // A second run moves nothing twice.
    assert(archive(request).moved == 0);
    assert(count(sql select 1 from trial_events_old) == 5);
}
```

## 3. Reading

1. `f1()` returns 1. The query is run by `count`, after the update made the prices 8, 12 and 24, and only 'a' is below 10.
2. `f2()` returns `@{a: 3, b: 2, n: 2}`. `push` gives a longer array to `a` only, and the query keeps the value 5 that `$least` had where it was written, so it finds 'b' and 'c'.
3. `f3()` returns `@{n: 11, rows: 3}`. The caught error undoes the insert, and the variable keeps its 1 and gets 10 more.
4. `f4()` returns `"neither"`. `value` gives null for no row, `x < 5` and `not (x < 5)` are both null, and a null in a condition counts as false.
5. `f5(@{sku: "a", qty: 1})` returns null, because a missing field of type `text?` becomes null. The call with `colour` returns nothing: `as Line` raises an error, because the schema does not name `colour` and does not end with `..`.
6. `lit` becomes empty at second 60, because the first `off` takes out all rows of `lit`, the one of second 30 included; the `off` of second 90 finds nothing. `tell` is ordered twice, at seconds 0 and 30, because each press puts in a row with a new time, and each is a `+lit`.
7. `log` has 2 rows for this action. Each SQL statement of an action is a transaction of its own, so the insert of the first try stays when `mail.send` fails, and the second try inserts again.

### The module `wrong`

The description seldom says when a mistake is found. "At definition" below is my reading wherever the text of the module is enough to see it.

1. `return sql select * from people where town = city;` A name without `$` is a column. It fails when the query runs, if `people` has no column `city` (a compiler that knows the table could refuse it at definition). If there is such a column, the result is wrong without an error.
   `return sql select * from people where town = $city;`
2. `pub fn invite(id: int) {` A service is called in a function. Refused at definition.
   `pub task invite(id: int) {`
3. `mail.send(@{to: who.email, body: "Come, ${who.name}"});` A field inside a document literal needs `$`. Refused at definition.
   `mail.send(@{to: $who.email, body: "Come, ${who.name}"});`
   For an unknown id `who` is null and this line fails when it runs, so `if who == null { fail("unknown", "nobody has the id ${id}"); }` belongs above it.
4. `pub fn lend(lib: actor, book: text) {` `call` is allowed only in a task or an action. Refused at definition.
   `pub task lend(lib: actor, book: text) {`
5. `let n = count(sql select 1 from $t, 2);` The `, 2` belongs to the SQL text, where it is a syntax error. Refused at definition. Braces would not help, since `count` takes one argument. From the function's name I take the 2 for a factor.
   `let n = count(sql select 1 from $t) * 2;`
6. `insert into seen values ($n);` The word `sql` is missing. Refused at definition.
   `sql insert into seen values ($n);`
7. `sql insert into visits values ($n);` in `on hit`. A step has no access to the database's tables. Refused at definition. The action `save` does this insert, and nothing orders it yet.
   `do save(n, "hit");`
8. `+total(x + n) :- hit(n), total(x).` Wrong result without an error, for two reasons. `total` is empty at the start, so the rule never gives a row. If it had a row, the old total would stay beside the new one. The rule stays and needs two companions:
   `on new() { sql insert into total values (0); }`
   `+total(x + n) :- hit(n), total(x), n != 0.`
   `-total(x) :- hit(n), total(x), n != 0.`
9. `warn("many") :- total(x), x > 100.` A rule that orders an action needs something momentary in its body. Refused at definition. The change of `total` is seen after the next phase, so a phase line goes before it.
   `.phase after`
   `warn("many") :- +total(x), x > 100.`
10. `note(n, "failed") :- save.failed(n).` The event has all the arguments of the action and the reason, three in all. Refused at definition.
    `note(n, "failed") :- save.failed(n, _, _).`
11. `do warn(what: text) { .. }` It says neither `retry n` nor `once`. Refused at definition.
    `do warn(what: text) retry 3 { mail.send(@{to: "me", body: $what}); }`
12. `do note(n: int, what: text) retry 3 { sql insert into seen values ($n); }` An action cannot touch the state. Refused at definition, or when it runs if `seen` is looked up only then as a table of the database.
    `do note(n: int, what: text) retry 3 { send self.noted(n); }`
    with `event noted(n: int);` and the rule `+seen(n) :- noted(n).`

## Notes

### (1) Silent, ambiguous or contradictory

- **A function called by a task.** "A function runs in the transaction of its caller", but a task has none. I could not tell whether each statement of such a function commits alone or the whole function does. I made `move` a task for this reason.
- **`try` in a task.** It "undoes what was written in it", while each statement of a task is already committed. I kept one statement in the `try`.
- **A writing statement kept in a variable.** `let again = sql delete .. returning ..;` runs at once and gives "the rows". I assumed `for r in again` walks them and does not run the delete again.
- **Handlers of timers.** No example has one. I assumed `on expiry(at, id)` with `at` included, as in the rules.
- **Deleting a timer's row.** "Reads and writes states and timers by SQL" led me to assume that `sql delete from expiry where id = $id;` stops the timer.
- **`int` and `bigint`.** The types list only `int`. I left `ids` in `move` without a type.
- **Values in documents.** I assumed a `timestamptz` in `reply(@{next: ..})` comes back as one, so `second.next == tomorrow(11)` can hold. The text form of a time in `"${b.starts}"` is not described.
- **Time zone.** Nothing says which zone a step has. I wrote `const zone`.
- **State rows.** It is not said whether a state is a set or may hold equal rows. I guarded `refused` with `not exists`.
- **`pub` on actors.** `pub` is for `fn`, `task` and `rules`, so I do not know whether another module can write `meetings.building.new(..)`. I added `open_building`.
- **`error_of(fn() { book(..); })`.** A function may not start a task, a test may. This function is in a test.
- **`exists`, `count` and tables in tests.** I assumed `staff` exists when the tests run, as `stock` does in program 1.
- **When mistakes are found.** Task 3 asks for it, and the description says it for almost no rule.
- **`do` in a function of the actor.** "It may write" does not say whether it may order actions, so I kept every `do` in handlers.

### (2) Missing or awkward

- A default for a null: I wanted `job.batch` or 1000 in one expression and wrote `let size = job.batch; if size == null { size = 1000; }`. A default in the schema would also do.
- A slice of an array. `@[ids[i] for i in 0..half]` is long for "the first half".
- The last element: `ids[len(ids) - 1]`.
- A number for a new booking. `random()` is forbidden in steps and there is no sequence, so I keep `state counter(last: int)`.
- A key or a uniqueness rule on a state.
- The actor's step cannot read `staff`, so `book` checks the person outside and `letter` reads the address later. This worked well, but a person deleted in between has to be handled in the action.
- Checking the mails in a test when actions run side by side needs `string_agg(a, ' ' order by a)`. A sort for arrays would help.
- `error_of` gives only "an error or null"; I do not know the `kind` of a `reject`, so that test only checks `!= null`.

### (3) Habits corrected

- `ids[0..half]` became a comprehension, since slices are not described.
- `from ${free_rooms(starts, ends, people)}` became `let free = ..; .. from $free`, since only `$x` is described for FROM.
- Columns `from` and `to` became `starts` and `ends`, since they are reserved words in SQL.
- `return call b.wanted(..)` became `let answer = call ..; return answer;`, the only form shown.
- The recursion in `move` was planned inside `catch`. I moved it below, so that no task starts inside the error handling.
