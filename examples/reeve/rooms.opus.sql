-- An actor that keeps the bookings of meeting rooms.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/c-opus.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table staff (id int, email text);

create module meetings as $reeve$
module meetings;
use service mail;

const hold = interval("15 minutes");
// The building's time zone: it says where "the same day" ends.
const zone = "UTC";

pub schema Room { name: text, seats: int }

pub actor building {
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
$reeve$;

select test, ok, error->>'message' as message from meetings.test();
