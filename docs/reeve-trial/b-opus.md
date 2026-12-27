# Three programs in Reeve

## 1. Sales report

```
module sales_report;

// Every filter may be missing. The days are whole days, both included.
// `least` is the least amount (qty * price) of one row.
schema Filters {
    region: text?,
    skus: [text]?,
    first: date?,
    last: date?,
    least: numeric?
}

// The sales that fit. The filters are checked here, the tables are read when the result is used.
pub fn matching(filters: any) {
    let f = filters as Filters;   // GUESS: `as` refuses a field that the schema does not have, and names it
    return sql select s.id, s.shop, s.sku, s.qty, s.price, s.at
        from sales s
        where ($f.region is null or s.shop in (select h.id from shops h where h.region = $f.region))
          and ($f.skus is null or s.sku = any($f.skus))
          and ($f.first is null or s.at >= $f.first::date)
          and ($f.last is null or s.at < $f.last::date + 1)
          and ($f.least is null or s.qty * s.price >= $f.least);
}

// @{total, count, best: @[@{name, total}, ..]}, at most three shops in `best`.
pub fn report(filters: any) {
    let fit = matching(filters);
    // The sales are read once; what follows works on one row a shop.
    let by_shop = keep(sql select s.shop, sum(s.qty * s.price) as total, count(*) as n
        from $fit s group by s.shop);   // GUESS: what keep() gives can stand in FROM like any relation
    let whole = row(sql select coalesce(sum(b.total), 0) as total, coalesce(sum(b.n), 0)::bigint as n
        from $by_shop b);
    let best = rows(sql select coalesce(h.name, 'shop ' || b.shop) as name, b.total
        from $by_shop b left join shops h on h.id = b.shop
        order by b.total desc nulls last, b.shop
        limit 3);
    return @{total: ${whole.total}, count: ${whole.n}, best: $best};
}

// Writes the totals by shop and day into the table `name`, making it if it is not there.
// A shop and day that the table has already gets the new total. Gives the number of rows written.
pub fn write_totals(filters: any, name: text) {
    let fit = matching(filters);
    let target = table(name);
    sql create table if not exists $target (   // GUESS: table(name) can stand where a statement names its table
        shop int, day date, total numeric not null, primary key (shop, day));
    let written = sql insert into $target (shop, day, total)   // GUESS: the same, in INSERT
        select s.shop, s.at::date, sum(s.qty * s.price)
        from $fit s
        group by s.shop, s.at::date
        on conflict (shop, day) do update set total = excluded.total;
    return written;
}

test "filters, the report and the totals by day" {
    // A region of the test's own, so that rows already in the tables do not matter.
    sql {
        insert into shops (id, name, region) values
            (-1, 'Harbour', 'test north'), (-2, 'Station', 'test north'), (-3, 'Hill', 'test south');
        insert into sales (id, shop, sku, qty, price, at) values
            (-1, -1, 'A', 2, 10, '2026-03-01 09:00'),
            (-2, -1, 'B', 1,  5, '2026-03-01 17:00'),
            (-3, -2, 'A', 3, 10, '2026-03-02 23:59'),
            (-4, -2, 'A', 1,  1, '2026-03-02 12:00'),
            (-5, -2, 'C', 1, 70, '2026-03-02 12:00'),
            (-6, -3, 'A', 9, 10, '2026-03-02 12:00'),
            (-7, -1, 'A', 1, 50, '2026-03-03 00:00');
    }
    let filters = @{
        region: "test north",
        skus: @["A", "B"],
        first: ${"2026-03-01" as date},
        last: ${"2026-03-02" as date},
        least: 5
    };

    assert(count(matching(filters)) == 3, "three sales fit");
    assert(count(matching(@{region: "test north"})) == 6, "missing filters do not filter");

    let r = report(filters);
    assert(r.total == 55 and r.count == 3, "the total and the number of rows");
    assert(len(r.best) == 2, "two shops sold something");
    assert(r.best[0].name == "Station" and r.best[0].total == 30, "the best shop is first");

    let none = report(@{region: "test nowhere"});
    assert(none.total == 0 and none.count == 0 and len(none.best) == 0, "nothing fits");

    assert(write_totals(filters, "test_totals_by_day") == 2, "two rows, one a shop and day");
    assert(write_totals(filters, "test_totals_by_day") == 2, "a second run writes the same rows");
    let written = table("test_totals_by_day");
    assert(value(sql select sum(total) from $written) == 55, "the second run did not double them");

    let e = error_of(fn() { matching(@{regoin: "test north"}); });
    assert(e != null, "an unknown filter is an error");
    assert(value(sql select $e.message like '%regoin%'), "the error names the filter");
}
```

## 2. Who may do what

```
module access;

// (a) `nests` is the table `contains`: the first object has the second in it.
pub rules rights(member: relation, grants: relation, denies: relation, nests: relation) {
    // Whose member somebody is, at any depth.
    belongs(who, grp) :- member(who, grp).
    belongs(who, grp) :- belongs(who, g), member(g, grp).

    // What an object covers: all that is in it, at any depth, and itself.
    covers(whole, part) :- nests(whole, part).
    covers(whole, part) :- covers(whole, o), nests(o, part).
    covers(o, o) :- grants(_, _, o).
    covers(o, o) :- denies(_, _, o).

    granted(who, action, object) :- belongs(who, g), grants(g, action, o), covers(o, object).

    // `grp` and `source` say whose denial it is, and on which object it was put.
    denied(who, action, object, grp, source) :-
        belongs(who, grp), denies(grp, action, source), covers(source, object).

    allowed(who, action, object) :- granted(who, action, object), !denied(who, action, object, _, _).
}

// The rights that follow from these memberships and from the other tables as they are.
fn rights_of(members: relation) {
    return rights(members,   // GUESS: the result of a rules call can be returned and its relations taken later
        sql { select grp, action, object from grants },
        sql { select grp, action, object from denies },
        sql { select outer_object, inner_object from contains });
}

// (b)
pub fn may(who: text, action: text, object: text) {
    let allowed = rights_of(sql select who, of_group from member).allowed;
    return exists(sql select 1 from $allowed r
        where r.who = $who and r.action = $action and r.object = $object);
}

// (c) Why `who` may not do it, in words; null when it is allowed.
pub fn why_not(who: text, action: text, object: text) {
    let r = rights_of(sql select who, of_group from member);
    let granted = r.granted;
    let denied = r.denied;

    let has_grant = exists(sql select 1 from $granted g
        where g.who = $who and g.action = $action and g.object = $object);
    let denials = value(sql select
            string_agg('the denial of group ' || d.grp || ' on ' || d.source, ', ' order by d.grp, d.source)
        from $denied d
        where d.who = $who and d.action = $action and d.object = $object);

    if has_grant and denials == null { return null; }
    let refusal = "${who} may not ${action} ${object}: ";
    if denials == null { return refusal || "there is no grant"; }
    if has_grant { return refusal || denials; }
    return refusal || denials || "; there is no grant either";
}

// (d) The rights that there would be if `who` were a member of `of_group` too, and that there are not now:
// @[@{who, action, object}, ..]. `who` may be a group: then the rights of its members are here as well.
pub fn gained(who: text, of_group: text) {
    let before = rights_of(sql select who, of_group from member).allowed;
    let after = rights_of(sql
        select who, of_group from member
        union
        select $who::text, $of_group::text).allowed;
    return rows(sql
        select who, action, object from $after
        except
        select who, action, object from $before
        order by who, action, object);
}

test "grants go down, a denial wins, a proposal changes nothing" {
    sql {
        insert into member values ('t_ann', 't_editors'), ('t_editors', 't_staff');
        insert into grants values ('t_staff', 'read', 't_library');
        insert into denies values ('t_interns', 'read', 't_cellar');
        insert into contains values ('t_library', 't_cellar'), ('t_cellar', 't_box');
    }
    assert(may("t_ann", "read", "t_box"), "a group in a group, an object in an object");
    assert(not may("t_ann", "write", "t_box"), "another action");
    assert(why_not("t_ann", "read", "t_box") == null, "nothing to explain");
    assert(why_not("t_bob", "read", "t_box") == "t_bob may not read t_box: there is no grant");

    let new = gained("t_bob", "t_editors");
    assert(len(new) == 3, "the library, the cellar and the box");
    assert(new[0].who == "t_bob" and new[0].object == "t_box");
    assert(not may("t_bob", "read", "t_box"), "nothing was changed");
    assert(len(gained("t_ann", "t_interns")) == 0, "a group with denials only gives nothing");

    sql insert into member values ('t_ann', 't_interns');
    assert(may("t_ann", "read", "t_library"), "a denial goes down, not up");
    assert(not may("t_ann", "read", "t_box"), "the denial wins");
    assert(why_not("t_ann", "read", "t_box")
        == "t_ann may not read t_box: the denial of group t_interns on t_cellar");
}
```

## 3. A machine watched

```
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

actor watcher {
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
```

## Notes

### 1. Silent, ambiguous or contradictory

Program 1.

- `d as Filters` with a field the schema does not have. The text says it "fails with the path of what does not fit". For `match` it says that unnamed fields need `..`, for a schema it says nothing. I assumed that a schema is closed and that the error's message has the field's name. The test checks this. If it is wrong, the program needs a loop over `sql select k from jsonb_object_keys($filters) k`.
- A `T?` field that is missing. "A missing field is an error", but program 1 of the description reads `$o.note` from a document without `note`. I assumed that `as` fills in null, so `$f.region is null` works.
- Whether `as` converts (a text into a `date`, as the import example seems to need) or only checks. I wrote `$f.first::date`, which is right in both cases.
- `table(name)` outside FROM. `sql create table if not exists $target (..)` and `sql insert into $target ..` are guesses. "In FROM `$x` is a relation" says nothing about other places, and "values, never text" can be read as forbidding them. It is also open whether `table(name)` fails at once when the table is not there yet, which here is the normal case.
- When `$x` in a query is read: where the query is written, or when it runs. "It reads the tables when it is used" covers tables only. I assumed that values are taken where it is written, and wrote no code that depends on it.
- What `keep(q)` returns, a relation or an array. Both may stand in FROM, so `from $by_shop` works either way.
- Whether two uses of one query in a function see the same data (the isolation level). I kept the totals by shop once and computed the rest from them.
- The number of rows of `insert .. on conflict do update`. I assumed PostgreSQL's: inserted and updated rows together.
- The type of the literals `5` and `10.50` where a `numeric` is wanted. I assumed that numbers convert.

From the task itself: "a least amount for a row" is `qty * price`; days are taken in the session's time zone; a rerun of `write_totals` replaces the total of the same shop and day, and leaves rows of other days in the table.

Program 2.

- Whether the result of a rules call is a value that can be returned: `return rights(..)`, later `r.granted`. Only `routes(..).reach` is shown.
- How the columns of a passed relation meet the parameter's columns. "Arguments go by position" may speak about the arguments only. I list the columns in the order the rules use them.
- Whether `exists(sql select 1 from $allowed r where r.who = $who ..)` computes the rights of everybody first. Nothing is said about cost. With many members this decides whether the program is usable.
- Scalar parameters of `rules`. "`$name` and `${expr}` are the program's values" could mean that `rules rights(.., who: text)` with `$who` in a body is allowed. I did not use it.
- "A null in it is an error". The four tables may hold nulls. I left the error in, because a denial with a null should stop the answer.
- Built-in names of Soufflé. `contains` is a built-in there, so I named the parameter `nests`. The description does not list reserved words.
- From the task: a denial on an object goes down to what is in it, like a grant. A denial on an inner object does not touch the outer one. `gained` also lists groups as `who`, since the tables do not tell a group from a person.

Program 3.

- An actor's parameters. `clerk.new()` is shown without arguments, so the machine's name and model come by a first message, `set_up`, and `reading` is rejected before it.
- `now()` in a handler. `now(t)` is defined for rules only.
- Whether rules see in the same step what a handler has written, and whether `+open(n)` holds for such a row. "Handlers run before the rules" suggests yes. `overdue` depends on it.
- Whether a handler can write a timer (`sql insert into overdue ..`). "Reads and writes the states by SQL" does not name timers, so timers are set in rules.
- Whether `on` can take a timer or `diagnose.failed(..)`. The examples use both in rules only, so I did too.
- `+s` and `-s` in a body are defined for states ("the row has just come"), but program 4 uses `+danger(_)` where `danger` is a derived relation. I use them on states only.
- Whether `-waits(n, _)` in the phase `conclude` sees a row taken out in the phase `answers`. I assumed yes.
- "A rule that orders an action needs something momentary in its body". `file(n) :- ready(n).` has it at one remove, as in `speak(..) :- refused(_, w)` of program 4.
- What `retry 3` counts (tries, or tries after the first), the pause between them, and whether an error from a service is retried like a crash. "After a crash in the middle a `retry` runs again" and "`failed` when it failed for good" do not settle it. With a minute a try, 5 minutes for `overdue` covers four tries without pauses.
- A time limit for an action or a service call. None is described, so a service that hangs would hold the ticket for ever. The timer `overdue` is there for that.
- Whether the end of an action is recorded in one transaction with its SQL. I assumed not, and made `file` safe to repeat.
- The names of a service's methods and the fields of its answers: `diagnosis.ask`, `a.cause`, `spares.ask`, `a.in_stock`, `pager.send`.
- "Steps have no access to the database's tables", while a handler's `sql` looks like any other. What happens when a state and a table share a name is not said; I assumed that in a step and in an actor's `fn` the name means the state, and in an action the table.
- The type of an event's parameter that may be null (`cause: text?`). I avoided needing it.
- Whether `ask self.findings(n)` in an action may run while messages wait in the queue, or takes its turn behind them.

From the task: the alarm is open until somebody acknowledges it, also after the head was paged. One hot spell gives one alarm. Thirty seconds without a reading are a break. The 10 minutes run from the order of the first page.

### 2. Wanted and could not, or awkward

- Null in rules. The ticket needs `cause` or null, and a rule has no way to say "this value or null". I pass only the number, `file(n)`, and the action asks for the rest with `row(ask self.findings(n))`, where a left join gives the nulls. The states then have to be kept for some alarms after the end, hence `alarms_kept`.
- Cancelling an action by a part of its arguments. At `overdue` I wanted `-diagnose(n, _) :- overdue(_, n).` The head needs all arguments, and the second is an array of 20 readings. I left the action running and ignore its late answer.
- A helper that writes. `fn` in an actor only reads, so the start of an alarm stays nested three deep in `on reading`.
- Splitting one matter between a handler and rules. The window of 20 readings is easy in SQL, the timers go only in rules, so an alarm starts in a handler and goes on in rules. A reader has to know both.
- Actor arguments, `watcher.new(name, model)`, would remove `set_up`, a state's empty case and a `reject`.
- A timeout on an action, for example `do diagnose(..) retry 3 within interval("5 minutes")`, would remove the timer `overdue` and its two rules.
- `once` for the head. The task's "once" and a page that must arrive pull apart: `once` may lose the page in a crash. I chose `once` and put `page_head.unknown` into the public state `trouble`.
- A test for program 3. The description does not say how a test moves the time, takes the place of a service, or lets an actor run its queue before the rollback. I wrote none.
- A text function for "contains". The test uses `value(sql select $e.message like '%regoin%')`.
- The same query for current memberships stands three times in program 2. A `const` with a query might do, but nothing says so.

### 3. Written first out of habit, then corrected

- `return @{total: $whole.total, ..}`. `$x.field` is described for SQL; in a document literal it is `$name` or `${..}`, so it became `${whole.total}`.
- A query built in steps, as with a query builder: `if f.region != null { q = sql select * from $q where region = $f.region; }`. It is not said when `$q` is read, and the query could end up naming itself. It became one query with `$f.region is null or ..`.
- `if last == null or last.at < t - silence`, counting on `or` to stop early. SQL's `or` does not promise that. It became `exists(sql select 1 from recent where at >= ${t - silence})`.
- `denied(who, action, object, grp, object) :- ..` as the first head for a denial on the object itself. The columns take their names from the first head, so two would be called `object`. The reflexive case moved into `covers`.
- `covers(o, o) :- grants(_, _, o).` as the first rule of `covers`, wrong for the same reason. The rule over `nests` now stands first.
- `from $r.granted g`. In SQL `$x.field` is a value, and a relation in FROM is shown only as `$x`, so there is `let granted = r.granted;` before it.
- `rights(sql select who, of_group from member, sql select ..)`. As one of several arguments a query needs braces: `sql { .. }`.
- `await`-like code for the two services in one action, one call after the other. It would take the sum of both times. It became two actions and the state `waits`.
- `do file(n, cause, parts)` from a rule, with null for what is missing. See the first item of part 2.
- `insert into tickets .. returning id` and then the page in the same action. A retry after the page would have repeated the page, so the ticket and the page are two actions, and the message has the alarm's number where I wanted the ticket's.
