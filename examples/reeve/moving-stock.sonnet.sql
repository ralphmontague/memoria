-- Goods go from one warehouse to another, all of a document's or none.
-- Written by Sonnet from docs/reeve-brief.md alone (docs/reeve-trial/a-sonnet.md).

create table stock (warehouse text, sku text, qty int, primary key (warehouse, sku));
create table moves (id bigint generated always as identity, src text, dst text, sku text, qty int, at timestamptz);

create module warehouse as $reeve$
module warehouse;

pub schema Line { sku: text, qty: int }
pub schema Move { src: text, dst: text, items: [Line], remark: text? }

/* All items or none. `moves` has no column for the remark, so it is checked and not stored. */
pub fn move_stock(doc: any) {
    let m = doc as Move;
    if m.src == m.dst { fail("bad_move", "source and destination are the same", @{at: ${m.src}}); }
    if len(m.items) == 0 { fail("bad_move", "no items", @{}); }        // GUESS: `@{}` is the empty document
    for i in m.items {
        if i.qty <= 0 { fail("bad_move", "quantity of ${i.sku} must be positive", @{sku: ${i.sku}, qty: ${i.qty}}); }
    }

    // One line a sku, in a fixed order, so that two moves lock rows in the same order.
    let wanted = sql select sku, sum(qty)::int as qty from $m.items group by sku order by sku;

    let lacking = @[];                                                  // GUESS: `@[]` is the empty array
    let ids = @[];
    let pieces = 0;
    for w in wanted {
        let n = sql update stock set qty = qty - $w.qty
            where warehouse = $m.src and sku = $w.sku and qty >= $w.qty;
        if n == 0 {
            let have = value(sql select coalesce(
                (select qty from stock where warehouse = $m.src and sku = $w.sku), 0));
            lacking = @[..$lacking, @{sku: ${w.sku}, have: $have, wanted: ${w.qty}}];
        } else {
            sql insert into stock (warehouse, sku, qty) values ($m.dst, $w.sku, $w.qty)
                on conflict (warehouse, sku) do update set qty = stock.qty + excluded.qty;
            let id = value(sql insert into moves (src, dst, sku, qty, at)
                values ($m.src, $m.dst, $w.sku, $w.qty, now()) returning id);
            ids = @[..$ids, $id];
            pieces = pieces + w.qty;
        }
    }
    // The error undoes what was moved for the other skus.
    if len(lacking) > 0 {
        fail("no_stock", "not enough stock in ${m.src}", @{src: ${m.src}, lacking: $lacking});
    }
    return @{ids: $ids, pieces: $pieces};
}

pub fn move_many(docs: [any]) {
    let out = @[];
    for i in 0..len(docs) {
        try {
            let r = move_stock(docs[i]);
            out = @[..$out, @{index: $i, ok: true, result: $r}];
        } catch e {
            out = @[..$out, @{index: $i, ok: false, kind: ${e.kind}, why: ${e.message}, data: ${e.data}}];
        }
    }
    return out;
}

test "a move with too little stock names every short sku and moves nothing" {
    sql insert into stock values ('north', 'A', 5), ('north', 'B', 1), ('north', 'C', 9);
    let e = null;                                                       // GUESS: `null` literal
    try {
        move_stock(@{src: "north", dst: "south", items: @[
            @{sku: "C", qty: 2}, @{sku: "A", qty: 6}, @{sku: "B", qty: 2}]});
    } catch x {
        e = x;                                                          // GUESS: an error can be kept in a variable
    }
    assert(e != null, "the move went");
    assert(e.kind == "no_stock", "wrong kind");
    assert(len(e.data.lacking) == 2, "both short skus are listed");
    assert(e.data.lacking[0].sku == "A" and e.data.lacking[0].have == 5 and e.data.lacking[0].wanted == 6, "A");
    assert(e.data.lacking[1].sku == "B" and e.data.lacking[1].have == 1 and e.data.lacking[1].wanted == 2, "B");
    assert(value(sql select qty from stock where warehouse = 'north' and sku = 'C') == 9, "C did not move");
    assert(not exists(sql select 1 from stock where warehouse = 'south'), "nothing arrived");
}

test "a failed move does not stop the others" {
    sql insert into stock values ('north', 'A', 5);
    let r = move_many(@[
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 2}]},
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 100}]},
        @{src: "north", dst: "south", items: @[@{sku: "A", qty: 3}], remark: "rest"}]);
    assert(r[0].ok and not r[1].ok and r[2].ok, "first and third went");
    assert(r[1].kind == "no_stock", "why the second did not");
    assert(value(sql select qty from stock where warehouse = 'south' and sku = 'A') == 5, "arrived");
    assert(value(sql select qty from stock where warehouse = 'north' and sku = 'A') == 0, "left");
}
$reeve$;

select test, ok, error->>'message' as message from warehouse.test();
