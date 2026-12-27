-- An actor for an account: a payment is never made twice.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/d-opus.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create module payouts as $reeve$
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
const pause = interval("10 minutes");
const asks = 60;

// What the bank says to `pay` and to `status`.
// GUESS: both give {result: "paid" | "refused" | "unknown", why}; a refusal is an answer, not an error
pub schema Answer { result: text, why: text?, .. }

fn is_final(a: Answer) { return a.result == "paid" or a.result == "refused"; }

fn reason(a: Answer) {
    if a.why == null { return ""; }
    return a.why;
}

pub actor account {
    event paid_in(amount: numeric);
    event payout(ref: text, amount: numeric, recipient: text);
    event settled(ref: text, result: text, why: text);

    state owner(code: text, address: text, desk: text);
    pub state balance(amount: numeric);
    // status: sent, unclear (the bank is being asked), person (the desk was told), paid, refused
    pub state payment(ref: text, recipient: text, amount: numeric, status: text, why: text);

    timer enquiry(at: timestamptz, ref: text, n: int);
    timer alarm_again(at: timestamptz, desk: text, ref: text, body: text);

    // code: the account's number, unique in the bank; address: the client's; desk: the person's who is told
    on new(code, address, desk) {
        sql insert into owner values ($code, $address, $desk);
        sql insert into balance values (0);
    }

    on paid_in(amount) {
        if amount <= 0 { reject("the amount must be positive"); }
        sql update balance set amount = amount + $amount;
    }

    // A refusal is a reply and not a reject: the client gets it as an answer, not as an error.
    on payout(ref, amount, recipient) {
        let left = value(sql select amount from balance);
        if amount <= 0 {
            reply(@{accepted: false, reason: "the amount must be positive"});
        } else if exists(sql select 1 from payment where ref = $ref) {
            reply(@{accepted: false, reason: "the reference was used already"});
        } else if left < amount {
            reply(@{accepted: false, reason: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payment values ($ref, $recipient, $amount, 'sent', '');
            do transfer(ref, key_of(ref), amount, recipient);
            reply(@{accepted: true, balance: ${left - amount}});
        }
    }

    // An error of `transfer` may have come after the bank took the order,
    // so `failed` says as little about the money as `unknown` does.
    on transfer.failed(ref, key, amount, recipient, why) { doubt(ref, why); }
    on transfer.unknown(ref, key, amount, recipient) { doubt(ref, "cut off"); }

    on enquiry(at, ref, n) {
        if exists(sql select 1 from payment where ref = $ref and status = 'unclear') {
            if n > asks {
                sql update payment set status = 'person' where ref = $ref;
                do alarm(desk(), ref, "It is not known whether payout ${key_of(ref)} was paid. The money is still held.");
            } else {
                do enquire(ref, key_of(ref));
                sql insert into enquiry values (${now() + minute}, $ref, ${n + 1});
            }
        }
    }

    // May come twice, or late: only a payment that is not settled yet is changed.
    on settled(ref, result, why) {
        let n = sql update payment set status = $result, why = $why
            where ref = $ref and status not in ('paid', 'refused');
        if n == 1 and result == "refused" {
            let p = row(sql select amount, recipient from payment where ref = $ref);
            sql update balance set amount = amount + $p.amount;
            do letter(value(sql select address from owner), ref,
                "The bank refused your payout ${ref} of ${p.amount} to ${p.recipient}: ${why}. The money is back on your account.");
        }
    }

    rules {
        alarm(d, r, cat("The client could not be told that the payout was refused: ", w)) :-
            letter.failed(_, r, _, w), owner(_, _, d).
        +alarm_again(t + $pause, d, r, b) :- alarm.failed(d, r, b, _), now(t).
        alarm(d, r, b) :- alarm_again(_, d, r, b).
    }

    // `once`: the bank is not known to recognise an order that comes twice.
    do transfer(ref: text, key: text, amount: numeric, recipient: text) once within "2 minutes" {
        let a = bank.pay(@{key: $key, amount: $amount, to: $recipient}) as Answer;
        if not is_final(a) { fail("no_answer", "the bank said ${a.result}"); }
        send self.settled(ref, a.result, reason(a));
    }

    // Shorter than a minute, so that two enquiries for one payment do not overlap.
    // An enquiry that fails needs no handler: the timer asks again.
    do enquire(ref: text, key: text) retry 1 within "50 seconds" {
        let a = bank.status(@{key: $key}) as Answer;
        if is_final(a) { send self.settled(ref, a.result, reason(a)); }
    }

    do letter(address: text, ref: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $address, body: $body, key: $action.id});
    }

    do alarm(desk: text, ref: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $desk, body: "Payout ${ref}: ${body}", key: $action.id});
    }

    fn key_of(ref: text) { return value(sql select code from owner) || "/" || ref; }
    fn desk() { return value(sql select desk from owner); }

    fn doubt(ref: text, why: text) {
        let n = sql update payment set status = 'unclear', why = $why where ref = $ref and status = 'sent';
        if n == 1 { sql insert into enquiry values (${now() + minute}, $ref, 1); }
    }
}

// {accepted: true, balance} or {accepted: false, reason}
pub task pay(a: actor, ref: text, amount: numeric, recipient: text) {
    return call a.payout(ref, amount, recipient);
}

// GUESS: the column `actor` is compared with a value of type actor
fn balance_of(a: actor) { return value(sql select amount from payouts.account_balance where actor = $a); }
fn status_of(a: actor, ref: text) {
    return value(sql select status from payouts.account_payment where actor = $a and ref = $ref);
}

test "too little money: refused, and the bank hears nothing" {
    let orders = 0;
    stub bank { fn pay(m) { orders = orders + 1; return @{result: "paid"}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(10.00);
    pass(interval("1 second"));

    let r = pay(a, "r1", 25.00, "Bob");
    assert(r == @{accepted: false, reason: "not enough money"});
    pass(interval("1 minute"));
    assert(orders == 0);
    assert(balance_of(a) == 10.00);
    assert(status_of(a, "r1") == null);
}

test "the bank refuses: the money is back and the client gets a mail" {
    let letters = @[];
    stub bank { fn pay(m) { return @{result: "refused", why: "account closed"}; } }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    let r = pay(a, "r1", 25.00, "Bob");
    assert(r.accepted and r.balance == 75.00);
    pass(interval("1 second"));
    assert(status_of(a, "r1") == "refused");
    assert(balance_of(a) == 100.00);
    assert(letters == @["ann@example.org"]);
}

test "not known at first, then paid: ordered once, money gone once" {
    let orders = 0;
    let asked = 0;
    let letters = @[];
    stub bank {
        fn pay(m) { orders = orders + 1; fail("timeout", "no answer"); }
        fn status(m) {
            asked = asked + 1;
            if asked < 3 { return @{result: "unknown"}; }
            return @{result: "paid"};
        }
    }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    assert(pay(a, "r1", 25.00, "Bob").accepted);
    pass(interval("150 seconds"));
    assert(asked == 2 and status_of(a, "r1") == "unclear");
    pass(interval("1 minute"));
    assert(asked == 3 and status_of(a, "r1") == "paid");

    let again = pay(a, "r1", 25.00, "Bob");
    assert(again.reason == "the reference was used already");
    pass(interval("2 hours"));
    assert(orders == 1 and asked == 3 and len(letters) == 0);
    assert(balance_of(a) == 75.00);
}

test "never known: after an hour a person is told, the money stays held" {
    let asked = 0;
    let letters = @[];
    stub bank {
        fn pay(m) { fail("timeout", "no answer"); }
        fn status(m) { asked = asked + 1; return @{result: "unknown"}; }
    }
    stub mail { fn send(m) { letters.push(m.to); return @{ok: true}; } }
    let a = account.new("A1", "ann@example.org", "desk@example.org");
    send a.paid_in(100.00);
    pass(interval("1 second"));

    pay(a, "r1", 25.00, "Bob");
    pass(interval("2 hours"));
    assert(asked == 60);
    assert(status_of(a, "r1") == "person");
    assert(letters == @["desk@example.org"]);
    assert(balance_of(a) == 75.00);
}
$reeve$;

select test, ok, error->>'message' as message from payouts.test();
