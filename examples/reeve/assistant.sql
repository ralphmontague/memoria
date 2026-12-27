-- An actor: a model with a memory.
-- From docs/reeve-brief.md.
-- Actors are not built yet: the definition is checked, and what needs one says so when it runs.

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
    on done(n, words) { sql delete from busy where n = $n; }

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
$reeve$;
