-- Datalog programs as views, for pg_dump_test.py, after pg_dump_schema.sql.
CREATE TABLE app.boss (who int NOT NULL, under int NOT NULL, note text);
INSERT INTO app.boss VALUES (1, 2, 'x'), (2, 3, NULL);
CREATE VIEW app.colleagues AS DATALOG $$
    .table app.emp(id, dept_id not null, first or "?")   // of one department
    .decl colleagues(a: symbol, b: symbol)
    .output colleagues
    colleagues(a, b) :- emp(x, d, a), emp(y, d, b), x != y.
$$;
CREATE VIEW public.heads(person, head) AS DATALOG $$
    .table app.boss(who, under)
    .decl heads(a: number, b: number) .output heads
    heads(a, b) :- boss(a, b).
    heads(a, c) :- heads(a, b), boss(b, c).
$$;
CREATE MATERIALIZED VIEW app."Heads" AS DATALOG $$
    .table public.heads(person, head as "Head") .table app.colleagues as c(a, b)
    .decl r(n: number, c: number) .output r
    r(n, c) :- heads(n, _), c = count : { c(_, _) }.
$$;
CREATE MATERIALIZED VIEW app.chain(low, high) WITH (incremental = true) AS DATALOG $$
    .table app.boss(who, under)
    .decl chain(a: number, b: number) .output chain
    chain(a, b) :- boss(a, b).
    chain(a, c) :- chain(a, b), boss(b, c).
$$;
CREATE MATERIALIZED VIEW app.tops WITH (incremental = true) AS DATALOG $$
    .table app.chain(low, high) .decl t(x: number) .output t
    t(b) :- chain(_, b), !chain(b, _).
$$;
INSERT INTO app.boss VALUES (3, 4, 'y');
REFRESH MATERIALIZED VIEW app."Heads";
CREATE VIEW app.words AS DATALOG '.decl w(x: symbol) .output w w("$$ it''s \\ a \"word\"").';
-- The names are other ones by the time of the dump.
ALTER TABLE app.boss RENAME who TO "Who";
ALTER TABLE app.boss RENAME under TO led_by;
ALTER TABLE app.boss RENAME TO bosses;
