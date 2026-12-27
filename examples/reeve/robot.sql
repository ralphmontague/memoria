-- An actor: a robot's head.
-- From docs/reeve-brief.md.
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

create module robot as $reeve$
module robot;
use service llm;  use service arm;  use service speech;
const patience = interval("1500 ms");
schema Proposal { act: text, object: text }

pub actor head {
    pub event heard(id: int, who: text, words: text);
    pub event saw(o: text, kind: text, place: text, sure: int);
    event proposed(id: int, act: text, o: text);
    event arm_done(id: int);
    state at(o: text, kind: text, place: text);
    state thinks(id: int);
    state running(id: int, act: text, o: text);
    timer late(at: timestamptz, id: int);

    rules {
        .phase sense
        -at(o, k, p) :- saw(o, _, q, c), c >= 60, at(o, k, p), p != q.
        +at(o, k, p) :- saw(o, k, p, c), c >= 60.
        -thinks(j) :- heard(i, _, _), thinks(j), j < i.
        +thinks(i) :- heard(i, _, _).
        +late(t + $patience, i) :- heard(i, _, _), now(t).

        .phase judge
        danger(cat(o, " is near the arm")) :- at(o, "child", "table").
        refused(i, "I do not see it") :- proposed(i, _, o), !at(o, _, _).
        refused(i, "that is no longer asked") :- proposed(i, _, _), !thinks(i).
        refused(i, "the arm is busy") :- proposed(i, _, _), running(_, _, _).
        refused(i, w) :- proposed(i, _, _), danger(w).

        .phase act
        think(i, w, t) :- heard(i, w, t).
        move(i, a, o) :- proposed(i, a, o), !refused(i, _).
        +running(i, a, o) :- proposed(i, a, o), !refused(i, _).
        -thinks(i) :- proposed(i, _, _), thinks(i).
        -running(i, a, o) :- arm_done(i), running(i, a, o).
        -running(i, a, o) :- +danger(_), running(i, a, o).
        stop(i, w) :- +danger(w), running(i, _, _).
        speak(cat("I will not: ", w)) :- refused(_, w).
        speak("one moment") :- late(_, i), thinks(i).
        speak(cat("I do not know whether I did it: ", o)) :- move.unknown(_, _, o).
    }

    do think(id: int, who: text, words: text) retry 2 {
        let scene = rows(ask self.scene());
        let p = llm.answer(@{who: $who, words: $words, scene: $scene}) as Proposal;
        send self.proposed(id, p.act, p.object);
    }
    do move(id: int, act: text, o: text) once {
        arm.perform(@{id: $action.id, act: $act, object: $o});
        send self.arm_done(id);
    }
    do stop(id: int, why: text) retry 5 { arm.stop(@{why: $why}); }
    do speak(words: text) once { speech.say(@{text: $words}); }

    fn scene() { return sql select o, kind, place from at; }
}
$reeve$;
