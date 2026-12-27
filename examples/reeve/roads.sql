-- A relation as an argument, a set of rules over it.
-- From docs/reeve-brief.md.

create schema crm;
create table crm.roads (a text, b text, passable boolean, at timestamptz);
create table orders (id int, dest text);

create module roads as $reeve$
module roads;

pub fn recent(t: relation, days: int) {
    return sql select * from $t where at > now() - $days * interval '1 day';
}

pub rules routes(road: relation) {
    reach(a, b) :- road(a, b).
    reach(a, c) :- reach(a, b), road(b, c).
    degree(a, n) :- road(a, _), n = count : { road(a, _) }.
}

pub fn stuck(city: text) {
    let open = recent(table("crm.roads"), 7);
    let ok = routes(sql { select a, b from $open where passable }).reach;
    return sql select id, dest from orders o
        where not exists (select 1 from $ok r where r.a = $city and r.b = o.dest);
}
$reeve$;

insert into crm.roads values ('Riga', 'Tartu', true, now()), ('Tartu', 'Tallinn', true, now()), ('Riga', 'Vilnius', false, now());
insert into orders values (1, 'Tallinn'), (2, 'Vilnius');
select roads.stuck('Riga');
