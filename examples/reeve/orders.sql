-- Documents checked by schemas, `match`, an error that undoes.
-- From docs/reeve-brief.md.

create table orders (id int, customer text, note text);
create table lines (order_id int, sku text, qty int, price numeric);
create table stock (sku text, amount int);

create module orders as $reeve$
module orders;

schema Item  { sku: text, qty: int, price: numeric }
schema Order { id: int, customer: text, items: [Item], note: text? }

fn take(sku: text, qty: int) {
    let n = sql update stock set amount = amount - $qty where sku = $sku and amount >= $qty;
    if n == 0 { fail("no_stock", "not enough of ${sku}", @{sku: $sku, wanted: $qty}); }
}

pub fn accept(msg: any) {
    match msg {
        @{kind: "order", body} => {
            let o = body as Order;
            sql insert into orders (id, customer, note) values ($o.id, $o.customer, $o.note);
            for i in o.items { take(i.sku, i.qty); }
            sql insert into lines (order_id, sku, qty, price) select $o.id, sku, qty, price from $o.items;
            return @{ok: true, total: ${value(sql select sum(qty * price) from $o.items)}};
        }
        @{kind: "cancel", id} => {
            for l in rows(sql delete from lines where order_id = $id returning sku, qty) {
                sql update stock set amount = amount + $l.qty where sku = $l.sku;
            }
            return @{ok: true};
        }
        other => { fail("bad_message", "unknown message", other); }
    }
}

test "an order without stock leaves nothing" {
    sql insert into stock values ('A1', 0);
    let e = error_of(fn() {
        accept(@{kind: "order", body: @{id: 1, customer: "Ann", items: @[@{sku: "A1", qty: 1, price: 2.0}]}});
    });
    assert(e.kind == "no_stock");
}
$reeve$;

select test, ok, error->>'message' as message from orders.test();

insert into stock values ('A1', 5);
select orders.accept('{"kind": "order", "body": {"id": 1, "customer": "Ann", "items": [{"sku": "A1", "qty": 2, "price": 2.5}]}}');
select * from stock;
select orders.accept('{"kind": "cancel", "id": 1}');
select * from stock;
