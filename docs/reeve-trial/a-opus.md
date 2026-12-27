# Three programs in Reeve

## 1. Moving stock

```
module stock_moves;

schema Item     { sku: text, qty: int }
schema Transfer { src: text, dst: text, items: [Item], remark: text? }

// Moves all items of the document or none. The table `moves` has no column for
// the remark: it is checked and goes no further.
pub fn transfer(msg: any) {
    let m = msg as Transfer;
    if m.src == m.dst {
        fail("bad_transfer", "source and destination are the same", @{warehouse: ${m.src}});
    }
    let bad = @[i for i in m.items if i.qty <= 0];
    if len(bad) > 0 {
        fail("bad_transfer", "a quantity must be positive", @{items: $bad});
    }

    // A sku may stand in several items: one row a sku from here on.
    let wanted = sql select sku, sum(qty)::int as qty from $m.items group by sku;

    // The rows of both sides are locked in one order, so that two transfers
    // in opposite directions do not block each other.
    // GUESS: FOR UPDATE is supported, and rows(..) may stand as a statement to run a query for its locks
    rows(sql select sku from stock
        where warehouse in ($m.src, $m.dst) and sku in (select sku from $wanted)
        order by warehouse, sku for update);

    let short = rows(sql select w.sku, coalesce(s.qty, 0) as there, w.qty as wanted
        from $wanted w left join stock s on s.warehouse = $m.src and s.sku = w.sku
        where coalesce(s.qty, 0) < w.qty
        order by w.sku);
    if len(short) > 0 {
        fail("too_little", "${m.src} has too little of ${len(short)} sku", @{src: ${m.src}, short: $short});
    }

    sql update stock s set qty = s.qty - w.qty
        from $wanted w where s.warehouse = $m.src and s.sku = w.sku;
    sql insert into stock (warehouse, sku, qty)
        select $m.dst, sku, qty from $wanted order by sku
        on conflict (warehouse, sku) do update set qty = stock.qty + excluded.qty;
    let ids = @[r.id for r in rows(sql insert into moves (src, dst, sku, qty, at)
        select $m.src, $m.dst, sku, qty, now() from $wanted order by sku
        returning id)];
    let moved = value(sql select coalesce(sum(qty), 0)::int from $wanted);
    return @{ids: $ids, moved: $moved};
}

fn attempt(msg: any) {
    try {
        let r = transfer(msg);
        return @{ok: true, ids: ${r.ids}, moved: ${r.moved}};   // GUESS: return inside try leaves the function and keeps what was written
    } catch e {
        return @{ok: false, kind: ${e.kind}, why: ${e.message}, data: ${e.data}};
    }
}

// One result for each document, in the order of the list.
pub fn transfer_each(list: [any]) {
    return @[attempt(d) for d in list];   // GUESS: a comprehension may call a function that writes, and goes in order
}

test "a transfer moves everything, or names every sku there is too little of" {
    sql insert into stock (warehouse, sku, qty) values ('test-a', 'A1', 5), ('test-a', 'B1', 1);

    let e = error_of(fn() {
        transfer(@{src: "test-a", dst: "test-b",
                   items: @[@{sku: "A1", qty: 2}, @{sku: "B1", qty: 3}, @{sku: "C1", qty: 1}]});
    });
    assert(e.kind == "too_little");
    // GUESS: == compares documents and arrays by content
    assert(e.data.short == @[@{sku: "B1", there: 1, wanted: 3}, @{sku: "C1", there: 0, wanted: 1}],
           "every short sku is named");
    assert(not exists(sql select 1 from stock where warehouse = 'test-b'), "nothing has moved");

    let r = transfer(@{src: "test-a", dst: "test-b", remark: "by van",
                       items: @[@{sku: "A1", qty: 2}, @{sku: "B1", qty: 1}, @{sku: "A1", qty: 1}]});
    assert(r.moved == 4);
    assert(count(sql select 1 from moves where src = 'test-a' and dst = 'test-b') == len(r.ids));
    assert(value(sql select qty from stock where warehouse = 'test-a' and sku = 'A1') == 2);
    assert(value(sql select qty from stock where warehouse = 'test-b' and sku = 'A1') == 3);
}

test "a transfer that fails does not stop the others" {
    sql insert into stock (warehouse, sku, qty) values ('test-a', 'A1', 5);
    let r = transfer_each(@[
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 2}]},
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 9}]},
        @{src: "test-a"},
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 3}]}
    ]);
    assert(@[x.ok for x in r] == @[true, false, false, true]);
    assert(r[1].kind == "too_little");
    assert(r[1].data.short[0].there == 3);
    assert(value(sql select qty from stock where warehouse = 'test-b' and sku = 'A1') == 5);
}
```

## 2. Parts

```
module parts;

// (a) The latest row of each part, of any relation with the columns `part` and `at`.
pub fn latest(t: relation) {
    return sql select distinct on (part) * from $t order by part, at desc nulls last;
}

// (b) What the wanted wholes contain at any depth. A cycle in the data does no harm.
pub rules inside(wanted: relation, piece: relation) {
    has(whole, part) :- wanted(whole), piece(whole, part).
    has(whole, part) :- has(whole, middle), piece(middle, part).
}

// (b) for one whole: a relation with the column `part`.
pub fn parts_of(whole: text) {
    let has = inside(sql { select $whole as whole }, sql { select whole, part from part_of }).has;
    return sql select part from $has;
}

// (c)
pub fn unpriced(wholes: [text]) {
    return unpriced_in("part_of", wholes);
}

// (d) `name` is a table of the form of `part_of`.
pub fn unpriced_in(name: text, wholes: [text]) {
    let pieces = table(name);
    // GUESS: an array of texts is a text[] in SQL, so unnest takes it
    let has = inside(sql { select w as whole from unnest($wholes::text[]) as w },
                     sql { select whole, part from $pieces }).has;
    let price = latest(table("prices"));
    // GUESS: a text[] column comes back as an array in the document
    return rows(sql select h.whole, array_agg(h.part order by h.part) as missing
        from $has h
        where not exists (select 1 from $price p where p.part = h.part and p.price is not null)
        group by h.whole
        order by h.whole);
}

test "the latest row of each part counts" {
    let t = @[@{part: "a", price: 1, at: ${now() - interval("1 day")}},
              @{part: "a", price: 2, at: ${now()}},
              @{part: "b", price: 3, at: ${now()}}];
    let l = latest(sql select * from $t);
    assert(count(l) == 2);
    assert(value(sql select price from $l where part = 'a') == 2);
}

test "parts without a price are found at any depth, in any table" {
    sql {
        insert into part_of (whole, part, n) values
            ('test-bike', 'test-wheel', 2), ('test-wheel', 'test-spoke', 32), ('test-lamp', 'test-bulb', 1);
        insert into prices (part, price, at) values ('test-wheel', 40, now()), ('test-bulb', 2, now());
        create table test_part_of (whole text, part text, n int);
        insert into test_part_of values ('test-cart', 'test-axle', 1);
    }
    assert(count(parts_of("test-bike")) == 2);
    assert(unpriced(@["test-bike", "test-lamp"]) == @[@{whole: "test-bike", missing: @["test-spoke"]}]);
    assert(unpriced_in("test_part_of", @["test-cart"]) == @[@{whole: "test-cart", missing: @["test-axle"]}]);
}
```

## 3. Library

```
module lending;
use service mail;
use service cashier;

const term   = interval("14 days");
const notice = interval("2 days");
const week   = interval("7 days");
const fee    = 0.50;                      // for each day late
const staff  = "desk@library.example";    // who is told when a fee is in doubt

// One instance is one library. A book is one copy. What is lent now:
// select book, reader, due from lending.library_lent where actor = ..
actor library {
    event wanted(book: text, reader: int);
    event returned(book: text);

    pub state lent(book: text, reader: int, due: timestamptz);
    state waiting(book: text, reader: int, since: timestamptz);
    pub state untold(reader: int, book: text, what: text);    // the staff's mail did not go out

    // `due` tells the loans of one book apart: a timer of an earlier loan finds
    // no row in `lent` and does nothing.
    timer remind(at: timestamptz, book: text, due: timestamptz);

    on wanted(book, reader) {
        if exists(sql select 1 from lent where book = $book and reader = $reader) {
            reject("reader ${reader} has the book ${book} already");
        }
    }

    on returned(book) {
        // Days are calendar days: a book that comes back on its last day is not late.
        // GUESS: now() in the SQL of a step is the step's time, as now(t) in rules
        let loan = row(sql select reader, due, now()::date - due::date as days
            from lent where book = $book);
        if loan == null { reject("the book ${book} is not lent"); }
        sql delete from lent where book = $book;
        if loan.days > 0 { do charge(loan.reader, book, loan.due, fee * loan.days); }

        let first = row(sql select reader from waiting where book = $book order by since, reader limit 1);
        if first != null {
            sql delete from waiting where book = $book and reader = $first.reader;
            do letter(first.reader, book, "The book you wait for is there.");
        }
    }

    rules {
        .phase lending
        +lent(b, r, t + $term) :- wanted(b, r), !lent(b, _, _), now(t).
        -waiting(b, r, s) :- wanted(b, r), !lent(b, _, _), waiting(b, r, s).
        +waiting(b, r, t) :- wanted(b, r), lent(b, _, _), !waiting(b, r, _), now(t).

        .phase reminding
        +remind(d - $notice, b, d) :- +lent(b, _, d).

        // GUESS: < and >= compare timestamps in a rule
        letter(r, b, "The book has to be back within two days.") :-
            remind(_, b, d), lent(b, r, d), now(t), t < d.
        +remind(d, b, d) :- remind(_, b, d), lent(b, _, d), now(t), t < d.

        letter(r, b, "The time for the book is over. Please bring it back.") :-
            remind(_, b, d), lent(b, r, d), now(t), t >= d.
        +remind(t + $week, b, d) :- remind(_, b, d), lent(b, _, d), now(t), t >= d.

        .phase trouble
        tell_staff(r, b, cat("It is not known whether this fee was charged: ", to_string(a))) :-
            charge.unknown(r, b, _, a).
        tell_staff(r, b, cat("Charging failed, please check this fee: ", to_string(a))) :-
            charge.failed(r, b, _, a, _).
        tell_staff(r, b, cat("This letter to the reader did not go out: ", w)) :-
            letter.failed(r, b, w, _).
        +untold(r, b, w) :- tell_staff.failed(r, b, w, _).
    }

    do letter(reader: int, book: text, words: text) retry 3 {
        let address = value(sql select email from readers where id = $reader);   // GUESS: value() of no rows is null
        if address == null { fail("no_address", "reader ${reader} has no address", @{reader: $reader}); }
        mail.send(@{to: $address, body: "${book}: ${words}", key: ${action.id}});
    }

    // `once`: after a crash in the middle nobody knows, and `charge.unknown` comes.
    // `due` is there to make the charge of each loan a different one.
    do charge(reader: int, book: text, due: timestamptz, amount: numeric) once {
        cashier.charge(@{reader: $reader, amount: $amount, book: $book, key: ${action.id}});   // GUESS: the names of the call and its fields
    }

    do tell_staff(reader: int, book: text, what: text) retry 5 {
        mail.send(@{to: $staff, body: "Reader ${reader}, book ${book}. ${what}", key: ${action.id}});
    }
}

pub fn open_library() {
    return library.new();
}

// Lends the book, or puts the reader on the waiting list if it is lent.
pub fn lend(lib: actor, book: text, reader: int) {
    if not exists(sql select 1 from readers where id = $reader) {
        fail("no_reader", "there is no reader ${reader}", @{reader: $reader});
    }
    send lib.wanted(book, reader);
}

pub fn take_back(lib: actor, book: text) {
    send lib.returned(book);
}

test "a book is not lent to someone unknown" {
    let e = error_of(fn() { lend(library.new(), "Emma", -1); });
    assert(e.kind == "no_reader");
}
```

## Notes

### 1. Silent, ambiguous or contradictory places

**`$x.field` in a document literal.** The Documents section gives `$name` and `${..}`; only the SQL section gives `$x.field`. Example 3 writes `key: ${action.id}`, example 5 writes `$e.message` inside SQL. I assumed `$m.src` is not valid in a literal and wrote `@{src: ${m.src}, short: $short}`, but `$m.src` in SQL.

**Optional fields.** "A missing field is an error; `d.note?` gives null instead", yet example 1 reads `$o.note` after `as Order` where `note: text?` may be missing. Either `as` fills in a null or the example fails. My programs never read `remark`, so they do not depend on the answer. The text also does not say whether `as` allows fields that the schema does not name. I assumed nothing about it.

**`remark` has nowhere to go.** This is a gap in the task. `moves` has no such column, so `transfer` checks the remark and drops it.

**Locks and isolation.** Nothing is said about concurrent transactions. I assumed PostgreSQL's row locks and wrote `rows(sql select .. for update);`. If writers are serialized, the statement is superfluous.

**A query as a statement.** "It is not run where it is written", so a bare `sql select .. for update;` would do nothing. I assumed that `rows(..);` with its value thrown away is allowed.

**`return` inside `try`.** I assumed it leaves the function and keeps the writes: `try { let r = transfer(msg); return @{ok: true, ..}; }`.

**What `catch` catches.** The kinds of SQL errors, failed `as` checks and deadlocks are not given. `attempt` reports all of them as failures of one document.

**Comprehensions.** The bare `x` in `@[x * x for x in list]` contradicts "Inside a literal a variable is `$name`", since `@[..]` is a literal too. I followed the example: `@[attempt(d) for d in list]`. Whether the called function may write is not said.

**Equality.** `==` is described only for nulls. I assumed it compares documents by content in `e.data.short == @[@{sku: "B1", there: 1, wanted: 3}, ..]`. I do not know whether a `bigint` 3 equals an `int` 3 there, which is one reason for the `::int` casts.

**`error_of`.** It is not said that it undoes the writes of the function, as `try` does. My failing calls write nothing before they fail.

**Arrays in SQL.** In FROM `$x` is "a relation or an array of documents". An array of texts is not covered. Example 5 inserts `$p.tags` into a `text[]`, so I wrote `unnest($wholes::text[])`. The way back, `array_agg` into a document's array, is a guess too.

**An array as a relation argument.** It is not said whether `latest(t)` accepts an array of documents for `t: relation`. The test wraps it: `latest(sql select * from $t)`.

**`value(q)` without rows.** "One row, one column" could mean an error or null. I assumed null in `letter`. If it is an error, `letter` still fails, with another message.

**Handlers and rules in one step.** "Handlers run before the rules" does not say whether rules see the handler's changes, or whether `+s` in a rule fires for a row that a handler inserted. I kept each event's state changes on one side: `wanted` changes the state by rules, `returned` by its handler.

**Phases.** I assumed that `+lent(b, _, d)` in `.phase reminding` holds for a row put in by `.phase lending` of the same step, and that events and timers can be read in every phase.

**Timers.** It is not said whether a body atom `remind(..)` can match a timer that still waits, whether a timer can be deleted, or whether handlers can read and write timers. I let old timers run out and compare `due`: `remind(_, b, d), lent(b, r, d)`.

**The time in a step.** `now(t)` is given for rules. I assumed that `now()` in a handler's SQL is the same moment.

**`failed` and `unknown` for a `once` action.** `unknown` is described for a crash. A timeout of the cashier looks like an error, and probably gives `charge.failed`, though the fee may have been charged. So the staff is told in both cases, with "please check".

**Equal actions.** The third and the fourth weekly letter have equal arguments. Example 3 does the same, so I assumed that each order is a new action with its own `action.id`. If equal arguments mean one action, the later letters would be lost.

**What `reject` does for the sender.** `send` has no result, so I assumed that nobody outside sees `reject("reader .. has the book .. already")`.

**When `send` delivers.** I assumed at the commit of the caller's transaction.

**`actor` as a type.** `lib: actor` accepts any actor. What happens with `send lib.wanted(..)` to a clerk is not said. It is also not said whether another module can name `library`, so I added `open_library` and `take_back`.

**Services.** Field names of `mail` and `cashier` are not described. The key `key: ${action.id}` follows example 3.

**`cat` and `to_string`.** Only `cat(a, b)` and "one of a number" are described, so I used two arguments and no timestamps.

**Choices about the tasks.**
- In task 1 a sku that stands twice in a document gives one row in `moves`. An empty list of items moves 0 pieces and is no error.
- In task 2 a part whose latest row has a null price counts as a part without a price. Two rows with the same `at` give either of them. The whole itself is not checked, only what is in it.
- In task 3 late days are calendar days. The reader who gets the letter leaves the waiting list, and the book is not reserved: whoever comes first can lend it.

### 2. Could not write, or awkward

- **A test of the library's flow.** The description has no way to run a step, to move the clock by 12 days, or to replace `mail` and `cashier` in a test. Most of program 3 is therefore untested, including the reminders and the charge.
- **An answer from `lend`.** I wanted to return "lent" or "on the waiting list". `send` returns nothing, and an `ask` right after it may run before the step. The caller has to look into `lending.library_lent` later.
- **An actor with a setting.** `library.new()` takes no arguments in the examples. I wanted `library.new(@{staff: ".."})`, and made `const staff` for all libraries.
- **The due date in a letter.** A rule has no described way to format a timestamp. The date could go to the action as an argument, but the waiting letter has no date, so the letters name none.
- **The first who waits, in rules.** Only `sum` and `count` are described. Soufflé has `min`, but I was not sure, so `returned` became a handler with `order by since, reader limit 1`. The logic of the library is now split between a handler and rules.
- **Repeated bodies.** "Send a letter and set the next timer" takes two rules with the same body: `remind(_, b, d), lent(b, r, d), now(t), t < d`. A rule with two heads would halve them.
- **Types of results.** There is no syntax for a function's return type, so only a comment says that `parts_of` gives a relation and `unpriced` an array.
- **GUESS marks inside SQL.** I did not know whether `//` is a comment within a `sql` statement, so the marks stand on the line above.

### 3. Written first out of habit, then corrected

- `out = out + [@{ok: true, ..}]` in a loop, from Python. Arrays never change and `+` is not described for them. `@[..$out, $x]` in a loop would copy each time, so it became the function `attempt` and a comprehension.
- `@{src: $m.src, ..}` in literals, as in SQL. Corrected to `${m.src}`.
- `if loan != null and loan.reader == reader { reject(..); }`, relying on short-circuit evaluation. The description only says that the operators are SQL's, so it became `exists(sql select 1 from lent where book = $book and reader = $reader)`.
- `cat("The book ", b, " has to be back")` with three arguments, from Soufflé. The book became an argument of the action, which builds the text with `"${book}: ${words}"`.
- `sql delete from remind where book = $book` on return, to cancel the reminders. Timers are not said to be open to SQL, so `due` was added to the timer.
- The reader's address in the event, as in example 3. The task keeps addresses in `readers`, which a step cannot read, so `letter` takes the reader's id and looks it up.
- `inside(select $whole as whole, ..)` without `sql { .. }` around each query argument.
