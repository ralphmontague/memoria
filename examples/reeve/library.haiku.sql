-- An actor: books lent, letters, fees, a waiting list.
-- Written by Haiku from docs/reeve-brief.md alone (docs/reeve-trial/a-haiku.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create table readers (id int, email text);

create module books as $reeve$
module books;
use service mail;
use service cashier;

const loan_days = interval("14 days");
const soon = interval("2 days");
const week = interval("7 days");
const desk = "desk@library.example";   // GUESS: the staff address is not in the description

pub actor library {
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
$reeve$;
