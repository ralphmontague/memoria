-- An actor for an account: a payment is never made twice.
-- Written by Haiku from docs/reeve-brief.md alone (docs/reeve-trial/d-haiku.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create module payouts as $reeve$
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
// GUESS: the operator who is told when a payment stays unknown for an hour
const ops_address = "ops@example.org";

pub actor account {
    event deposit(amount: numeric);
    event request(ref: text, recipient: text, amount: numeric);
    event answer(ref: text, verdict: text);
    event status_is(ref: text, outcome: text);

    pub state balance(amount: numeric);
    pub state payments(ref: text, recipient: text, amount: numeric, phase: text);
    state owner(address: text);
    state unsure(ref: text, since: timestamptz);
    timer poll(at: timestamptz, ref: text);

    // GUESS: the client's address and the opening balance are the arguments of account.new
    on new(address, opening) {
        sql insert into owner values ($address);
        sql insert into balance values ($opening);
    }

    on deposit(amount) {
        sql update balance set amount = amount + $amount;
    }

    // A refusal is a reply, not a reject: reject would make the call an error.
    on request(ref, recipient, amount) {
        if exists(sql select 1 from payments where ref = $ref) {
            reply(@{refused: "the reference was used already"});
        } else if amount <= 0 {
            reply(@{refused: "the amount must be positive"});
        } else if value(sql select amount from balance) < amount {
            reply(@{refused: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payments values ($ref, $recipient, $amount, 'sent');
            do transfer(ref, recipient, amount);
            reply(@{accepted: true, left: ${value(sql select amount from balance)}});
        }
    }

    on answer(ref, verdict) {
        if verdict == "paid" {
            sql update payments set phase = 'paid' where ref = $ref;
        } else if verdict == "refused" {
            refund(ref);
            let addr = value(sql select address from owner);
            do notify(addr, "The payment ${ref} was refused. The money is back on the account.");
        }
    }

    // A failed or cut-off transfer has an unknown fate: it is asked about, never paid again.
    on transfer.failed(ref, recipient, amount, why) {
        sql insert into unsure values ($ref, now());
    }

    on transfer.unknown(ref, recipient, amount) {
        sql insert into unsure values ($ref, now());
    }

    on status_is(ref, outcome) {
        if exists(sql select 1 from unsure where ref = $ref) {
            let since = value(sql select since from unsure where ref = $ref);
            if outcome == "paid" {
                sql update payments set phase = 'paid' where ref = $ref;
                sql delete from unsure where ref = $ref;
            } else if outcome == "refused" {
                refund(ref);
                sql delete from unsure where ref = $ref;
                let addr = value(sql select address from owner);
                do notify(addr, "The payment ${ref} was refused. The money is back on the account.");
            } else if now() - since >= interval("1 hour") {
                sql update payments set phase = 'unknown' where ref = $ref;
                sql delete from unsure where ref = $ref;
                do tell_person(ref);
            }
        }
    }

    rules {
        +poll(t + $minute, r) :- +unsure(r, _), now(t).
        +poll(t + $minute, r) :- poll(_, r), unsure(r, _), now(t).
        ask_status(r) :- poll(_, r), unsure(r, _).
    }

    // GUESS: "once within" is the order of the clauses; the text gives both words, not their order.
    do transfer(ref: text, recipient: text, amount: numeric) once within "2 minutes" {
        let r = bank.pay(@{key: $ref, recipient: $recipient, amount: $amount});
        send self.answer(ref, r.outcome);
    }

    do ask_status(ref: text) retry 3 within "2 minutes" {
        let r = bank.lookup(@{key: $ref});
        send self.status_is(ref, r.outcome);
    }

    do notify(address: text, body: text) retry 3 within "2 minutes" {
        mail.send(@{to: $address, body: $body});
    }

    do tell_person(ref: text) retry 3 within "2 minutes" {
        mail.send(@{to: $ops_address, body: "The payment ${ref} is still not known after an hour. Check it at the bank."});
    }

    fn refund(ref: text) {
        sql update balance set amount = amount + (select amount from payments where ref = $ref);
        sql update payments set phase = 'refused' where ref = $ref;
    }

    fn money() { return value(sql select amount from balance); }
    fn phase_of(ref: text) { return value(sql select phase from payments where ref = $ref); }
}

// The client's call: it returns the actor's answer.
pub task payout(acc: actor, ref: text, recipient: text, amount: numeric) {
    let r = call acc.request(ref, recipient, amount);
    return r;
}

test "too little money" {
    let c = account.new("ann@example.org", 5);
    let r = payout(c, "r1", "shop", 10);
    assert(r.refused == "not enough money");
    assert(ask c.money() == 5);
}

test "a payment the bank refuses goes back, and the client gets a mail" {
    let sent = @[];
    stub bank {
        fn pay(m) { return @{outcome: "refused"}; }
    }
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let c = account.new("ann@example.org", 20);
    let r = payout(c, "r1", "shop", 10);
    assert(r.accepted == true);
    // GUESS: pass runs the due actions
    pass(interval("1 second"));
    assert(ask c.money() == 20);
    assert(ask c.phase_of("r1") == "refused");
    assert(sent == @["ann@example.org"]);
}

test "a payment whose fate is not known at first is paid as it turns out" {
    let asks = @[];
    stub bank {
        fn pay(m) { fail("timeout", "no answer from the bank"); }
        fn lookup(m) {
            asks.push(1);
            if len(asks) < 3 { return @{outcome: "not known"}; }
            return @{outcome: "paid"};
        }
    }
    let c = account.new("ann@example.org", 20);
    let r = payout(c, "r1", "shop", 10);
    assert(r.accepted == true);
    pass(interval("4 minutes"));
    assert(len(asks) == 3);
    assert(ask c.phase_of("r1") == "paid");
    assert(ask c.money() == 10);
}
$reeve$;

select test, ok, error->>'message' as message from payouts.test();
