-- An actor: books lent, letters, fees, a waiting list.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/a-sonnet.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table readers (id int, email text);

create module library as $reeve$
module library;
use service mail;
use service cashier;

const loan_time = interval("14 days");
const warning = interval("2 days");
const week = interval("7 days");
const fee_a_day = 0.50;
const staff = "desk@library.example";

pub actor desk {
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
$reeve$;
