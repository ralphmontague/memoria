-- An actor: a house whose sensors fall silent, rules with exceptions, and the answer to "why".
-- From docs/reeve-brief.md.

create table call (room text, why text);

create module house as $reeve$
module house;
const long = interval("10 minutes");

pub actor watcher {
    pub event room(name: text, kind: text);
    pub event told(room: text, hot: bool);
    pub event silent(room: text);
    state rooms(name: text, kind: text);
    pub state hot(room: text) open;

    rules {
        .use time
        .phase know
        +rooms(r, k) :- room(r, k).

        // Hot, not hot, or not known: a silent sensor takes back what it said.
        +hot(r) :- told(r, "true").
        +!hot(r) :- told(r, "false").
        -hot(r) :- silent(r).
        may hot(r) :- rooms(r, _).

        // One word for each room; where two rules say different ones, the one that is over the other counts.
        .decl care(room: text, what: text) key room
        usual: care(r, "call") :- rooms(r, _).
        sauna: care(r, "leave") :- rooms(r, "sauna").
        .over sauna usual

        .init heat = time.Held<text>(hot)
        heat.span($long).
        warn(r, "hot for ten minutes") :- heat.came(r, _), care(r, "call").

        .phase look
        warn(r, "the sensor is silent, have a look") :- silent(r), gap hot(r), care(r, "call").
    }

    do warn(room: text, why: text) retry 3 { sql insert into call values ($room, $why); }
}

test "a hot kitchen is told of, a hot sauna is not" {
    let w = watcher.new();
    send w.room("kitchen", "room");
    send w.room("bath", "sauna");
    send w.told("kitchen", true);
    send w.told("bath", true);
    pass(interval("9 minutes"));
    assert(count(sql select from call) == 0);
    pass(interval("2 minutes"));
    assert(rows(sql select room, why from call) == @[@{room: "kitchen", why: "hot for ten minutes"}]);
    let why = value(sql select reeve_actor_why($w, 'care("bath", _)'));
    assert(strpos(why, "'sauna' is over 'usual'") > 0, why);
}

test "silence is not cold" {
    let w = watcher.new();
    send w.room("hall", "room");
    send w.told("hall", true);
    pass(interval("5 minutes"));
    send w.silent("hall");
    pass(interval("1 hour"));
    assert(value(sql select why from call) == "the sensor is silent, have a look");
    send w.told("hall", false);
    pass(interval("1 minute"));
    let why = value(sql select reeve_actor_why($w, 'hot("hall")'));
    assert(strpos(why, "!hot(\"hall\")") > 0, why);
}
$reeve$;

select test, ok, error->>'message' as message from house.test();
