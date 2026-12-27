-- An actor that watches a machine and asks two services about an alarm.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/b-sonnet.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table tickets (id bigint generated always as identity, machine text, cause text, parts boolean, at timestamptz);

create module plant as $reeve$
module plant;

use service diagnosis;
use service spares;
use service pager;

const limit = 90.0;
const hold = interval("1 minute");
const max_gap = interval("15 seconds");     // a longer silence breaks "without a break"
const answer_wait = interval("3 minutes");  // two tries of a minute, and some room
const ack_wait = interval("10 minutes");

pub schema Diagnosis { cause: text }
pub schema Stock { in_stock: bool }

pub actor watcher {
    event setup(name: text, model: text);
    event reading(temp: float, vibration: float);
    event diagnosed(alarm: int, cause: text);
    event spares_answered(alarm: int, parts: bool);
    event ticketed(alarm: int, ticket: int);
    event acknowledged(alarm: int);

    state about(name: text, model: text);
    state serial(n: int);
    state readings(at: timestamptz, temp: float, vibration: float);
    state hot(since: timestamptz, latest: timestamptz, spent: bool);
    pub state alarm(id: int, at: timestamptz);
    state waiting(alarm: int, what: text);
    state cause_found(alarm: int, cause: text);
    state parts_found(alarm: int, parts: bool);
    state paged(alarm: int);

    timer give_up(at: timestamptz, alarm: int);
    timer escalate(at: timestamptz, alarm: int);

    on setup(name, model) {
        if exists(sql select 1 from about) { reject("set up already"); }
        sql insert into about values ($name, $model);
        sql insert into serial values (0);
    }

    on reading(temp, vibration) {
        if not exists(sql select 1 from about) { reject("not set up"); }
        sql insert into readings values (now(), $temp, $vibration);   // GUESS: now() in a handler is the step's time
        sql delete from readings
            where at not in (select at from readings order by at desc limit 20);

        if temp <= limit { sql delete from hot; return; }

        let h = row(sql select since, latest, spent from hot);
        if h == null {
            sql insert into hot values (now(), now(), false);
            return;
        }
        if now() - h.latest > max_gap {
            sql update hot set since = now(), latest = now(), spent = false;
            return;
        }
        sql update hot set latest = now();
        if h.spent or now() - h.since < hold { return; }

        // one alarm for one stretch of heat
        sql update hot set spent = true;
        if exists(sql select 1 from alarm) { return; }

        let id = value(sql update serial set n = n + 1 returning n);
        sql insert into alarm values ($id, now());
        sql insert into waiting values ($id, 'cause'), ($id, 'parts');
        sql insert into give_up values (now() + $answer_wait, $id);   // GUESS: a handler sets a timer by insert
        do diagnose(id);
        do check_spares(id);
    }

    on acknowledged(a) {
        if not exists(sql select 1 from paged where alarm = $a) { reject("no paged alarm ${a}"); }
        sql delete from alarm where id = $a;
        sql delete from paged where alarm = $a;
        sql delete from cause_found where alarm = $a;
        sql delete from parts_found where alarm = $a;
    }

    rules {
        .phase gather
        +cause_found(a, c) :- diagnosed(a, c), waiting(a, "cause").
        +parts_found(a, p) :- spares_answered(a, p), waiting(a, "parts").
        -waiting(a, "cause") :- diagnosed(a, _), waiting(a, "cause").
        -waiting(a, "cause") :- diagnose.failed(a, _), waiting(a, "cause").
        -waiting(a, "parts") :- spares_answered(a, _), waiting(a, "parts").
        -waiting(a, "parts") :- check_spares.failed(a, _), waiting(a, "parts").
        -waiting(a, w) :- give_up(_, a), waiting(a, w).
        -diagnose(a) :- give_up(_, a), waiting(a, "cause").
        -check_spares(a) :- give_up(_, a), waiting(a, "parts").

        .phase file
        ticket(a) :- -waiting(a, _), !waiting(a, _).

        // the person on duty is paged even if the ticket could not be written
        +paged(a) :- ticketed(a, _).
        +paged(a) :- ticket.failed(a, _).
        page(a, "duty") :- ticketed(a, _).
        page(a, "duty") :- ticket.failed(a, _).
        +escalate(t + $ack_wait, a) :- ticketed(a, _), now(t).
        +escalate(t + $ack_wait, a) :- ticket.failed(a, _), now(t).
        page(a, "head") :- escalate(_, a), alarm(a, _).
    }

    do diagnose(alarm: int) retry 1 {
        let last = rows(ask self.last_readings());
        let d = diagnosis.diagnose(@{readings: $last}) as Diagnosis;   // GUESS: the service's method and fields
        send self.diagnosed(alarm, d.cause);
    }

    do check_spares(alarm: int) retry 1 {
        let m = row(ask self.machine());
        let s = spares.check(@{model: ${m.model}}) as Stock;           // GUESS: the service's method and fields
        send self.spares_answered(alarm, s.in_stock);
    }

    do ticket(alarm: int) retry 5 {
        let c = row(ask self.case_of(alarm));
        let id = 0;
        transaction {
            // the machine and the alarm's time identify the ticket, so a second try adds none
            let old = row(sql select id from tickets where machine = $c.name and at = $c.at);
            if old != null {
                id = old.id;
            } else {
                id = value(sql insert into tickets (machine, cause, parts, at)
                    values ($c.name, $c.cause, $c.parts, $c.at) returning id);
            }
        }
        send self.ticketed(alarm, id);
    }

    do page(alarm: int, whom: text) retry 5 {
        let c = row(ask self.case_of(alarm));
        if c == null { return; }   // acknowledged in the meantime
        let cause = c.cause;
        if cause == null { cause = "unknown"; }
        let stock = "unknown";
        if c.parts == true { stock = "in stock"; }
        if c.parts == false { stock = "not in stock"; }
        pager.send(@{                                                  // GUESS: the pager resolves "duty" and "head"
            to: $whom,
            text: "alarm ${alarm} on ${c.name}: cause ${cause}, parts ${stock}",
            key: ${action.id}
        });
    }

    fn machine() { return sql select name, model from about; }

    fn last_readings() { return sql select at, temp, vibration from readings order by at; }

    fn case_of(a: int) {
        return sql select m.name, al.at,
                (select cause from cause_found where alarm = $a) as cause,
                (select parts from parts_found where alarm = $a) as parts
            from alarm al, about m
            where al.id = $a;
    }

    // null when there is no reading yet
    fn average_temperature() { return value(sql select avg(temp) from readings); }
}

// From outside: `send w.reading(91.5, 0.2)`, `send w.acknowledged(1)`, `ask w.average_temperature()`.
pub fn watch(name: text, model: text) {
    let w = watcher.new();
    send w.setup(name, model);
    return w;
}
$reeve$;
