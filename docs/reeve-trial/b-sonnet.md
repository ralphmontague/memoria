# Three programs in Reeve

## 1. Sales report

```
module sales_report;

// every field may be missing
schema Filters {                        // GUESS: a `T?` field of a schema may be absent, not only null
    region: text?,
    skus:   [text]?,
    first:  date?,
    last:   date?,
    least:  numeric?
}

fn check(filters: any) {
    // Checked here and not left to `as`: the description does not say that `as` refuses unknown fields.
    let unknown = value(sql select string_agg(k, ', ' order by k)
        from jsonb_object_keys($filters::jsonb) k            // GUESS: a document passes to SQL as jsonb
        where k not in ('region', 'skus', 'first', 'last', 'least'));
    if unknown != null {
        fail("unknown_filter", "unknown filter: ${unknown}", @{fields: $unknown});
    }
    return filters as Filters;
}

pub fn matching(filters: any) {
    let f = check(filters);
    let region = f.region?;
    let skus = f.skus?;                 // an empty list fits no row
    let first = f.first?;
    let last = f.last?;                 // the whole last day is included
    let least = f.least?;
    return sql select s.id, s.shop, h.name as shop_name, h.region, s.sku, s.qty, s.price, s.at,
                      s.qty * s.price as amount
        from sales s join shops h on h.id = s.shop
        where ($region::text is null or h.region = $region)
          and ($skus::text[] is null or s.sku = any($skus::text[]))   // GUESS: a list is a SQL array
          and ($first::date is null or s.at >= $first::date)
          and ($last::date is null or s.at < $last::date + 1)
          and ($least::numeric is null or s.qty * s.price >= $least);
}

pub fn summary(filters: any) {
    let found = keep(matching(filters));
    let sums = row(sql select coalesce(sum(amount), 0) as total, count(*) as n from $found);
    let best = rows(sql select shop_name as name, sum(amount) as total
        from $found
        group by shop, shop_name
        order by total desc, shop
        limit 3);
    return @{total: ${sums.total}, rows: ${sums.n}, best: $best};
}

// Returns the number of rows written. A row already there for a shop and day is replaced;
// rows of earlier calls that no longer fit the filters stay.
pub fn store_totals(filters: any, target: text) {
    let found = matching(filters);
    sql create table if not exists table($target) (          // GUESS: `table(..)` names a table in DDL
        shop int, day date, total numeric, primary key (shop, day));
    return sql insert into table($target) (shop, day, total) // GUESS: and as the target of an insert
        select shop, at::date, sum(amount) from $found group by shop, at::date
        on conflict (shop, day) do update set total = excluded.total;
}

test "filters choose the rows, and an unknown one is named" {
    sql insert into shops values (-1, 'T1', 'test-region'), (-2, 'T2', 'test-region');
    sql insert into sales values
        (-1, -1, 'A', 2, 10, '2026-03-01 12:00+00'),
        (-2, -2, 'B', 1, 50, '2026-03-02 12:00+00'),
        (-3, -2, 'B', 1,  1, '2026-03-02 12:00+00');

    let s = summary(@{region: "test-region", least: 5});
    assert(s.total == 70, "total");
    assert(s.rows == 2, "rows");
    assert(s.best[0].name == "T2", "best shop first");

    let a = summary(@{region: "test-region", skus: @["A"]});
    assert(a.total == 20, "by sku");

    let e = error_of(fn() { summary(@{regoin: "north"}); });
    assert(e != null, "an unknown filter is refused");
    assert(e.data.fields == "regoin", "and named");
}
```

## 2. Who may do what

```
module access;

rules model(member: relation, grants: relation, denies: relation, contains: relation) {
    // a subject is itself, and in every group above it
    is_in(who, grp) :- member(who, grp).
    is_in(x, x) :- member(x, _).
    is_in(x, x) :- member(_, x).
    is_in(x, x) :- grants(x, _, _).
    is_in(x, x) :- denies(x, _, _).
    is_in(w, g) :- is_in(w, h), member(h, g).

    // a right on `top` is a right on `obj`
    covers(top, obj) :- contains(top, obj).
    covers(o, o) :- grants(_, _, o).
    covers(o, o) :- denies(_, _, o).
    covers(o, o) :- contains(o, _).
    covers(o, o) :- contains(_, o).
    covers(a, c) :- covers(a, b), contains(b, c).

    granted(who, act, obj) :- is_in(who, g), grants(g, act, top), covers(top, obj).
    denial(who, act, obj, grp, src) :- is_in(who, grp), denies(grp, act, src), covers(src, obj).
    denied(who, act, obj) :- denial(who, act, obj, _, _).
    allowed(who, act, obj) :- granted(who, act, obj), !denied(who, act, obj).
}

fn over(members: relation) {
    return model(members,
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

fn current() { return over(sql { select who, of_group from member }); }

pub fn may(who: text, action: text, object: text) {
    let allowed = current().allowed;
    return exists(sql select 1 from $allowed r
        where r.who = $who and r.act = $action and r.obj = $object);
}

pub fn why_not(who: text, action: text, object: text) {
    let m = current();
    let granted = m.granted;
    let denial = m.denial;

    let has_grant = exists(sql select 1 from $granted r
        where r.who = $who and r.act = $action and r.obj = $object);
    let denials = value(sql select string_agg(
            format('group %s is denied %s on %s', d.grp, d.act, d.src), '; ' order by d.grp, d.src)
        from $denial d
        where d.who = $who and d.act = $action and d.obj = $object);

    if denials != null {
        if has_grant { return "${who} may not ${action} ${object}: ${denials}"; }
        return "${who} may not ${action} ${object}: ${denials}; there is no grant either";
    }
    if not has_grant {
        return "${who} may not ${action} ${object}: there is no grant to any group of ${who} on it or on anything that contains it";
    }
    return "${who} may ${action} ${object}: nothing is refused";
}

// The rights that would be new, for `who` and for everything under `who`. Writes nothing.
pub fn would_add(who: text, to_group: text) {
    let before = current().allowed;
    let after = over(sql {
        select who, of_group from member
        union select $who::text, $to_group::text }).allowed;
    return rows(sql select n.who, n.act as action, n.obj as object
        from (select who, act, obj from $after
              except
              select who, act, obj from $before) n
        order by 1, 2, 3);
}

test "a denial wins, and a proposal changes nothing" {
    sql insert into member values ('t-ann', 't-dev'), ('t-dev', 't-staff');
    sql insert into grants values ('t-staff', 'read', 't-docs'), ('t-ops', 'run', 't-docs');
    sql insert into denies values ('t-dev', 'read', 't-secret');
    sql insert into contains values ('t-docs', 't-secret');

    assert(may("t-ann", "read", "t-docs"), "inherited grant");
    assert(not may("t-ann", "read", "t-secret"), "the denial wins");
    let added = would_add("t-ann", "t-ops");
    assert(len(added) == 2, "run on the docs and on what they contain");
    assert(not may("t-ann", "run", "t-docs"), "nothing changed");
}
```

## 3. A machine watched

```
module plant;

use service diagnosis;
use service spares;
use service pager;

const limit = 90.0;
const hold = interval("1 minute");
const max_gap = interval("15 seconds");     // a longer silence breaks "without a break"
const answer_wait = interval("3 minutes");  // two tries of a minute, and some room
const ack_wait = interval("10 minutes");

schema Diagnosis { cause: text }
schema Stock { in_stock: bool }

actor watcher {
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
```

## Notes

### 1. Where the description was silent, ambiguous or contradictory

- **Schemas and unknown fields.** `d as Item` "checks and gives the document". It does not say whether an extra field fails. Patterns are closed without `..`, schemas are not described either way. I checked the keys in SQL with `jsonb_object_keys($filters::jsonb)`.
- **Optional fields.** `note: text?` "may be null". It is not said that the field may be absent. I assumed it may, and read with `f.region?`.
- **A table name that is a value.** `table(name)` "is the relation whose name is in a text", and `$x` is "never text". Nothing says how to create or insert into such a table. I wrote `table($target)` in both places. Task 1 depends on this guess.
- **Table name syntax.** The text shows `table(name)` as a Reeve expression. I do not know whether inside SQL it is `table($name)`, `table(name)` or only usable through a variable in FROM.
- **`assert`.** The text gives `assert(cond, "message")`, example 1 writes `assert(e.kind == "no_stock")`. I always gave a message.
- **What a test sees.** Is the database empty or the real one? I used negative ids and `t-` names.
- **`value` and `row` on no rows.** `row` gives null. For `value` it is not said. I used aggregates and scalar subqueries, which always give one row.
- **`value(sql update .. returning n)`.** Assumed to work as in the `insert .. returning` example.
- **Lazy queries and variables.** I assumed `$x` is bound where the query is written, not where it is read.
- **SQL nulls and types.** I cast (`$region::text`) without knowing whether Reeve gives a null parameter a type.
- **Numbers.** Is `90.0` or `2.0` a `float` or a `numeric`? Does `s.total == 70` compare a numeric with an int?
- **Rules.** Not said: whether a rules call is evaluated lazily, whether a filter on its result limits the work, whether two heads of one relation may repeat a variable (`is_in(x, x)`), and whether a rules result can be returned from a `fn`.
- **Action retries.** "after a crash in the middle a `retry` runs again" speaks of crashes only. "failed for good" suggests errors are retried too. I assumed they are.
- **Service timeouts.** Nothing says a call ever gives up. I added the `give_up` timer and cancel both actions.
- **Failure events.** The text says `mail.failed(x, why)` for `mail(x)`. I assumed all the action's parameters, then `why`. Whether `on diagnose.failed(..)` is allowed is not said; I used rules, as example 3 does.
- **Timers from a handler.** "a row put in waits" and handlers "write the states by SQL". A timer is not called a state. I inserted by SQL.
- **`+s` and `-s` after a handler.** It is not said whether rules see a handler's changes as "just come". I avoided depending on it: `-waiting` in the `file` phase is made by rules.
- **`-s` against `-action`.** `-x(..) :-` removes a row or stops an action, told apart by the declaration of `x`. I assumed so.
- **`now()` in a handler.** `now(t)` is defined as the step's time, `now()` is only listed.
- **Actor creation.** `new()` takes no arguments in the examples, so the machine's name and model come in a `setup` event. An event sent before it is rejected.
- **SQL in an action.** I assumed each statement outside `transaction { }` is its own transaction, and that `transaction` is a block and gives no value.
- **Service methods.** "one document in, one document out" gives no rule for method names.
- **`for i in 0..n { }` "(without `n`)".** I read it as an endless loop. I did not use it.

Choices the task left open:

- An alarm stays open until it is acknowledged, and it can be acknowledged only after the page was ordered.
- One stretch of heat raises at most one alarm. A new one needs the temperature to fall to 90 or below, or a gap in the readings.
- A silence over 15 seconds breaks the minute. The alarm is raised by the first reading at or after 60 seconds.
- An alarm that nobody ever acknowledges blocks later ones.

### 2. What I wanted and could not write, or found awkward

- **Optional filters.** Every one is `($x::t is null or ..)`, after five lines of `let x = f.x?;`. I could not see a way to add a `where` part to a query only when the filter is there, other than wrapping queries one in another with `if`.
- **Unknown fields.** A way to say that a schema is closed, or `keys(d)`.
- **Writing to a named table.** See above. Without it task 1 cannot be written.
- **Restricting rules to one subject.** `may` computes the rights of everyone and filters. I could pass a one-row relation to the rules to seed `is_in`, but `would_add` needs everyone, so it would take a second rules block or a flag.
- **Reflexive closure.** `covers(o, o)` takes four rules to name the domain.
- **Actions that need data.** `ticket` and `page` call `ask self.case_of(alarm)`, so the data is read after the step and may have changed. Passing it as parameters would make `cancel` repeat every argument.
- **Cancelling.** `-diagnose(a)` must give all parameters, which pushed me to keep them minimal.
- **Order of rules and handlers.** The readings are handled in a handler and the answers in rules. The split follows what each can say: trimming to 20 rows is easy in SQL, "both have answered" is easy in rules.
- **Idempotent insert.** The `tickets` table has no column for `action.id`, so I used the machine and the alarm's time.
- **No test for the actor.** How a test waits for steps, moves time or replaces a service is not described.

### 3. Habits from other languages that I corrected

- For the unknown filter I first reached for `keys(f)` as in Python or JavaScript. Reeve describes no such function, hence the SQL.
- I first thought of `sql create table ${target}` as string interpolation. `${..}` is a value, never text.
- I first read a missing filter as `f.region`. A missing field is an error; it is `f.region?`.
- I first wrote the reflexive case of `covers` as the only first rule. The first head names the columns, so `covers(top, obj) :- contains(top, obj).` has to come first.
- I wanted one helper that checks "both answered" and orders `do ticket(..)`, called from four handlers. A `fn` in an actor only reads, so it became the `gather` and `file` phases.
- I first declared `let id` inside `transaction { }` and sent it after the block. I moved the declaration out, assuming block scope.
