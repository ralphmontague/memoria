-- An actor: a model with a memory.
-- From docs/reeve-brief.md.

create module assistant as $reeve$
module assistant;
use service llm;

pub actor talk {
    pub event asked(n: int, words: text);
    event part(n: int, piece: text);
    event done(n: int, words: text);
    pub event stopped();
    pub state answer(n: int, words: text);
    state busy(n: int, words: text);

    on asked(n, words) {
        for b in rows(sql select n, words from busy) { cancel reply(b.n, b.words); }
        sql delete from busy;
        sql insert into busy values ($n, $words);
        sql insert into answer values ($n, '');
        do reply(n, words);
    }
    on part(n, piece) { sql update answer set words = words || $piece where n = $n; }
    on done(n, words) {
        sql delete from busy where n = $n;
        sql update answer set words = $words where n = $n;    // the parts of a try that broke off are in it
    }

    rules {
        -reply(n, w) :- stopped(), busy(n, w).
        -busy(n, w) :- stopped(), busy(n, w).
        -busy(n, w) :- reply.failed(n, w, _), busy(n, w).
    }

    do reply(n: int, words: text) retry 1 {
        let known = rows(sql select fact from facts order by similarity(fact, $words) desc limit 5);
        let all = "";
        for p in llm.stream(@{prompt: $words, facts: $known}) {
            send self.part(n, p.text);
            all = all || p.text;
        }
        sql insert into talks (question, answer) values ($words, $all);
        send self.done(n, all);
    }
}

test "an answer comes in parts, and once, though the line breaks" {
    sql create extension if not exists pg_trgm;
    sql { create table facts (fact text); create table talks (question text, answer text); }
    let tries = 0;
    stub llm {
        fn stream(p) {
            tries = tries + 1;
            if tries == 1 { return stream(@[@{text: "It is "}], fn() { fail("no_answer", "the line is dead"); }); }
            return stream(@[@{text: "It is "}, @{text: "noon."}]);
        }
    }
    let t = talk.new();
    send t.asked(1, "What is the time?");
    pass(interval("1 hour"));
    assert(value(sql select answer from talks) == "It is noon.");
    assert(value(sql select words from assistant.talk_answer where actor = $t) == "It is noon.");
}
$reeve$;
