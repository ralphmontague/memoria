-- A relation filtered by a document, used by two functions.
-- Written by Opus from docs/reeve-brief.md alone (docs/reeve-trial/b-opus.md).

create table sales (id bigint, shop int, sku text, qty int, price numeric, at timestamptz);
create table shops (id int, name text, region text);

create module sales_report as $reeve$
module sales_report;

// Every filter may be missing. The days are whole days, both included.
// `least` is the least amount (qty * price) of one row.
pub schema Filters {
    region: text?,
    skus: [text]?,
    first: date?,
    last: date?,
    least: numeric?
}

// The sales that fit. The filters are checked here, the tables are read when the result is used.
pub fn matching(filters: any) {
    let f = filters as Filters;   // GUESS: `as` refuses a field that the schema does not have, and names it
    return sql select s.id, s.shop, s.sku, s.qty, s.price, s.at
        from sales s
        where ($f.region is null or s.shop in (select h.id from shops h where h.region = $f.region))
          and ($f.skus is null or s.sku = any($f.skus))
          and ($f.first is null or s.at >= $f.first::date)
          and ($f.last is null or s.at < $f.last::date + 1)
          and ($f.least is null or s.qty * s.price >= $f.least);
}

// @{total, count, best: @[@{name, total}, ..]}, at most three shops in `best`.
pub fn report(filters: any) {
    let fit = matching(filters);
    // The sales are read once; what follows works on one row a shop.
    let by_shop = keep(sql select s.shop, sum(s.qty * s.price) as total, count(*) as n
        from $fit s group by s.shop);   // GUESS: what keep() gives can stand in FROM like any relation
    let whole = row(sql select coalesce(sum(b.total), 0) as total, coalesce(sum(b.n), 0)::bigint as n
        from $by_shop b);
    let best = rows(sql select coalesce(h.name, 'shop ' || b.shop) as name, b.total
        from $by_shop b left join shops h on h.id = b.shop
        order by b.total desc nulls last, b.shop
        limit 3);
    return @{total: ${whole.total}, count: ${whole.n}, best: $best};
}

// Writes the totals by shop and day into the table `name`, making it if it is not there.
// A shop and day that the table has already gets the new total. Gives the number of rows written.
pub fn write_totals(filters: any, name: text) {
    let fit = matching(filters);
    let target = table(name);
    sql create table if not exists $target (   // GUESS: table(name) can stand where a statement names its table
        shop int, day date, total numeric not null, primary key (shop, day));
    let written = sql insert into $target (shop, day, total)   // GUESS: the same, in INSERT
        select s.shop, s.at::date, sum(s.qty * s.price)
        from $fit s
        group by s.shop, s.at::date
        on conflict (shop, day) do update set total = excluded.total;
    return written;
}

test "filters, the report and the totals by day" {
    // A region of the test's own, so that rows already in the tables do not matter.
    sql {
        insert into shops (id, name, region) values
            (-1, 'Harbour', 'test north'), (-2, 'Station', 'test north'), (-3, 'Hill', 'test south');
        insert into sales (id, shop, sku, qty, price, at) values
            (-1, -1, 'A', 2, 10, '2026-03-01 09:00'),
            (-2, -1, 'B', 1,  5, '2026-03-01 17:00'),
            (-3, -2, 'A', 3, 10, '2026-03-02 23:59'),
            (-4, -2, 'A', 1,  1, '2026-03-02 12:00'),
            (-5, -2, 'C', 1, 70, '2026-03-02 12:00'),
            (-6, -3, 'A', 9, 10, '2026-03-02 12:00'),
            (-7, -1, 'A', 1, 50, '2026-03-03 00:00');
    }
    let filters = @{
        region: "test north",
        skus: @["A", "B"],
        first: ${"2026-03-01" as date},
        last: ${"2026-03-02" as date},
        least: 5
    };

    assert(count(matching(filters)) == 3, "three sales fit");
    assert(count(matching(@{region: "test north"})) == 6, "missing filters do not filter");

    let r = report(filters);
    assert(r.total == 55 and r.count == 3, "the total and the number of rows");
    assert(len(r.best) == 2, "two shops sold something");
    assert(r.best[0].name == "Station" and r.best[0].total == 30, "the best shop is first");

    let none = report(@{region: "test nowhere"});
    assert(none.total == 0 and none.count == 0 and len(none.best) == 0, "nothing fits");

    assert(write_totals(filters, "test_totals_by_day") == 2, "two rows, one a shop and day");
    assert(write_totals(filters, "test_totals_by_day") == 2, "a second run writes the same rows");
    let written = table("test_totals_by_day");
    assert(value(sql select sum(total) from $written) == 55, "the second run did not double them");

    let e = error_of(fn() { matching(@{regoin: "test north"}); });
    assert(e != null, "an unknown filter is an error");
    assert(value(sql select $e.message like '%regoin%'), "the error names the filter");
}
$reeve$;

select test, ok, error->>'message' as message from sales_report.test();
