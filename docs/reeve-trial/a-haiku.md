# Haiku trial: three programs in Reeve

## 1. Moving stock

```
module warehouse;

schema Line { sku: text, qty: int }
schema Move { src: text, dst: text, items: [Line], remark: text? }

// Moves every item or none. A shortage fails once, naming every short sku.
pub fn move_stock(m: Move) {
    // GUESS: $m.items in FROM, as in example 1 (from $o.items)
    let lacking = rows(sql
        select l.sku, coalesce(s.qty, 0) as have, l.wanted
        from (select sku, sum(qty) as wanted from $m.items group by sku) l
        left join stock s on s.sku = l.sku and s.warehouse = $m.src
        where coalesce(s.qty, 0) < l.wanted);
    if len(lacking) > 0 {
        fail("short", "not enough stock in ${m.src}", @{lacking: $lacking});
    }
    // The moves table has no column for the remark, so it is not kept.
    for i in m.items {
        sql update stock set qty = qty - $i.qty where warehouse = $m.src and sku = $i.sku;
        sql insert into stock (warehouse, sku, qty) values ($m.dst, $i.sku, $i.qty)
            on conflict (warehouse, sku) do update set qty = stock.qty + excluded.qty;
    }
    // GUESS: rows(...) of a writing statement with RETURNING
    let ids = rows(sql insert into moves (src, dst, sku, qty, at)
        select $m.src, $m.dst, sku, qty, now() from $m.items returning id);
    let pieces = value(sql select coalesce(sum(qty), 0) from $m.items);
    return @{ids: @[r.id for r in ids], pieces: $pieces};
}

// Tries each document in turn. A failure does not stop the others.
pub fn move_all(list: [any]) {
    let out = [];   // GUESS: an empty array literal, typed by its first use
    for d in list {
        try {
            let r = move_stock(d as Move);
            out = @[..$out, @{ok: true, ids: ${r.ids}, pieces: ${r.pieces}}];
        } catch e {
            out = @[..$out, @{ok: false, kind: ${e.kind}, why: ${e.message}, data: ${e.data}}];
        }
    }
    return out;
}

test "move_stock moves all or none" {
    sql insert into stock values ('W1', 'A', 5), ('W1', 'B', 1);
    let n = move_stock(@{src: "W1", dst: "W2", items: @[@{sku: "A", qty: 2}], remark: null});
    assert(n.pieces == 2, "two pieces move");
    assert(value(sql select qty from stock where warehouse = 'W2' and sku = 'A') == 2,
        "the destination row is made");
    let e = error_of(fn() {
        move_stock(@{src: "W1", dst: "W2", items: @[@{sku: "A", qty: 9}, @{sku: "B", qty: 4}], remark: null});
    });
    assert(e.kind == "short", "a shortage fails");
    assert(len(e.data.lacking) == 2, "both short skus are named");
    assert(value(sql select qty from stock where warehouse = 'W1' and sku = 'A') == 3,
        "nothing else moved");
}

test "move_all goes on past a move that fails" {
    sql insert into stock values ('W1', 'A', 1);
    let r = move_all(@[
        @{src: "W1", dst: "W2", items: @[@{sku: "A", qty: 5}], remark: null},
        @{src: "W1", dst: "W2", items: @[@{sku: "A", qty: 1}], remark: null}
    ]);
    assert(len(r) == 2, "one answer for each document");
    assert(r[0].ok == false, "the first is short");
    assert(r[0].kind == "short", "and says why");
    assert(r[1].ok == true, "the second goes");
    assert(value(sql select qty from stock where warehouse = 'W1' and sku = 'A') == 0,
        "only the second moved");
}
```

## 2. Parts

```
module parts;

// (a) The latest row of each part. GUESS: DISTINCT ON, as in PostgreSQL.
pub fn latest(r: relation) {
    return sql select distinct on (part) * from $r order by part, at desc;
}

// (b) The containment at any depth, as rules over a relation of part_of's form.
pub rules tree(w: relation) {
    inside(a, b) :- w(a, b, _).
    inside(a, c) :- inside(a, b), w(b, c, _).
}

// (b) All parts a whole contains, direct or not.
pub fn all_parts(whole: text) {
    let pairs = tree(table("part_of")).inside;
    return sql select b as part from $pairs where a = $whole;
}

// (c) for each whole in the list, its unpriced parts; wholes with none are left out.
fn unpriced_rel(parts: relation, wholes: [text]) {
    let pairs = tree(parts).inside;
    let priced = latest(table("prices"));
    // GUESS: unnest of an array of texts in FROM; array_agg gives a [text] field
    return rows(sql
        select w.whole, array_agg(x.b order by x.b) as missing
        from unnest($wholes) as w(whole)
        join $pairs x on x.a = w.whole
        where not exists (select 1 from $priced p where p.part = x.b)
        group by w.whole);
}

pub fn unpriced(wholes: [text]) {
    return unpriced_rel(table("part_of"), wholes);
}

// (d) The same, for another table of part_of's form.
pub fn unpriced_in(name: text, wholes: [text]) {
    return unpriced_rel(table(name), wholes);
}
```

## 3. Library

```
module books;
use service mail;
use service cashier;

const loan_days = interval("14 days");
const soon = interval("2 days");
const week = interval("7 days");
const desk = "desk@library.example";   // GUESS: the staff address is not in the description

actor library {
    event borrow(book: text, reader: int);
    event give_back(book: text);

    pub state loan(book: text, reader: int, due: timestamptz);   // seen as books.library_loan
    state waiting(book: text, reader: int, asked: timestamptz);
    timer remind(at: timestamptz, book: text, reader: int, due: timestamptz, kind: text);

    on borrow(book, reader) {
        // GUESS: $loan_days, a const, inside SQL; now() is the handler's time
        if exists(sql select 1 from loan where book = $book) {
            sql insert into waiting values ($book, $reader, now());
        } else {
            sql insert into loan values ($book, $reader, now() + $loan_days);
        }
    }

    on give_back(book) {
        let gone = rows(sql delete from loan where book = $book returning reader, due);
        if len(gone) == 0 { reject("${book} is not lent"); }
        let due = gone[0].due;
        let who = gone[0].reader;
        // GUESS: the fee is 0.50 for each started day after the due time
        let fee = value(sql select greatest(0, ceil(extract(epoch from (now() - $due)) / 86400)) * 0.50);
        if fee > 0 { do charge(book, who, fee); }
        let next = rows(sql select reader from waiting where book = $book order by asked limit 1);
        if len(next) > 0 {
            sql delete from waiting where book = $book and reader = ${next[0].reader};
            do letter("here", book, next[0].reader);
        }
    }

    rules {
        +remind(d - $soon, b, r, d, "soon") :- +loan(b, r, d).
        +remind(d, b, r, d, "end") :- +loan(b, r, d).
        // GUESS: a timer for a loan that is gone finds no loan and ends there
        +remind(t + $week, b, r, d, "week") :- remind(_, b, r, d, k), k != "soon", loan(b, r, d), now(t).
        letter("soon", b, r) :- remind(_, b, r, d, "soon"), loan(b, r, d).
        letter("end", b, r) :- remind(_, b, r, d, "end"), loan(b, r, d).
        letter("late", b, r) :- remind(_, b, r, d, "week"), loan(b, r, d).
        desk_note(b, r, a, "it is not known whether it was charged") :- charge.unknown(b, r, a).
        desk_note(b, r, a, w) :- charge.failed(b, r, a, w).
    }

    // The text is built here, not in rules: rules have only a two-argument cat.
    do letter(kind: text, book: text, reader: int) retry 3 {
        let addr = value(sql select email from readers where id = $reader);
        let body = "Book ${book} is back and waiting for you.";
        if kind == "soon" {
            body = "Book ${book} is due in two days.";
        } else if kind == "end" {
            body = "Book ${book} is due today.";
        } else if kind == "late" {
            body = "Book ${book} is overdue. Please return it.";
        }
        mail.send(@{to: $addr, body: $body, key: ${action.id}});
    }

    // Once: a crash in the middle gives charge.unknown and nothing runs again.
    do charge(book: text, reader: int, amount: numeric) once {
        cashier.charge(@{book: $book, reader: $reader, amount: $amount, key: ${action.id}});
    }

    do desk_note(book: text, reader: int, amount: numeric, what: text) retry 5 {
        mail.send(@{to: $desk,
            body: "Fee ${amount} for ${book} (reader ${reader}): ${what}. Check the cashier.",
            key: ${action.id}});
    }
}

pub fn lend_book(lib: actor, book: text, reader: int) {
    send lib.borrow(book, reader);
}
```

## Notes

1. Silent, ambiguous or contradictory points, and what I assumed.

   - Program 1, `remark: text?`. I did not know whether a schema field of type `T?` may be absent from a document literal. The tests write `remark: null` to be safe.
   - Program 1, `rows(sql insert ... returning id)`. The description says a writing statement's value is its rows with RETURNING, and its example uses `value(sql insert ... returning id)`. It is not clear whether `rows(...)` wrapped around a writing statement runs it once. I assumed it does.
   - Program 1, `$m.items` in FROM, inside a subquery. Example 1 has `from $o.items`, so a field of a document works in FROM. I assumed it works inside a subquery too.
   - Program 1, `move_all(list: [any])`. The description does not say how to name a result type, so the results are untyped documents.
   - Program 1, empty array literal `let out = [];`. The description has no example of one.
   - Program 1, `error_of(fn() { move_stock(...); })`. I assumed a closure whose body is a call returns nothing useful and that only `e.kind` and `e.data` matter.
   - Program 2, `distinct on`. The description says PostgreSQL's dialect but does not list it. I assumed it is there.
   - Program 2, `unnest($wholes) as w(whole)`. FROM takes a relation or an array of documents (per the description), so an array of texts in FROM is outside what the description covers. I used `unnest`, which needs `$wholes` as a value inside a SQL function call.
   - Program 2, `array_agg(... order by ...)` returns a SQL `text[]`. The description does not say that such a column becomes a `[text]` field in a document from `rows`.
   - Program 2, recursion. The description has no `WITH RECURSIVE` and no mention of recursive SQL. I used `rules` with `inside(a, c) :- inside(a, b), w(b, c, _).`
   - Program 2, `pub rules tree(w: relation)` called as `tree(parts).inside`, and a function returning that relation (`pairs` used in FROM). The examples show a rules call used in a function and `.reach` on it. Returning or passing such a relation further is not shown.
   - Program 2, `w(a, b, _)` requires the relation to have exactly three columns. The description does not say what happens with a relation of another arity.
   - Program 3, `now()` inside a handler's SQL. The description defines `now()` and, in rules, `now(t)` as the step's time. It does not say whether SQL's `now()` in a handler is the step time or the transaction time.
   - Program 3, whether a rule sees a row that a handler inserted in the same step as `+loan(b, r, d)`. The description says handlers run before rules but does not say that their changes count as "just come".
   - Program 3, `d - $soon` in a rule head. The examples only use `t + $period`. I assumed timestamp minus interval works the same.
   - Program 3, a timer row. The description says it is "there for one step like an event", which I read as removed after firing. I did not find that stated.
   - Program 3, the name of the SQL view of `pub state loan`. The description gives `module.actor_s`; I took that to be `books.library_loan`.
   - Program 3, the service method name. The description shows only `mail.send`. I assumed `cashier.charge` and that the caller names the method.
   - Program 3, the failure event's arguments. The description writes `mail.failed(x, why)`. Examples 3 and 6 show `letter.failed(a, _, _)` for a two-argument action, so the failure event has all the action's arguments plus the reason. I used `charge.failed(b, r, a, w)` and `charge.unknown(b, r, a)` on that reading.
   - Program 3, "a day late". The description does not say how to count days. I charged each started day after the due instant.
   - Program 3, a failed `letter` action. The description does not say what happens to it beyond `letter.failed`. I did nothing with it.
   - Program 3, the waiting list. The description does not say whether the first waiter stays in line after being told. I removed the waiter when the letter was ordered.
   - Program 3, the staff address `desk@library.example` is my invention; the description says only "a person at the library".
   - Program 3, the `$name` form of a const inside SQL (`$loan_days`, `$soon`). The description shows `$period` in rules and not in SQL, although SQL with `$x` for values is described in general.
   - Program 3, the same name for an action and a rule-derived fact: `letter` is both a rule head and an action, and `do letter(...)` is used in a handler. The description allows both but does not say how they combine.

2. What I wanted to write and could not, or found awkward.

   - A sequence number for the waiting list. A state cannot declare an identity column, so `asked timestamptz` with `order by asked limit 1` stands in for it. Two waits with equal timestamps would be picked arbitrarily.
   - Program 3 desk text. I wanted to build the letter text in a rule, as `letter(cat("Book ", b, " ..."), r)`. Rules have only a two-argument `cat` and no formatting, so I moved the text into the action.
   - Program 1, a remark that may be missing. There is no column for it, and the description does not say what a missing field in a literal does. I left it out and said so in a comment.
   - Program 2, (c). I wanted the wholes list as a relation, which would have been natural SQL. The description allows a function parameter `[text]` but not its use in FROM.
   - Program 3, telling the desk when a failed letter cannot be sent. Writing `desk_note` for `letter.failed` would be easy in the rules, but the description does not say what the desk note's arguments would be for a letter, so I left it out.
   - Program 3, asking the cashier whether a charge happened. The description offers only "unknown", which comes from a crash, so a service that can be asked is not expressible from the description.
   - Program 3, the test for the library actor. I did not write one, since the task did not ask for it.

3. Places where I first wrote something else from habit, and the correction.

   - Program 1: I first wrote `out.push(...)` and then `let out = []` as a mutable list. The description has no mutation of arrays, so I wrote `out = @[..$out, ...];`.
   - Program 1: I first wrote `catch (e)`. The description has `catch e`.
   - Program 1: I first wrote `@{ids: ..., pieces: pieces}`. Inside a document literal a variable takes `$`, so it became `pieces: $pieces`.
   - Program 1: I first put `pieces` in the moves return as a plain name in a document literal, the same mistake as the one above.
   - Program 2: my first idea for (b) was a recursive SQL `WITH RECURSIVE` query, from SQL habit. The description has no such thing, so I used the `rules` block that it does describe.
   - Program 2: I first wrote the containment rules as `inside(a, b) :- w(a, b).` with two columns. Since `part_of` has three columns, I wrote `w(a, b, _)`.
   - Program 3: I first named the event `lend` and the public function `lend`. I renamed them to `borrow` and `lend_book` to avoid two things with one name, although the description does not forbid it.
   - Program 3: I first wrote the letter text as a `cat` call in a rule. I moved it into the action, as described above.
