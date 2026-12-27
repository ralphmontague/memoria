-- Goods go from one warehouse to another, all of a document's or none.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/a-opus.md).

create table stock (warehouse text, sku text, qty int, primary key (warehouse, sku));
create table moves (id bigint generated always as identity, src text, dst text, sku text, qty int, at timestamptz);

create module stock_moves as $reeve$
module stock_moves;

pub schema Item     { sku: text, qty: int }
pub schema Transfer { src: text, dst: text, items: [Item], remark: text? }

// Moves all items of the document or none. The table `moves` has no column for
// the remark: it is checked and goes no further.
pub fn transfer(msg: any) {
    let m = msg as Transfer;
    if m.src == m.dst {
        fail("bad_transfer", "source and destination are the same", @{warehouse: ${m.src}});
    }
    let bad = @[i for i in m.items if i.qty <= 0];
    if len(bad) > 0 {
        fail("bad_transfer", "a quantity must be positive", @{items: $bad});
    }

    // A sku may stand in several items: one row a sku from here on.
    let wanted = sql select sku, sum(qty)::int as qty from $m.items group by sku;

    // The rows of both sides are locked in one order, so that two transfers
    // in opposite directions do not block each other.
    // GUESS: FOR UPDATE is supported, and rows(..) may stand as a statement to run a query for its locks
    rows(sql select sku from stock
        where warehouse in ($m.src, $m.dst) and sku in (select sku from $wanted)
        order by warehouse, sku for update);

    let short = rows(sql select w.sku, coalesce(s.qty, 0) as there, w.qty as wanted
        from $wanted w left join stock s on s.warehouse = $m.src and s.sku = w.sku
        where coalesce(s.qty, 0) < w.qty
        order by w.sku);
    if len(short) > 0 {
        fail("too_little", "${m.src} has too little of ${len(short)} sku", @{src: ${m.src}, short: $short});
    }

    sql update stock s set qty = s.qty - w.qty
        from $wanted w where s.warehouse = $m.src and s.sku = w.sku;
    sql insert into stock (warehouse, sku, qty)
        select $m.dst, sku, qty from $wanted order by sku
        on conflict (warehouse, sku) do update set qty = stock.qty + excluded.qty;
    let ids = @[r.id for r in rows(sql insert into moves (src, dst, sku, qty, at)
        select $m.src, $m.dst, sku, qty, now() from $wanted order by sku
        returning id)];
    let moved = value(sql select coalesce(sum(qty), 0)::int from $wanted);
    return @{ids: $ids, moved: $moved};
}

fn attempt(msg: any) {
    try {
        let r = transfer(msg);
        return @{ok: true, ids: ${r.ids}, moved: ${r.moved}};   // GUESS: return inside try leaves the function and keeps what was written
    } catch e {
        return @{ok: false, kind: ${e.kind}, why: ${e.message}, data: ${e.data}};
    }
}

// One result for each document, in the order of the list.
pub fn transfer_each(list: [any]) {
    return @[attempt(d) for d in list];   // GUESS: a comprehension may call a function that writes, and goes in order
}

test "a transfer moves everything, or names every sku there is too little of" {
    sql insert into stock (warehouse, sku, qty) values ('test-a', 'A1', 5), ('test-a', 'B1', 1);

    let e = error_of(fn() {
        transfer(@{src: "test-a", dst: "test-b",
                   items: @[@{sku: "A1", qty: 2}, @{sku: "B1", qty: 3}, @{sku: "C1", qty: 1}]});
    });
    assert(e.kind == "too_little");
    // GUESS: == compares documents and arrays by content
    assert(e.data.short == @[@{sku: "B1", there: 1, wanted: 3}, @{sku: "C1", there: 0, wanted: 1}],
           "every short sku is named");
    assert(not exists(sql select 1 from stock where warehouse = 'test-b'), "nothing has moved");

    let r = transfer(@{src: "test-a", dst: "test-b", remark: "by van",
                       items: @[@{sku: "A1", qty: 2}, @{sku: "B1", qty: 1}, @{sku: "A1", qty: 1}]});
    assert(r.moved == 4);
    assert(count(sql select 1 from moves where src = 'test-a' and dst = 'test-b') == len(r.ids));
    assert(value(sql select qty from stock where warehouse = 'test-a' and sku = 'A1') == 2);
    assert(value(sql select qty from stock where warehouse = 'test-b' and sku = 'A1') == 3);
}

test "a transfer that fails does not stop the others" {
    sql insert into stock (warehouse, sku, qty) values ('test-a', 'A1', 5);
    let r = transfer_each(@[
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 2}]},
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 9}]},
        @{src: "test-a"},
        @{src: "test-a", dst: "test-b", items: @[@{sku: "A1", qty: 3}]}
    ]);
    assert(@[x.ok for x in r] == @[true, false, false, true]);
    assert(r[1].kind == "too_little");
    assert(r[1].data.short[0].there == 3);
    assert(value(sql select qty from stock where warehouse = 'test-b' and sku = 'A1') == 5);
}
$reeve$;

select test, ok, error->>'message' as message from stock_moves.test();
