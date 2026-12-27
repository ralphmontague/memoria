-- What a thing is made of, to any depth, by rules, and which parts have no price.
-- Written by Haiku from docs/reeve-brief.md alone (docs/reeve-trial/a-haiku.md).

create table part_of (whole text, part text, n int);
create table prices (part text, price numeric, at timestamptz);

create module parts as $reeve$
module parts;

// (a) The latest row of each part. GUESS: DISTINCT ON, as in PostgreSQL.
pub fn latest(r: relation) {
    return sql select distinct on (part) * from $r order by part, at desc;
}

// (b) The containment at any depth, as rules over a relation of part_of's form.
pub rules tree(w: relation) {
    inside(a, b) :- w(a, b, _).
    inside(a, c) :- inside(a, b), w(b, c, _).
}

// (b) All parts a whole contains, direct or not.
pub fn all_parts(whole: text) {
    let pairs = tree(table("part_of")).inside;
    return sql select b as part from $pairs where a = $whole;
}

// (c) for each whole in the list, its unpriced parts; wholes with none are left out.
fn unpriced_rel(parts: relation, wholes: [text]) {
    let pairs = tree(parts).inside;
    let priced = latest(table("prices"));
    // GUESS: unnest of an array of texts in FROM; array_agg gives a [text] field
    return rows(sql
        select w.whole, array_agg(x.b order by x.b) as missing
        from unnest($wholes) as w(whole)
        join $pairs x on x.a = w.whole
        where not exists (select 1 from $priced p where p.part = x.b)
        group by w.whole);
}

pub fn unpriced(wholes: [text]) {
    return unpriced_rel(table("part_of"), wholes);
}

// (d) The same, for another table of part_of's form.
pub fn unpriced_in(name: text, wholes: [text]) {
    return unpriced_rel(table(name), wholes);
}
$reeve$;

insert into part_of values ('bike', 'wheel', 2), ('wheel', 'spoke', 32), ('lamp', 'bulb', 1);
insert into prices values ('wheel', 20, now()), ('bulb', 1, now());
select parts.all_parts('bike');
select parts.unpriced('{bike,lamp}');
