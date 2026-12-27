-- An actor that keeps the bookings of meeting rooms.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/c-sonnet.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table staff (id int, email text);

create module rooms as $reeve$
module rooms;
use service mail;

const hold = interval("15 minutes");

pub schema Room { name: text, seats: int }

pub actor desk {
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
$reeve$;

select test, ok, error->>'message' as message from rooms.test();
