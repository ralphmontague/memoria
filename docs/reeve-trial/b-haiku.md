# Reeve trial, programs by Haiku 5.5

## 1. Sales report

```
module sales;

// GUESS: a field typed `T?` may be absent from the document, and then reads as null.
schema Filters { region: text?, skus: [text]?, first: date?, last: date?, least: numeric? }

// Returns the sales that fit. A key the schema does not know fails here.
pub fn sales_of(filters: any) {
    let f = filters as Filters; // GUESS: an extra field fails the check and its message names it
    return sql select s.*
        from sales s
        where s.shop in (select id from shops where $f.region is null or region = $f.region)
          and ($f.skus is null or s.sku = any($f.skus)) // GUESS: an array of text is a value
          and ($f.first is null or s.at >= $f.first)
          and ($f.last is null or s.at < $f.last + interval '1 day')
          and ($f.least is null or s.qty * s.price >= $f.least);
}

pub fn summary(filters: any) {
    let rel = sales_of(filters);
    let total = value(sql select coalesce(sum(qty * price), 0) from $rel);
    let n = count(rel);
    let best = rows(sql select sh.name as name, sum(s.qty * s.price) as total
        from $rel s join shops sh on sh.id = s.shop
        group by sh.name
        order by total desc
        limit 3);
    return @{total: $total, rows: $n, best: $best};
}

// Writes totals by shop and day into the table named by `target`, and returns the rows written.
pub fn write_daily(filters: any, target: text) {
    let rel = sales_of(filters);
    // GUESS: `ident(text)` gives a name that SQL text takes where a table name goes
    sql create table if not exists ${ident(target)} (shop int, day date, total numeric, n int);
    let n = sql insert into ${ident(target)} (shop, day, total, n)
        select s.shop, cast(s.at as date), sum(s.qty * s.price), count(*)
        from $rel s
        group by s.shop, cast(s.at as date);
    return @{written: $n};
}

test "totals by shop, filtered by region" {
    sql insert into shops values (1, 'North', 'north'), (2, 'South', 'south');
    sql insert into sales values
        (1, 1, 'A', 2, 5.0, timestamptz '2026-01-02 10:00'),
        (2, 2, 'A', 9, 1.0, timestamptz '2026-01-02 10:00');
    let s = summary(@{region: "north"});
    assert(s.total == 10, "north total");
    assert(s.rows == 1, "north rows");
    assert(s.best[0].name == "North", "best shop");
}
```

## 2. Who may do what

```
module access;

// The rules. Each argument is a relation, columns by position.
rules access(member: relation, grants: relation, denies: relation, contains: relation) {
    in_group(w, g) :- member(w, g).
    in_group(w, g) :- in_group(w, h), member(h, g).

    node(o) :- grants(_, _, o).
    node(o) :- denies(_, _, o).
    node(o) :- contains(o, _).
    node(o) :- contains(_, o).
    covers(o, o) :- node(o).
    covers(o, i) :- covers(o, m), contains(m, i).

    allow(w, a, i) :- in_group(w, g), grants(g, a, o), covers(o, i).
    denial(w, a, i, g, o) :- in_group(w, g), denies(g, a, o), covers(o, i).
    permit(w, a, i) :- allow(w, a, i), !denial(w, a, i, _, _).
}

// The relations of the rules, for a given membership table.
fn acl(members) {
    return access(
        members,
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

// (b) true or false.
pub fn may(who: text, action: text, object: text) {
    let p = acl(sql { select who, of_group from member }).permit;
    return exists(sql select 1 from $p where w = $who and a = $action and i = $object);
}

// (c) the reason of a refusal, in words.
pub fn explain(who: text, action: text, object: text) {
    let r = acl(sql { select who, of_group from member });
    let p = r.permit;
    if exists(sql select 1 from $p where w = $who and a = $action and i = $object) {
        return "allowed";
    }
    let d = r.denial;
    let found = rows(sql select g, o from $d where w = $who and a = $action and i = $object limit 1);
    if len(found) > 0 {
        return "refused: group ${found[0].g} is denied ${action} on ${found[0].o}";
    }
    return "refused: no grant gives ${action} on ${object} to ${who}";
}

// (d) the rights that `who` would gain if `grp` were added to their memberships. Changes nothing.
pub fn gained(who: text, grp: text) {
    let before = acl(sql { select who, of_group from member }).permit;
    let after = acl(sql { select who, of_group from member union all select $who, $grp }).permit;
    return rows(sql select a as action, i as object from $after where w = $who
        except
        select a, i from $before where w = $who);
}
```

## 3. A machine watched

```
module machine;
use service diagnosis;
use service spares;
use service pager;

const minute = interval("1 minute");
const ack_wait = interval("10 minutes");

actor watch {
    event reading(temp: float, vib: float);
    event set_machine(name: text, model: text);
    event acked();
    event cause_found(id: timestamptz, cause: text);
    event parts_found(id: timestamptz, parts: boolean);
    event settled(id: timestamptz);
    event ticket_written(id: timestamptz, tid: bigint);

    state info(machine: text, model: text);
    state readings(n: int, temp: float, vib: float);
    state hot(since: timestamptz);
    state alarm(id: timestamptz);
    state answer(id: timestamptz, cause: text?, parts: boolean?, cause_done: boolean, parts_done: boolean);
    timer check(at: timestamptz, since: timestamptz);
    timer ack_due(at: timestamptz, id: timestamptz);

    on set_machine(name, model) {
        sql delete from info;
        sql insert into info values ($name, $model);
    }

    on reading(temp, vib) {
        let n = value(sql select coalesce(max(n), 0) + 1 from readings);
        sql insert into readings values ($n, $temp, $vib);
        sql delete from readings where n <= $n - 20;
    }

    // GUESS: a timer can head an `on`, as an event does
    on check(at, since) {
        if exists(sql select 1 from hot where since = $since) and not exists(sql select 1 from alarm) {
            let last = rows(sql select temp, vib from readings order by n desc limit 20);
            let who = row(sql select machine, model from info);
            sql insert into alarm values ($since);
            sql insert into answer values ($since, null, null, false, false);
            do find_cause(since, last);
            do check_parts(since, who.model);
        }
    }

    // GUESS: a handler may send to its own actor, and the message is handled in a later step
    on cause_found(id, cause) {
        sql update answer set cause = $cause, cause_done = true where id = $id;
        send self.settled(id);
    }
    on parts_found(id, parts) {
        sql update answer set parts = $parts, parts_done = true where id = $id;
        send self.settled(id);
    }
    // GUESS: a dotted event name heads an `on`, as it does in a rule body
    on find_cause.failed(id, why) {
        sql update answer set cause_done = true where id = $id;
        send self.settled(id);
    }
    on check_parts.failed(id, why) {
        sql update answer set parts_done = true where id = $id;
        send self.settled(id);
    }
    on settled(id) {
        if exists(sql select 1 from answer where id = $id and cause_done and parts_done) {
            let a = row(sql select cause, parts from answer where id = $id);
            let m = row(sql select machine from info);
            sql delete from answer where id = $id;
            do write_ticket(id, m.machine, a.cause, a.parts);
        }
    }
    on ticket_written(id, tid) {
        do page_duty(id, tid);
    }

    rules {
        -hot(s) :- reading(t, _), t <= 90, hot(s).
        +hot(at) :- reading(t, _), t > 90, now(at), !hot(_).
        +check(at + $minute, s) :- +hot(s), now(at).
        // GUESS: a handler's writes to alarm are seen by these rules in the same step
        +ack_due(at + $ack_wait, s) :- check(_, s), alarm(s), now(at).
        -alarm(s) :- acked(), alarm(s).
        page_head(s) :- ack_due(_, s), alarm(s).
    }

    do find_cause(id: timestamptz, last: [any]) retry 3 {
        let r = diagnosis.cause(@{readings: $last});
        send self.cause_found(id, r.cause);
    }
    do check_parts(id: timestamptz, model: text) retry 3 {
        let r = spares.check(@{model: $model});
        send self.parts_found(id, r.in_stock);
    }
    do write_ticket(id: timestamptz, machine: text, cause: text?, parts: boolean?) retry 3 {
        let tid = value(sql insert into tickets (machine, cause, parts, at)
            values ($machine, $cause, $parts, $id) returning id);
        send self.ticket_written(id, tid);
    }
    do page_duty(id: timestamptz, tid: bigint) once {
        pager.send(@{to: "duty", body: "ticket ${tid} for the alarm of ${id}"});
    }
    do page_head(id: timestamptz) once {
        pager.send(@{to: "head", body: "alarm ${id} is not acknowledged"});
    }

    // GUESS: a `fn` in an actor can be asked from outside without `pub`
    fn average_temp() {
        return value(sql select avg(temp) from readings);
    }
}

pub fn open_watch(name: text, model: text) {
    let w = watch.new();
    send w.set_machine(name, model);
    return w;
}

// GUESS: an actor value is typed `actor`, and `ask` is allowed in a function outside steps
pub fn average_of(w: actor) {
    return ask w.average_temp();
}
```

## Notes

### 1. Silent, ambiguous or contradictory

- **Schema and missing fields.** The description says `note: text?` "may be null" and that `d.note?` "gives null instead" of an error, but it does not say whether a `T?` field may be absent from the document. I assumed it may. Program 1 depends on this for `filters`.
- **Unknown fields in a schema check.** `d as Item` "checks and gives the document, or fails with the path of what does not fit". It does not say whether an extra field fails. I assumed it does, and that the message names the field. The task requires the message to name it, so I relied on the path text. Program 1 does not catch it and rewrap it.
- **No way to read a document's keys.** The description has no `keys()` or iteration over fields. Program 1 uses a schema for this, not a loop.
- **Table names from text.** `table(name)` is listed as a FROM relation. Nothing says how a name from a text becomes an identifier in `create table`, `insert into` or `from`. `${ident(target)}` in program 1 is my invention. The description says `${expr}` is always a value, never text, so this clashes with its own rule.
- **Arrays in SQL.** `$f.skus` is an array of text. The description does not say an array is a value that `= any(...)` accepts.
- **Service answer shapes.** The task says `diagnosis` "answers a cause" and `spares` "answers whether parts are in stock". Program 3 assumes `r.cause` and `r.in_stock`. Nothing in the description names those fields.
- **Actor visibility.** Nothing says whether `actor` takes `pub` or whether an outside caller can reach a `fn` in an actor without `pub`. The description's `clerk` example has `fn debt()` without `pub` and does not show an outside call to it. Program 3 uses `watch.new()` with no arguments, and the description does not say whether `new` takes arguments. Program 3 also passes the machine name and model by an event `set_machine`, because the task gives no way to start the actor with them.
- **Dotted events in `on`.** Rules use `mail.failed(x, why)` and `mail.unknown(x)`. The description does not say that `on mail.failed(...) { }` is allowed. Program 3 uses it.
- **Timers in `on`.** A timer "is there for one step like an event". This does not say a handler can take it. Program 3 writes `on check(at, since)`.
- **`send self` from a handler.** The description shows `send self.sent(x)` only in an action. Program 3 sends `self.settled` from a handler to continue the work in a later step. The description does not say when such a message is handled or whether it counts as the same step.
- **Handler writes seen by rules.** "Changes made by rules are seen by rules after the next `.phase name`, or in the next step." It does not say whether a handler's writes are seen by the rules of the same step. Program 3's `+ack_due(...) :- check(_, s), alarm(s), now(at).` assumes they are.
- **`now()` in two senses.** `now()` is a base function, and `now(t)` in a rule is the step's time. Program 3 does not use `now()` in a handler, but the description does not say what `now()` returns inside a step.
- **Null in text.** `"... ${cause}"` with a null cause is not described. Program 3's pager message for a ticket with no cause will show whatever the runtime does with null.
- **`retry` and duplicates.** `write_ticket` inserts a row and then sends an event. A crash between the two makes `retry` insert the row again. The description gives `key: ${action.id}` as a pattern for services only. A SQL insert has no such key. Program 3 accepts the risk.
- **Retry on a service error.** The description says a `retry` runs again after a crash. It does not say whether a service error that the action does not catch counts as a crash and triggers a retry, or whether `.failed` follows it. Program 3 assumes it is retried and then `.failed` follows.
- **Opening an alarm.** The description says rules can start actions but only if the rule has something momentary in its body. The readings the diagnosis needs are rows of a state, and a rule cannot read a state in a way that makes an array. Program 3 opens the alarm in a handler to pass the last 20 readings, which is a choice of mine.
- **Which rule may order `page_head`.** The description says that a rule ordering an action needs a momentary body item. `ack_due(_, s)` is a timer, so I assumed that counts.

### 2. Wanted and could not write, or was awkward

- **Program 1, a field-level error.** I wanted a try/catch around the `as Filters` cast that names the bad field in my own words. Without a way to list a document's keys, I could only rely on the runtime message.
- **Program 1, table name.** The task says the caller names the table. I could not write the DDL and the insert with that name in a way the description allows.
- **Program 2, rule arguments.** Passing four tables into `access` is possible, but the arguments are positional queries and their column names are invisible in the calls. The column names `grp, action, object` and `outer_object, inner_object` must line up with the rule's variables by position only. A typo in a column order would compile and be wrong.
- **Program 2, the proposed membership.** The description has no value type for "a hypothetical membership table". I wrote it as `sql { select who, of_group from member union all select $who, $grp }` and assumed a query can be built from values this way.
- **Program 3, the 20 readings.** The diagnosis needs an array of the last 20 readings. Rules cannot build arrays, and actions cannot read state. So the array has to come from a handler or a `check` timer handler. The rule-driven design the description suggests did not fit this task.
- **Program 3, "not the sum of two minutes".** The services run side by side because both are ordered in the same step. The description says this, so it was easy to write. I did not need a timer for it.
- **Program 3, "if one does not answer in the end".** The description gives no timeout syntax for a service. I used the `.failed` events and assumed the run stops retrying after the retry count.
- **Program 3, the open alarm.** I wanted the open alarm to end when a ticket is written, or when it is acknowledged, whichever comes first. The task does not say which. I chose acknowledgement only, so the alarm stays open even after the ticket is written.
- **Program 2, `covers` and the empty-object case.** I wanted to write "a right on an object covers the object itself" without a separate `node` relation. Rules have no way here to say an object exists in the database, so I derived it from the four tables.

### 3. First written another way, then corrected

- **`cat` in a function.** My first draft of program 2's `explain` built the reason with `cat("refused: ", ...)`. `cat` is listed for rules only, and functions use `||` and `"${...}"`. I wrote the reason as a text with `${}`.
- **`$` in rules and handlers.** In rules and handlers I first wrote `$who`-style variables, out of habit from SQL. The description says `$name` is for documents, SQL and text, and rules use the bare name. I wrote `reading(t, _)` with no `$`.
- **`!` against `not`.** I first wrote `if !exists(...)` in the handler of program 3, out of habit from the rule syntax. The description lists `and or not` as the operators in functions and gives `!p(x)` for negation only in rules. I wrote `not exists`.
- **An action named like a service.** I first named the action `diagnosis`, the same as the service `use service diagnosis;`. Both would share the name in the module. I renamed the action `find_cause`. The description does not say whether these names share a namespace, so this may have been needless.
- **A `$` for a variable in the action's arguments.** I wrote `do find_cause(since, $last)` first. In a `do` the arguments are plain names, as in `do mail(x);`. I wrote `do find_cause(since, last);`.
- **`state open`.** My first draft called the alarm state `open`. I renamed it to `alarm` because `open` is a common SQL word, and the description does not say whether a state name may be one.
