-- Bad lines are noted and do not stop the others.
-- From docs/reeve-brief.md.

create module imports as $reeve$
module imports;

schema Person { email: text, born: date, tags: [text] }

pub fn prepare() {
    sql {
        create table if not exists people (email text primary key, born date, tags text[]);
        create table if not exists rejected (line int, why text, data jsonb);
    }
}

pub fn load(lines: [any], limit: int) {
    let bad = 0;
    for i in 0..len(lines) {
        try {
            let p = lines[i] as Person;
            sql insert into people values ($p.email, $p.born, $p.tags)
                on conflict (email) do update set born = excluded.born, tags = excluded.tags;
        } catch e {
            bad = bad + 1;
            sql insert into rejected values (${i + 1}, $e.message, ${lines[i]});
            if bad > limit { fail("too_many", "more than ${limit} bad lines", @{at: ${i + 1}}); }
        }
    }
    return @{read: ${len(lines)}, bad: $bad};
}
$reeve$;

select imports.prepare();
select imports.load('[{"email": "a@b", "born": "2000-01-02", "tags": ["x"]}, {"email": "c"}]', 5);
select * from people;
select * from rejected;
