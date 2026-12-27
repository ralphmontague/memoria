-- An actor for an account: a payment is never made twice.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/d-sonnet.md).
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create module payouts as $reeve$
module payouts;
use service bank;
use service mail;

const minute = interval("1 minute");
const hour = interval("1 hour");
const duty = "payments-duty@example.org";

pub actor account {
    event deposit(amount: numeric);
    event request(ref: text, recipient: text, amount: numeric, address: text);
    event settled(ref: text, outcome: text);

    state owner(number: text);
    pub state balance(amount: numeric);
    pub state payments(ref: text, recipient: text, amount: numeric, address: text, status: text);
    timer recheck(at: timestamptz, ref: text, key: text, deadline: timestamptz);

    on new(number) {
        sql insert into owner values ($number);
        sql insert into balance values (0);
    }

    on deposit(amount) {
        if amount <= 0 { reject("the amount must be positive"); }
        sql update balance set amount = amount + $amount;
    }

    on request(ref, recipient, amount, address) {
        if amount <= 0 {
            reply(@{accepted: false, reason: "the amount must be positive"});
        } else if exists(sql select 1 from payments where ref = $ref) {
            reply(@{accepted: false, reason: "the reference was used already"});
        } else if money() < amount {
            reply(@{accepted: false, reason: "not enough money"});
        } else {
            sql update balance set amount = amount - $amount;
            sql insert into payments values ($ref, $recipient, $amount, $address, 'sent');
            do payout(key_of(ref), ref, recipient, amount);
            reply(@{accepted: true, balance: ${money()}});
        }
    }

    on settled(ref, outcome) {
        let p = row(sql select amount, address, status from payments where ref = $ref);
        // a second answer about a finished payment changes nothing
        if p.status == "sent" or p.status == "unknown" {
            if outcome == "paid" {
                sql update payments set status = 'paid' where ref = $ref;
            } else if outcome == "refused" {
                sql update payments set status = 'refused' where ref = $ref;
                sql update balance set amount = amount + $p.amount;
                do bounced(p.address, ref);
            } else {
                doubt(ref);
            }
        }
    }

    on payout.failed(key, ref, recipient, amount, why) { doubt(ref); }
    on payout.unknown(key, ref, recipient, amount) { doubt(ref); }

    rules {
        look(k, r) :- recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t <= d.
        +recheck(t + $minute, r, k, d) :-
            recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t <= d.
        escalate(r, k) :- recheck(_, r, k, d), payments(r, _, _, _, "unknown"), now(t), t > d.
    }

    // once: a payment is sent to the bank at most one time
    do payout(key: text, ref: text, recipient: text, amount: numeric) once within "2 minutes" {
        // GUESS: bank.pay answers @{status: "paid" | "refused" | ..}
        let a = bank.pay(@{key: $key, to: $recipient, amount: $amount});
        send self.settled(ref, a.status);
    }

    do look(key: text, ref: text) retry 1 within "40 seconds" {
        // GUESS: bank.status answers @{status: "paid" | "not_known" | "refused"}
        let a = bank.status(@{key: $key});
        send self.settled(ref, a.status);
    }

    do bounced(address: text, ref: text) retry 5 within "2 minutes" {
        mail.send(@{to: $address, body: "The bank refused payment ${ref}. The money is back on the account.", key: $action.id});
    }

    do escalate(ref: text, key: text) retry 5 within "2 minutes" {
        mail.send(@{to: $duty, body: "Fate of payment ${ref} (key ${key}) is not known after an hour.", key: $action.id});
    }

    fn money() { return value(sql select amount from balance); }
    fn status_of(ref: text) { return value(sql select status from payments where ref = $ref); }
    fn key_of(ref: text) { return "${value(sql select number from owner)}/${ref}"; }

    fn doubt(ref: text) {
        let n = sql update payments set status = 'unknown' where ref = $ref and status = 'sent';
        if n == 1 {
            sql insert into recheck values (now() + $minute, $ref, ${key_of(ref)}, now() + $hour);
        }
    }
}

pub task pay(a: actor, ref: text, recipient: text, amount: numeric, address: text) {
    return call a.request(ref, recipient, amount, address);
}

test "too little money" {
    let a = account.new("A-1");
    send a.deposit(10);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(not r.accepted and r.reason == "not enough money");
    assert(ask a.money() == 10);
    assert(ask a.status_of("r1") == null);
}

test "the bank refuses" {
    let mails = @[];
    stub bank { fn pay(m) { return @{status: "refused"}; } }
    stub mail { fn send(m) { mails.push(m.to); return @{ok: true}; } }
    let a = account.new("A-1");
    send a.deposit(100);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(r.accepted and r.balance == 70);
    pass(interval("1 second"));
    assert(ask a.status_of("r1") == "refused");
    assert(ask a.money() == 100);
    assert(mails == @["ann@example.org"]);
}

test "not known at first, paid as it turns out" {
    let asked = 0;
    stub bank {
        fn pay(m) { fail("net", "connection lost", @{}); }
        fn status(m) {
            asked = asked + 1;
            if asked < 3 { return @{status: "not_known"}; }
            return @{status: "paid"};
        }
    }
    let a = account.new("A-1");
    send a.deposit(100);
    pass(interval("1 second"));
    let r = pay(a, "r1", "bob", 30, "ann@example.org");
    assert(r.accepted);
    pass(interval("1 second"));
    assert(ask a.status_of("r1") == "unknown");
    pass(interval("10 minutes"));
    assert(ask a.status_of("r1") == "paid");
    assert(ask a.money() == 70 and asked == 3);
}
$reeve$;

select test, ok, error->>'message' as message from payouts.test();
