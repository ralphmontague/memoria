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
-- SQL queries as incremental views; one's name sorts before those it reads, which are to be filled before it (series 14, R3).
CREATE MATERIALIZED VIEW app.by_boss WITH (incremental = true) AS SELECT "Who" AS b, count(*) AS n, max(note) AS note FROM app.bosses GROUP BY 1;
CREATE MATERIALIZED VIEW app.above WITH (incremental = true, fillfactor = 80) AS SELECT t.x, z.n FROM app.tops AS t LEFT JOIN app.by_boss AS z ON z.b + 1 = t.x;
CREATE UNIQUE INDEX by_boss_b ON app.by_boss (b);
COMMENT ON COLUMN app.by_boss.n IS 'how many';
CREATE MATERIALIZED VIEW app.not_yet WITH (incremental = true) AS SELECT x FROM app.above WITH NO DATA;
CREATE VIEW app.over_not_yet AS SELECT x + 1 AS y FROM app.not_yet;
-- A partition attached with its columns in another order.
CREATE TABLE app.parts (a int NOT NULL, b int, c int) PARTITION BY RANGE (a);
CREATE TABLE app.part (c int, gone int, b int, a int NOT NULL);
ALTER TABLE app.part DROP COLUMN gone;
CREATE VIEW app.of_part AS SELECT c, a FROM app.part;
CREATE MATERIALIZED VIEW app.sums WITH (incremental = true) AS SELECT b, sum(a) AS a FROM app.parts GROUP BY b;
INSERT INTO app.part (a, b, c) VALUES (11, 12, 13), (12, 12, 14);
ALTER TABLE app.parts ATTACH PARTITION app.part FOR VALUES FROM (10) TO (20);
