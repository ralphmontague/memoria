-- What a thing is made of, to any depth, by rules, and which parts have no price.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/a-opus.md).

create table part_of (whole text, part text, n int);
create table prices (part text, price numeric, at timestamptz);

create module parts as $reeve$
module parts;

// (a) The latest row of each part, of any relation with the columns `part` and `at`.
pub fn latest(t: relation) {
    return sql select distinct on (part) * from $t order by part, at desc nulls last;
}

// (b) What the wanted wholes contain at any depth. A cycle in the data does no harm.
pub rules inside(wanted: relation, piece: relation) {
    has(whole, part) :- wanted(whole), piece(whole, part).
    has(whole, part) :- has(whole, middle), piece(middle, part).
}

// (b) for one whole: a relation with the column `part`.
pub fn parts_of(whole: text) {
    let has = inside(sql { select $whole as whole }, sql { select whole, part from part_of }).has;
    return sql select part from $has;
}

// (c)
pub fn unpriced(wholes: [text]) {
    return unpriced_in("part_of", wholes);
}

// (d) `name` is a table of the form of `part_of`.
pub fn unpriced_in(name: text, wholes: [text]) {
    let pieces = table(name);
    // GUESS: an array of texts is a text[] in SQL, so unnest takes it
    let has = inside(sql { select w as whole from unnest($wholes::text[]) as w },
                     sql { select whole, part from $pieces }).has;
    let price = latest(table("prices"));
    // GUESS: a text[] column comes back as an array in the document
    return rows(sql select h.whole, array_agg(h.part order by h.part) as missing
        from $has h
        where not exists (select 1 from $price p where p.part = h.part and p.price is not null)
        group by h.whole
        order by h.whole);
}

test "the latest row of each part counts" {
    let t = @[@{part: "a", price: 1, at: ${now() - interval("1 day")}},
              @{part: "a", price: 2, at: ${now()}},
              @{part: "b", price: 3, at: ${now()}}];
    let l = latest(sql select * from $t);
    assert(count(l) == 2);
    assert(value(sql select price from $l where part = 'a') == 2);
}

test "parts without a price are found at any depth, in any table" {
    sql {
        insert into part_of (whole, part, n) values
            ('test-bike', 'test-wheel', 2), ('test-wheel', 'test-spoke', 32), ('test-lamp', 'test-bulb', 1);
        insert into prices (part, price, at) values ('test-wheel', 40, now()), ('test-bulb', 2, now());
        create table test_part_of (whole text, part text, n int);
        insert into test_part_of values ('test-cart', 'test-axle', 1);
    }
    assert(count(parts_of("test-bike")) == 2);
    assert(unpriced(@["test-bike", "test-lamp"]) == @[@{whole: "test-bike", missing: @["test-spoke"]}]);
    assert(unpriced_in("test_part_of", @["test-cart"]) == @[@{whole: "test-cart", missing: @["test-axle"]}]);
}
$reeve$;

select test, ok, error->>'message' as message from parts.test();
