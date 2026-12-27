-- An actor: a clerk who reminds of an unpaid order.
-- From docs/reeve-brief.md.
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create module shop as $reeve$
module shop;
use service mail;
const period = interval("3 days");

pub actor clerk {
    pub event placed(id: int, amount: numeric, address: text);
    pub event paid(id: int);
    pub state open(id: int, amount: numeric, address: text);
    state undelivered(address: text);
    timer remind(at: timestamptz, id: int);

    on placed(id, amount, address) {
        if amount <= 0 { reject("the amount must be positive"); }
        if exists(sql select 1 from open where id = $id) { reject("order ${id} is there already"); }
        reply(@{total: ${debt() + amount}});
    }

    rules {
        +open(i, s, a) :- placed(i, s, a).
        +remind(t + $period, i) :- placed(i, _, _), now(t).
        -open(i, s, a) :- paid(i), open(i, s, a).
        letter(a, cat("Still open: ", to_string(i))) :- remind(_, i), open(i, _, a).
        +remind(t + $period, i) :- remind(_, i), open(i, _, _), now(t).
        +undelivered(a) :- letter.failed(a, _, _).
    }

    do letter(address: text, body: text) retry 3 {
        mail.send(@{to: $address, body: $body, key: $action.id});
    }

    pub fn debt() { return value(sql select coalesce(sum(amount), 0) from open); }
}

pub task place(c: actor, id: int, amount: numeric, address: text) {
    let r = call c.placed(id, amount, address);
    return r.total;
}

test "a letter after three days, none after payment" {
    let sent = @[];
    stub mail { fn send(m) { sent.push(m.to); return @{ok: true}; } }
    let c = clerk.new();
    assert(place(c, 1, 10.50, "ann@example.org") == 10.50);
    pass(interval("4 days"));
    assert(sent == @["ann@example.org"]);
    send c.paid(1);
    pass(interval("10 days"));
    assert(len(sent) == 1 and ask c.debt() == 0);
}
$reeve$;

select test, ok, error->>'message' as message from shop.test();
