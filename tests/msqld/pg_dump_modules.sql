-- A module of Reeve whose rules bring in texts of Deem's library (docs/deem-reeve-design.md, 4): they are the module's, and go where it goes. msqld's.
CREATE MODULE AS $$
module house;
const period = interval("1 minute");
pub actor room {
    pub event told(hot: bool);
    state hot(one: int);
    state log(what: text);
    rules {
        .use time
        .init hots = time.Held<int>(hot)
        hots.span($period).
        +hot(1) :- told("true").
        -hot(1) :- told("false").
        +log("a minute") :- hots.came(1, _).
    }
    pub fn logged() { return @[r.what for r in (sql select what from log)]; }
}
test "held" {
    let r = room.new();
    call r.told(true);
    pass("2 minutes");
    assert(ask r.logged() == @["a minute"], ask r.logged());
}
$$;
-- Its rules read a table, which a dump makes after the module.
CREATE TABLE module_rooms(id int PRIMARY KEY, heat int);
CREATE MODULE AS $$
module rooms;
pub rules cold(below: int) { of(r) :- module_rooms(id: r, heat: h), h < $below.  none(r) :- module_rooms(id: r, heat: null). }
$$;
INSERT INTO module_rooms VALUES (1, 15), (2, 25), (3, NULL);
