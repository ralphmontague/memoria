# Three programs in Reeve

## 1. Moving stock

```
module warehouse;

schema Line { sku: text, qty: int }
schema Move { src: text, dst: text, items: [Line], remark: text? }

/* All items or none. `moves` has no column for the remark, so it is checked and not stored. */
pub fn move_stock(doc: any) {
    let m = doc as Move;
    if m.src == m.dst { fail("bad_move", "source and destination are the same", @{at: ${m.src}}); }
    if len(m.items) == 0 { fail("bad_move", "no items", @{}); }        // GUESS: `@{}` is the empty document
    for i in m.items {
        if i.qty <= 0 { fail("bad_move", "quantity of ${i.sku} must be positive", @{sku: ${i.sku}, qty: ${i.qty}}); }
    }

    // One line a sku, in a fixed order, so that two moves lock rows in the same order.
    let wanted = sql select sku, sum(qty)::int as qty from $m.items group by sku order by sku;

    let lacking = @[];                                                  // GUESS: `@[]` is the empty array
    let ids = @[];
    let pieces = 0;
    for w in wanted {
        let n = sql update stock set qty = qty - $w.qty
            where warehouse = $m.src and sku = $w.sku and qty >= $w.qty;
        if n == 0 {
            let have = value(sql select coalesce(
                (select qty from stock where warehouse = $m.src and sku = $w.sku), 0));
            lacking = @[..$lacking, @{sku: ${w.sku}, have: $have, wanted: ${w.qty}}];
        } else {
            sql insert into stock (warehouse, sku, qty) values ($m.dst, $w.sku, $w.qty)
                on conflict (warehouse, sku) do update set qty = stock.qty + excluded.qty;
            let id = value(sql insert into moves (src, dst, sku, qty, at)
                values ($m.src, $m.dst, $w.sku, $w.qty, now()) returning id);
            ids = @[..$ids, $id];
            pieces = pieces + w.qty;
        }
    }
    // The error undoes what was moved for the other skus.
    if len(lacking) > 0 {
        fail("no_stock", "not enough stock in ${m.src}", @{src: ${m.src}, lacking: $lacking});
    }
    return @{ids: $ids, pieces: $pieces};
}

pub fn move_many(docs: [any]) {
    let out = @[];
    for i in 0..len(docs) {
        try {
            let r = move_stock(docs[i]);
            out = @[..$out, @{index: $i, ok: true, result: $r}];
        } catch e {
            out = @[..$out, @{index: $i, ok: false, kind: ${e.kind}, why: ${e.message}, data: ${e.data}}];
        }
    }
    return out;
}

test "a move with too little stock names every short sku and moves nothing" {
    sql insert into stock values ('north', 'A', 5), ('north', 'B', 1), ('north', 'C', 9);
    let e = null;                                                       // GUESS: `null` literal
    try {
        move_stock(@{src: "north", dst: "south", items: @[
            @{sku: "C", qty: 2}, @{sku: "A", qty: 6}, @{sku: "B", qty: 2}]});
    } catch x {
        e = x;                                                          // GUESS: an error can be kept in a variable
    }
    assert(e != null, "the move went");
    assert(e.kind == "no_stock", "wrong kind");
    assert(len(e.data.lacking) == 2, "both short skus are listed");
    assert(e.data.lacking[0].sku == "A" and e.data.lacking[0].have == 5 and e.data.lacking[0].wanted == 6, "A");
    assert(e.data.lacking[1].sku == "B" and e.data.lacking[1].have == 1 and e.data.lacking[1].wanted == 2, "B");
    assert(value(sql select qty from stock where warehouse = 'north' and sku = 'C') == 9, "C did not move");
    assert(not exists(sql select 1 from stock where warehouse = 'south'), "nothing arrived");
}

test "a failed move does not stop the others" {
    sql insert into stock values ('north', 'A', 5);
    let r = move_many(@[
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 2}]},
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 100}]},
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 3}], remark: "rest"}]);
    assert(r[0].ok and not r[1].ok and r[2].ok, "first and third went");
    assert(r[1].kind == "no_stock", "why the second did not");
    assert(value(sql select qty from stock where warehouse = 'south' and sku = 'A') == 5, "arrived");
    assert(value(sql select qty from stock where warehouse = 'north' and sku = 'A') == 0, "left");
}
```

## 2. Parts

```
module parts;

/* (a) The latest row of each part, all columns kept. */
pub fn latest(t: relation) {
    return sql select distinct on (part) * from $t order by part, at desc;
}

/* (b) All (whole, part) pairs, at any depth, for the wholes in `root`. A cycle ends by itself. */
pub rules inside(root: relation, edge: relation) {
    within(whole, part) :- root(whole), edge(whole, part).
    within(whole, part) :- within(whole, mid), edge(mid, part).
}

pub fn parts_of(whole: text) {
    let found = inside(sql { select $whole::text as whole }, sql { select whole, part from part_of }).within;
    return sql select part from $found;
}

fn unpriced_in(edges: relation, wholes: [text]) {
    if len(wholes) == 0 { return @[]; }
    let asked = @[@{whole: $w} for w in wholes];
    let found = inside(sql { select whole from $asked },
                       sql { select whole, part from $edges }).within;
    let last = latest(sql { select part, price, at from prices });
    // GUESS: an SQL array becomes an array in the document
    return rows(sql
        select f.whole, array_agg(f.part order by f.part) as missing
        from $found f
        where not exists (select 1 from $last p where p.part = f.part and p.price is not null)
        group by f.whole
        order by f.whole);
}

/* (c) */
pub fn unpriced(wholes: [text]) {
    return unpriced_in(sql { select * from part_of }, wholes);
}

/* (d) The same on another table of the form of part_of. */
pub fn unpriced_from(name: text, wholes: [text]) {
    return unpriced_in(table(name), wholes);
}
```

## 3. Library

```
module library;
use service mail;
use service cashier;

const loan_time = interval("14 days");
const warning = interval("2 days");
const week = interval("7 days");
const fee_a_day = 0.50;
const staff = "desk@library.example";

actor desk {
    event borrow(book: text, reader: int);
    event returned(book: text);

    pub state lent(book: text, reader: int, due: timestamptz);
    state waiting(book: text, reader: int, since: timestamptz);
    pub state unsettled(reader: int, book: text, amount: numeric, why: text);
    pub state undelivered(reader: int, book: text, what: text);

    // `due` tells one loan of a book from a later one; a timer of an ended loan does nothing.
    timer remind(at: timestamptz, book: text, due: timestamptz);

    on borrow(book, reader) {
        if exists(sql select 1 from lent where book = $book) {
            if exists(sql select 1 from lent where book = $book and reader = $reader) {
                reject("the reader has this book already");
            }
            if not exists(sql select 1 from waiting where book = $book and reader = $reader) {
                sql insert into waiting values ($book, $reader, now());   // GUESS: `now()` in a step is the step's time
            }
        } else {
            sql delete from waiting where book = $book and reader = $reader;
            sql insert into lent values ($book, $reader, now() + $loan_time);
        }
    }

    on returned(book) {
        let loan = row(sql select reader, due from lent where book = $book);
        if loan == null { reject("the book ${book} is not lent"); }
        sql delete from lent where book = $book;

        // Every started day late counts.
        let fee = value(sql select
            $fee_a_day * greatest(0, ceil(extract(epoch from now() - $loan.due) / 86400))::int);
        if fee > 0 { do charge(loan.reader, book, fee); }

        for w in sql select reader from waiting where book = $book order by since, reader limit 1 {
            do letter(w.reader, book, "is back and waits for you");
        }
    }

    rules {
        +remind(d - $warning, b, d) :- +lent(b, _, d).                 // GUESS: a handler's insert is a `+lent` for the rules of that step
        +remind(d, b, d) :- +lent(b, _, d).
        +remind(n + $week, b, d) :- remind(t, b, d), t >= d, lent(b, _, d), now(n).

        letter(r, b, "is due in two days") :- remind(t, b, d), t < d, lent(b, r, d).
        letter(r, b, "is due today") :- remind(d, b, d), lent(b, r, d).
        letter(r, b, "is overdue, please bring it back") :- remind(t, b, d), t > d, lent(b, r, d).

        report(r, b, a, "it is not known whether it was charged") :- charge.unknown(r, b, a).
        report(r, b, a, why) :- charge.failed(r, b, a, why).
        +unsettled(r, b, a, "unknown") :- charge.unknown(r, b, a).
        +unsettled(r, b, a, why) :- charge.failed(r, b, a, why).

        +undelivered(r, b, w) :- letter.failed(r, b, w, _).
    }

    do letter(reader: int, book: text, what: text) retry 3 {
        let who = row(sql select email from readers where id = $reader);
        if who == null { fail("no_reader", "no reader ${reader}", @{reader: $reader}); }
        mail.send(@{to: ${who.email}, body: "The book ${book} ${what}.", key: ${action.id}});
    }

    do charge(reader: int, book: text, amount: numeric) once {
        cashier.charge(@{key: ${action.id}, reader: $reader, amount: $amount, note: $book});  // GUESS: the service's operation and fields
    }

    do report(reader: int, book: text, amount: numeric, why: text) retry 10 {
        mail.send(@{
            to: $staff,                                                 // GUESS: a const is written `$staff` in a literal
            body: "Fee of ${amount} for reader ${reader}, book ${book}: ${why}. Please check with the cashier.",
            key: ${action.id}
        });
    }
}

pub fn open_library() {
    return desk.new();
}

/* Lends the book, or puts the reader on its waiting list; `library.desk_lent` shows which. */
pub fn lend(lib: actor, book: text, reader: int) {
    if not exists(sql select 1 from readers where id = $reader) {
        fail("no_reader", "no reader ${reader}", @{reader: $reader});
    }
    send lib.borrow(book, reader);
}
```

## Notes

### 1. Silent, ambiguous or contradictory, and what I assumed

General:

- `assert(cond, "message")` is the stated form, but program 1 writes `assert(e.kind == "no_stock");`. I always give a message.
- `error_of` does not say whether it undoes the writes of the function it calls. `try` does say so, so the first test uses `try`.
- Empty literals `@[]` and `@{}`, the `null` literal, and `== null` are not shown.
- `value(q)` and `row(q)` on no rows: `row` gives null; `value` is not said. I used `coalesce` around a subquery, or `row`.
- Isolation and concurrent transactions are not mentioned. I rely on the conditional `update ... where qty >= $w.qty` being safe under concurrency.
- How Reeve values map to SQL types (documents' fields in `from $m.items`, `array_agg` back into a document, `numeric` literals) is not said.
- An array of documents in FROM: the columns of an empty array are unknown. I guard with `len(..) == 0` in both places.
- A literal says "a variable is `$name`, an expression `${..}`". It does not say whether `$w.sku` is a variable with a field or whether a const takes `$`. I wrote `${w.sku}` and `$staff`.
- Actor types: is `x: actor` enough for a parameter that must be a `desk`? I used `actor`.

Task 1:

- The remark has no place in `moves`. I accept it and drop it.
- A sku listed twice: I add the quantities, and `moves` gets one row a sku.
- `move_many` catches every error, including ones a caller might prefer to retry, such as a serialization failure. The description does not list the system's error kinds, so I could not let those through.
- Whether `as Move` accepts a missing `remark` for `text?`. I assumed yes.

Task 2:

- "A null in it is an error" for rules: I assumed `part_of` has no null `whole` or `part`.
- Intermediate assemblies without a price are reported as missing too.
- A latest row with a null price counts as no price. Two rows with the same `at` give an arbitrary one.
- (d) takes a table name from the caller and reads it with the caller's rights, as far as I know. The description says nothing about permissions.
- Whether a rules program evaluates only from `root` or everything first is not said. I put `root` in the rules to bound the work myself.

Task 3:

- Whether a handler's SQL writes appear as `+lent` to the rules of the same step. The whole reminder schedule depends on it. "Changes made by rules are seen by rules after the next `.phase`" speaks of rules only.
- Whether `now()` works in a handler. Only `now(t)` in rules is described.
- Whether a handler may read and delete a timer by SQL. I avoided the need.
- Whether a `once` action whose service call raises an error ends as `failed` or `unknown`. I report both to the staff. `failed` may also mean "not charged", and the mail asks to check.
- Whether `retry n` applies to errors or only to crashes. "`retry n` or `once`: after a crash in the middle" covers crashes, and `failed(x, why)` "when it failed for good" suggests errors too.
- Whether `do` and `send` take effect only if the step or transaction commits. I assumed so for `reject` and for `send` in `lend`.
- Days late: every started day counts.
- A returned book is not held for the first reader in the queue. They get the letter and stay on the list until they borrow it.
- A service's operations and fields (`cashier.charge`) are unknown from the program. I invented them, and passed `action.id` as a key.

### 2. What I wanted to write and could not, or found awkward

- `lend` cannot tell its caller whether the book was lent or the reader was put on the list. `send` returns nothing, `ask` calls only an `fn` that reads, and there is no call that runs a step and gives a result.
- A `reject` in `returned` or `borrow` reaches nobody that I can see from the description.
- Appending to an array is `out = @[..$out, @{..}]`. It reads heavily, and I do not know whether it costs a copy each time.
- To lock and report all short rows in one statement I would want `update ... from $wanted ... returning`, then a difference. I kept a loop.
- A list of texts as a relation needs `@[@{whole: $w} for w in wholes]`. I would have liked `from unnest($wholes)`, but only documents and relations are said to work in FROM.
- The handlers' `lent` row is matched to its timer by `due`, because there is no way to make a fresh loan number without a counter state.
- The staff's address is a `const`. An actor has no described way to take a parameter in `new()`.
- Actions can read tables and steps cannot, so the reader's existence is checked in the public `lend`. A `borrow` sent directly to the actor skips the check.

### 3. Habits I corrected

These happened while drafting, before the text was written to the file.

- Next weekly reminder: I first had `+remind(t + $week, ..)` from the timer's own time, as in a scheduler with a fixed cadence. After an outage that sends a burst of letters, so it is `+remind(n + $week, ..) :- .., now(n).`
- Next waiting reader: I first wrote `let next = value(sql select reader from waiting ...)` and tested it for null, as with PL/pgSQL `SELECT INTO`. The result of `value` on no rows is not described, so it became `for w in sql select ... limit 1 { .. }`.
- List of wholes: I first wrote `from unnest($wholes)` and changed it to the comprehension.
- Appending: I reached for `lacking.push(..)` and wrote `lacking = @[..$lacking, ..];`.
- Document fields: I reached for `{sku: w.sku}` and wrote `@{sku: ${w.sku}}`.
