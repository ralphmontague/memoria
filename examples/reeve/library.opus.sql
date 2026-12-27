-- An actor: books lent, letters, fees, a waiting list.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/a-opus.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table readers (id int, email text);

create module lending as $reeve$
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
pub actor library {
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
$reeve$;

select test, ok, error->>'message' as message from lending.test();
