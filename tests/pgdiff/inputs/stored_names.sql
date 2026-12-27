-- docs/sql-stored-expressions-design.md, S8: a stored definition means the same under any search path.
\set VERBOSITY terse
CREATE SCHEMA z;
CREATE SCHEMA w;

-- 1. All of it in public, used under paths without public.
CREATE SEQUENCE s1;
CREATE FUNCTION pf(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + 1';
CREATE FUNCTION pd(int, int DEFAULT 10) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + $2';
CREATE FUNCTION pv(VARIADIC int[]) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT cardinality($1)';
CREATE TYPE mood AS ENUM ('sad', 'ok');
CREATE TABLE ser (id serial, b int);
CREATE TABLE p1 (a int DEFAULT nextval('s1'), b int DEFAULT pf(1), c mood DEFAULT 'ok'::mood, d int DEFAULT pd(1),
                 CHECK (pf(b) > 0), g int GENERATED ALWAYS AS (pf(b)) STORED,
                 h mood[] DEFAULT ARRAY['ok'::mood, 'sad'::mood], CHECK (b <> 's1'::regclass::oid::bigint));
CREATE INDEX p1_i ON p1 (pf(a)) WHERE pf(b) > 0;
CREATE TABLE p9 (a int);
CREATE POLICY po9 ON p9 USING (pf(a) > 0 AND a IN (SELECT pf(b) FROM p1)) WITH CHECK (pf(a) > 0);
CREATE DOMAIN dom AS int DEFAULT nextval('s1') CHECK (pf(VALUE) > 0);
CREATE TABLE p2 (a dom, m mood);
CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN NEW.d := 100; RETURN NEW; END';
CREATE TRIGGER tr BEFORE INSERT ON p1 FOR EACH ROW WHEN (pf(NEW.b) > 100 AND 'ok'::mood = NEW.c) EXECUTE FUNCTION tf();
CREATE VIEW pv1 AS SELECT pf(1) AS x, 'ok'::mood AS m, 's1'::regclass::oid::bigint <> 0 AS r, nextval('s1') > 0 AS n;
CREATE FUNCTION pb() RETURNS bigint LANGUAGE sql RETURN pf(1) + nextval('s1') - currval('s1');
CREATE FUNCTION pa(x int DEFAULT pf(5), y mood DEFAULT 'sad'::mood) RETURNS text LANGUAGE sql AS 'SELECT x || y::text';
CREATE TABLE part (a int, b int) PARTITION BY RANGE (pf(a));
CREATE TABLE part1 PARTITION OF part FOR VALUES FROM (0) TO (100);
INSERT INTO p1 DEFAULT VALUES;
SELECT * FROM p1;
SET search_path TO z;
INSERT INTO public.ser (b) VALUES (1) RETURNING *;
INSERT INTO public.p1 DEFAULT VALUES;
INSERT INTO public.p1 (b) VALUES (200), (2);
INSERT INTO public.p1 (b) VALUES (-5);
SELECT * FROM public.p1 ORDER BY a;
INSERT INTO public.p2 DEFAULT VALUES;
SELECT count(*) FROM public.p2;
SELECT * FROM public.pv1;
SELECT public.pb(), public.pa(), public.pa(1);
INSERT INTO public.part VALUES (1, 2), (3, 4);
SELECT * FROM public.part1 ORDER BY a;
UPDATE public.p1 SET b = 3 WHERE public.pf(b) = 2;
CREATE TABLE lk (LIKE public.p1 INCLUDING ALL);
INSERT INTO lk (a) VALUES (1);
SELECT * FROM lk;
INSERT INTO public.p1 (a) VALUES (-3) ON CONFLICT DO NOTHING;

-- What is shown: public's names bare while it is on the path.
CREATE VIEW public.defs AS
  SELECT 1 AS k, adrelid::regclass::text || ' ' || adnum AS o, pg_get_expr(adbin, adrelid) AS d FROM pg_attrdef
  UNION ALL SELECT 2, conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c' AND connamespace <> 'information_schema'::regnamespace
  UNION ALL SELECT 3, tgname, pg_get_triggerdef(oid) FROM pg_trigger WHERE NOT tgisinternal
  UNION ALL SELECT 4, indexrelid::regclass::text, pg_get_indexdef(indexrelid) FROM pg_index WHERE indexrelid::regclass::text ~ '(_i|_idx)$'
  UNION ALL SELECT 5, proname, pg_get_function_arguments(oid) FROM pg_proc WHERE proname IN ('pa', 'pd')
  UNION ALL SELECT 7, polname, pg_get_expr(polwithcheck, polrelid) FROM pg_policy WHERE polwithcheck IS NOT NULL
  UNION ALL SELECT 6, partrelid::regclass::text, pg_get_partkeydef(partrelid) FROM pg_partitioned_table;
SELECT * FROM public.defs ORDER BY k, o COLLATE "C", d COLLATE "C";
SELECT pg_get_viewdef('public.pv1'::regclass);
SELECT pg_get_functiondef('public.pb'::regproc);
SET search_path TO public;
INSERT INTO p2 VALUES (-4, 'ok');
SELECT * FROM defs ORDER BY k, o COLLATE "C", d COLLATE "C";
SELECT pg_get_viewdef('pv1'::regclass);
SELECT pg_get_functiondef('pb'::regproc);
SET search_path TO '';
INSERT INTO public.ser (b) VALUES (2) RETURNING *;
INSERT INTO public.p1 (b) VALUES (7) RETURNING b, c, d, g, h;

-- 2. Named by a path that the other sessions do not have.
SET search_path TO z, public;
CREATE SEQUENCE s1;
CREATE SEQUENCE w.s1;
CREATE FUNCTION zf(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 * 2';
CREATE FUNCTION pf(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 * 1000';
CREATE TYPE color AS ENUM ('red', 'blue');
CREATE TABLE w.d1 (a int DEFAULT nextval('s1'), b int DEFAULT zf(1), c color DEFAULT 'red'::color, d int DEFAULT pf(1));
CREATE TABLE w.d2 (a int CHECK (zf(a) > 0));
CREATE TABLE d3 (a bigint, CHECK (a <> 's1'::regclass::oid::bigint));
CREATE TABLE w.d5 (a int, g int GENERATED ALWAYS AS (zf(a)) STORED);
CREATE TABLE w.d6 (a int);
CREATE INDEX ON w.d6 (zf(a));
CREATE VIEW w.v7 AS SELECT zf(1) AS x, 'blue'::color AS m, 's1'::regclass::oid::bigint <> 0 AS r, pf(1) AS y;
CREATE MATERIALIZED VIEW w.m7 AS SELECT zf(1) AS x, 'blue'::color AS m;
CREATE FUNCTION w.b8() RETURNS bigint LANGUAGE sql RETURN nextval('s1') * 0 + zf(4);
CREATE FUNCTION w.a8(x int DEFAULT zf(8)) RETURNS int LANGUAGE sql AS 'SELECT x';
CREATE FUNCTION w.t8() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN NEW.a := NEW.a + 1; RETURN NEW; END';
CREATE TABLE w.d8 (a int);
CREATE TRIGGER tr BEFORE INSERT ON w.d8 FOR EACH ROW WHEN (zf(NEW.a) > 1) EXECUTE FUNCTION w.t8();
CREATE TABLE w.d9 (a int);
CREATE POLICY po ON w.d9 USING (zf(a) > 0 AND 's1'::regclass IS NOT NULL);
CREATE DOMAIN w.dom AS int DEFAULT nextval('s1') CHECK (zf(VALUE) > 0);
CREATE TABLE w.d11 (a int);
ALTER TABLE w.d11 ALTER a SET DEFAULT nextval('s1');
ALTER TABLE w.d11 ADD CONSTRAINT ck CHECK (zf(a) > 0);
ALTER TABLE w.d11 ADD b int DEFAULT zf(3);
SET search_path TO public;
INSERT INTO w.d1 DEFAULT VALUES;
SELECT b, c, d FROM w.d1;
INSERT INTO w.d2 VALUES (1);
INSERT INTO w.d2 VALUES (-1);
INSERT INTO w.d5 VALUES (1) RETURNING *;
INSERT INTO w.d6 VALUES (1);
INSERT INTO w.d8 VALUES (1) RETURNING *;
INSERT INTO w.d11 DEFAULT VALUES;
SELECT b FROM w.d11;
SELECT * FROM w.v7;
SELECT * FROM w.m7;
REFRESH MATERIALIZED VIEW w.m7;
SELECT w.b8(), w.a8();
SELECT 1::w.dom;
SELECT pg_get_expr(polqual, polrelid) FROM pg_policy;
SELECT qual FROM pg_policies;

-- 3. Renamed: all of them follow.
ALTER SEQUENCE z.s1 RENAME TO s1b;
ALTER FUNCTION z.zf(int) RENAME TO zfb;
INSERT INTO w.d1 DEFAULT VALUES;
SELECT b, c, d FROM w.d1;
INSERT INTO w.d2 VALUES (1);
INSERT INTO w.d5 VALUES (2) RETURNING *;
INSERT INTO w.d6 VALUES (1);
INSERT INTO w.d8 VALUES (1) RETURNING *;
INSERT INTO w.d11 DEFAULT VALUES;
SELECT * FROM w.v7;
REFRESH MATERIALIZED VIEW w.m7;
SELECT w.b8();
SELECT 1::w.dom;
SELECT * FROM defs WHERE o LIKE 'w.%' OR o = 'tr' ORDER BY k, o COLLATE "C", d COLLATE "C";
SELECT pg_get_viewdef('w.v7'::regclass);
SELECT pg_get_functiondef('w.b8'::regproc);

-- 4. A name of several functions, of a built-in, of a temporary object.
CREATE FUNCTION ov(int) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'int'$$;
CREATE FUNCTION ov(text) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'text'$$;
CREATE FUNCTION z.ov(mood) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'mood'$$;
CREATE FUNCTION length(mood) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT 42';
SET search_path TO public, z;
CREATE TABLE o1 (a int, b text DEFAULT ov(1), c text DEFAULT ov('x'::text), d text DEFAULT ov('ok'::mood), e int DEFAULT length('ok'::mood),
                 f int DEFAULT length('four'), g int DEFAULT pv(1, 2, 3));
SET search_path TO w;
INSERT INTO public.o1 (a) VALUES (1) RETURNING *;
SET search_path TO public;
CREATE TEMP SEQUENCE ts;
CREATE TEMP TABLE tt (a int DEFAULT nextval('ts'), b int DEFAULT pf(1));
SET search_path TO w;
INSERT INTO tt DEFAULT VALUES RETURNING *;
SET search_path TO public;

-- 5. Conflicts found by an index's expression, its names bare or with a schema.
CREATE TABLE u1 (a int, b int);
CREATE UNIQUE INDEX u1_i ON u1 (pf(a)) WHERE pf(b) > 0;
INSERT INTO u1 VALUES (1, 1);
INSERT INTO u1 VALUES (1, 1) ON CONFLICT (pf(a)) WHERE pf(b) > 0 DO UPDATE SET b = 5;
INSERT INTO u1 VALUES (1, 1) ON CONFLICT (public.pf(a)) WHERE public.pf(b) > 0 DO UPDATE SET b = u1.b + 1;
SELECT * FROM u1;
CREATE TABLE c1 (a int, CONSTRAINT k CHECK (pf(a) > 0)) PARTITION BY LIST (a);
CREATE TABLE c1a PARTITION OF c1 (CONSTRAINT k CHECK (pf(a) > 0)) FOR VALUES IN (1);
CREATE INDEX ON c1 (pf(a));
SELECT indexname, indexdef FROM pg_indexes WHERE tablename LIKE 'c1%' ORDER BY 1;

-- 6. Names that need quotes.
CREATE TYPE "My T" AS ENUM ('a', 'b');
CREATE SCHEMA "Z z";
CREATE FUNCTION "Fn X"(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + 1';
CREATE FUNCTION "Z z"."Fn X"(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + 2';
CREATE TYPE "Z z"."T y" AS ENUM ('a', 'b');
CREATE TABLE q1 (x "My T" DEFAULT 'a'::"My T", y int CHECK ("Fn X"(y) > 0), z int CHECK ("Z z"."Fn X"(z) > 0), w "Z z"."T y" DEFAULT 'b'::"Z z"."T y");
CREATE INDEX ON q1 ("Fn X"(y));
CREATE INDEX ON q1 ("Z z"."Fn X"(y));
CREATE TABLE q2 (LIKE q1 INCLUDING ALL);
INSERT INTO q2 (y, z) VALUES (1, 1) RETURNING *;
CREATE VIEW qv AS SELECT 'a'::"My T" AS a, "Fn X"(1) AS f, 'b'::"Z z"."T y" AS t, "Z z"."Fn X"(1) AS g;
SELECT * FROM qv;
SELECT pg_get_viewdef('qv'::regclass);
SELECT indexname, indexdef FROM pg_indexes WHERE tablename LIKE 'q_' ORDER BY 1;
SELECT * FROM defs WHERE o LIKE 'q_ %' OR o LIKE 'q\__%' ORDER BY k, o COLLATE "C", d COLLATE "C";
