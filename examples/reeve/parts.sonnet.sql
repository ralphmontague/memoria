-- What a thing is made of, to any depth, by rules, and which parts have no price.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/a-sonnet.md).

create table part_of (whole text, part text, n int);
create table prices (part text, price numeric, at timestamptz);

create module parts as $reeve$
module parts;

/* (a) The latest row of each part, all columns kept. */
pub fn latest(t: relation) {
    return sql select distinct on (part) * from $t order by part, at desc;
}

/* (b) All (whole, part) pairs, at any depth, for the wholes in `root`. A cycle ends by itself. */
pub rules inside(root: relation, edge: relation) {
    within(whole, part) :- root(whole), edge(whole, part).
    within(whole, part) :- within(whole, mid), edge(mid, part).
}

pub fn parts_of(whole: text) {
    let found = inside(sql { select $whole::text as whole }, sql { select whole, part from part_of }).within;
    return sql select part from $found;
}

fn unpriced_in(edges: relation, wholes: [text]) {
    if len(wholes) == 0 { return @[]; }
    let asked = @[@{whole: $w} for w in wholes];
    let found = inside(sql { select whole from $asked },
                       sql { select whole, part from $edges }).within;
    let last = latest(sql { select part, price, at from prices });
    // GUESS: an SQL array becomes an array in the document
    return rows(sql
        select f.whole, array_agg(f.part order by f.part) as missing
        from $found f
        where not exists (select 1 from $last p where p.part = f.part and p.price is not null)
        group by f.whole
        order by f.whole);
}

/* (c) */
pub fn unpriced(wholes: [text]) {
    return unpriced_in(sql { select * from part_of }, wholes);
}

/* (d) The same on another table of the form of part_of. */
pub fn unpriced_from(name: text, wholes: [text]) {
    return unpriced_in(table(name), wholes);
}
$reeve$;

insert into part_of values ('bike', 'wheel', 2), ('wheel', 'spoke', 32), ('lamp', 'bulb', 1);
insert into prices values ('wheel', 20, now()), ('bulb', 1, now());
select parts.parts_of('bike');
select parts.unpriced('{bike,lamp}');
