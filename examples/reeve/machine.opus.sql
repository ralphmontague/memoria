-- An actor that watches a machine and asks two services about an alarm.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/b-opus.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table tickets (id bigint generated always as identity, machine text, cause text, parts boolean, at timestamptz);

create module machines as $reeve$
module machines;
use service diagnosis;
use service spares;
use service pager;

const hottest = 90;                          // over this it is too hot
const spell_length = interval("1 minute");   // too hot for so long is an alarm
const silence = interval("30 seconds");      // no reading for so long is a break
const window = 20;                           // readings kept
const answer_time = interval("5 minutes");   // then the ticket is written with what there is
const patience = interval("10 minutes");     // then the head is paged
const alarms_kept = 10;

pub actor watcher {
    event set_up(name: text, model: text);
    event reading(temperature: float, vibration: float);
    event acknowledged(n: int);              // n is the alarm's number, it is in the message
    event diagnosed(n: int, cause: text);
    event stocked(n: int, parts: bool);

    state machine(name: text, model: text);
    state recent(n: int, at: timestamptz, temperature: float, vibration: float);
    state spell(since: timestamptz, told: bool);   // at most one row: it is too hot since then
    state alarm(n: int, at: timestamptz);          // the last alarms
    state waits(n: int, what: text);               // answers still to come
    state cause_found(n: int, cause: text);
    state parts_found(n: int, parts: bool);
    pub state open(n: int);                        // at most one row: the alarm not acknowledged
    pub state trouble(n: int, what: text, why: text);

    timer overdue(at: timestamptz, n: int);
    timer unanswered(at: timestamptz, n: int);

    on set_up(name, model) {
        if exists(sql select 1 from machine) { reject("the machine is set up already"); }
        sql insert into machine values ($name, $model);
    }

    on reading(temperature, vibration) {
        let me = row(sql select name, model from machine);
        if me == null { reject("the machine is not set up"); }

        let t = now();   // GUESS: in a handler now() is the step's time, the same as now(t) in the rules
        let unbroken = exists(sql select 1 from recent where at >= ${t - silence});
        let n = value(sql select coalesce(max(n), 0) + 1 from recent);
        sql insert into recent values ($n, $t, $temperature, $vibration);
        sql delete from recent where n <= ${n - window};

        if temperature <= hottest or not unbroken { sql delete from spell; }
        if temperature > hottest {
            if not exists(sql select 1 from spell) { sql insert into spell values ($t, false); }
            if exists(sql select 1 from spell where not told and since <= ${t - spell_length}) {
                // One spell gives one alarm at most, also when it goes on after the acknowledgement.
                sql update spell set told = true;
                if not exists(sql select 1 from open) {
                    let a = value(sql select coalesce(max(n), 0) + 1 from alarm);
                    sql insert into alarm values ($a, $t);
                    sql insert into open values ($a);
                    sql insert into waits values ($a, 'diagnosis'), ($a, 'spares');
                    sql delete from alarm where n <= ${a - alarms_kept};
                    sql delete from cause_found where n <= ${a - alarms_kept};
                    sql delete from parts_found where n <= ${a - alarms_kept};
                    sql delete from trouble where n <= ${a - alarms_kept};

                    // Two actions, so that the two services are asked side by side.
                    let last = rows(sql select at, temperature, vibration from recent order by n);
                    do diagnose(a, last);
                    do look_up(a, me.model);
                }
            }
        }
    }

    on acknowledged(n) {
        if not exists(sql select 1 from open where n = $n) { reject("alarm ${n} is not open"); }
        if exists(sql select 1 from waits where n = $n) { reject("nobody has been paged for alarm ${n} yet"); }
        sql delete from open where n = $n;
    }

    rules {
        .phase answers
        +overdue(t + $answer_time, n) :- +open(n), now(t).   // GUESS: +open sees a row that a handler has put in
        // An answer that comes after `overdue` finds nothing in `waits` and is left out.
        +cause_found(n, c) :- diagnosed(n, c), waits(n, "diagnosis").
        +parts_found(n, p) :- stocked(n, p), waits(n, "spares").
        -waits(n, "diagnosis") :- diagnosed(n, _), waits(n, "diagnosis").
        -waits(n, "diagnosis") :- diagnose.failed(n, _, _), waits(n, "diagnosis").
        -waits(n, "spares") :- stocked(n, _), waits(n, "spares").
        -waits(n, "spares") :- look_up.failed(n, _, _), waits(n, "spares").
        -waits(n, w) :- overdue(_, n), waits(n, w).

        .phase conclude
        ready(n) :- -waits(n, _), !waits(n, _).
        file(n) :- ready(n).
        page_duty(n) :- ready(n).
        +unanswered(t + $patience, n) :- ready(n), now(t).
        page_head(n) :- unanswered(_, n), open(n).

        // What an administrator should see.
        +trouble(n, "ticket", w) :- file.failed(n, w).
        +trouble(n, "page to the person on duty", w) :- page_duty.failed(n, w).
        +trouble(n, "page to the head", w) :- page_head.failed(n, w).
        +trouble(n, "page to the head", "a crash, it is not known whether it went") :- page_head.unknown(n).
    }

    do diagnose(n: int, readings: [any]) retry 3 {
        let a = diagnosis.ask(@{readings: $readings});   // GUESS: the method's name and the answer's field
        send self.diagnosed(n, a.cause);
    }

    do look_up(n: int, model: text) retry 3 {
        let a = spares.ask(@{model: $model});            // GUESS: the method's name and the answer's field
        send self.stocked(n, a.in_stock);
    }

    // The machine and the alarm's time are the ticket's key here: a second try must not write a second ticket.
    do file(n: int) retry 5 {
        let f = row(ask self.findings(n));
        sql insert into tickets (machine, cause, parts, at)
            select $f.machine::text, $f.cause::text, $f.parts::boolean, $f.at::timestamptz
            where not exists (select 1 from tickets k where k.machine = $f.machine and k.at = $f.at);
    }

    do page_duty(n: int) retry 5 {
        let f = row(ask self.findings(n));
        pager.send(@{key: ${action.id}, to: "duty", text: ${in_words(n, f)}});   // GUESS: the pager knows who is on duty
    }

    do page_head(n: int) once {
        let f = row(ask self.findings(n));
        pager.send(@{key: ${action.id}, to: "head", text: ${"Nobody has acknowledged. " || in_words(n, f)}});
    }

    // One row; cause and parts are null when their service has not answered.
    fn findings(n: int) {
        return sql select m.name as machine, a.at, c.cause, p.parts
            from machine m cross join alarm a
            left join cause_found c on c.n = a.n
            left join parts_found p on p.n = a.n
            where a.n = $n;
    }

    // Null before the first reading. From outside: ask w.average_temperature()
    fn average_temperature() { return value(sql select avg(temperature) from recent); }
}

fn in_words(n: int, f: any) {
    let cause = "not known";
    if f.cause != null { cause = f.cause; }
    let parts = "not known";
    if f.parts != null {
        if f.parts { parts = "in stock"; } else { parts = "not in stock"; }
    }
    return "Alarm ${n}: ${f.machine} is too hot since ${f.at}. Cause: ${cause}. Parts: ${parts}.";
}

pub fn watch(name: text, model: text) {
    let w = watcher.new();
    send w.set_up(name, model);
    return w;
}
$reeve$;
