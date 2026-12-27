-- What stored definitions name is a dependency: DROP refuses, CASCADE drops, renames are followed
-- (docs/sql-stored-expressions-design.md, S9).
CREATE FUNCTION f(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 * 2';
CREATE FUNCTION f(text) RETURNS text IMMUTABLE LANGUAGE sql AS 'SELECT $1 || ''!''';
CREATE FUNCTION d(int, int DEFAULT 10) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + $2';
CREATE FUNCTION v(VARIADIC int[]) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT array_length($1, 1)';
CREATE FUNCTION an(anyelement) RETURNS anyelement IMMUTABLE LANGUAGE sql AS 'SELECT $1';
CREATE FUNCTION nm(a int, b int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT a - b';
CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END';
-- Generated columns, indexes, WHEN, domains.
CREATE TABLE g (a int, b int GENERATED ALWAYS AS (f(a)) STORED);
DROP FUNCTION f(int);
CREATE TABLE i (a int, b text);
CREATE INDEX i_f ON i (f(a));
CREATE INDEX i_w ON i (a) WHERE f(a) > 0;
CREATE UNIQUE INDEX i_t ON i (f(b));
CREATE TABLE w (a int);
CREATE TRIGGER w_t BEFORE INSERT ON w FOR EACH ROW WHEN (f(new.a) > 0) EXECUTE FUNCTION tf();
CREATE DOMAIN dm AS int CHECK (f(VALUE) > 0);
CREATE DOMAIN dd AS int DEFAULT f(1);
CREATE TABLE ud (a dm, b dd);
CREATE TABLE c (a int CONSTRAINT c_ck CHECK (f(a) > 0), b int DEFAULT f(2));
DROP FUNCTION f(int);
DROP FUNCTION f(text);
DROP FUNCTION f(text) CASCADE;
\d i
-- Renames of an overload, of one with DEFAULTs, a VARIADIC, a polymorphic, named arguments.
CREATE FUNCTION f(text) RETURNS text IMMUTABLE LANGUAGE sql AS 'SELECT $1 || ''!''';
CREATE TABLE r (a int CHECK (d(a) > 0), b int DEFAULT v(1, 2, 3), c int DEFAULT an(5), e int DEFAULT nm(b => 1, a => 3),
                h int GENERATED ALWAYS AS (f(a)) STORED);
CREATE INDEX r_i ON r (d(a, 1), f(a)) WHERE v(a, a) = 2;
ALTER FUNCTION f(int) RENAME TO f2;
ALTER FUNCTION d(int, int) RENAME TO d2;
ALTER FUNCTION v(int[]) RENAME TO v2;
ALTER FUNCTION an(anyelement) RENAME TO an2;
ALTER FUNCTION nm(int, int) RENAME TO nm2;
\d r
INSERT INTO r (a) VALUES (1);
SELECT * FROM r;
INSERT INTO g VALUES (4);
SELECT * FROM g;
INSERT INTO w VALUES (3);
INSERT INTO ud VALUES (1);
INSERT INTO ud VALUES (-1);
SELECT * FROM ud;
\d i
SELECT pg_get_triggerdef(oid) FROM pg_trigger;
SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c' AND connamespace = 'public'::regnamespace ORDER BY 1;
DROP FUNCTION d2(int, int);
DROP FUNCTION an2(anyelement);
DROP FUNCTION v2(int[]);
DROP FUNCTION nm2(int, int);
-- An overload made later does not take a stored call over.
CREATE FUNCTION o(bigint) RETURNS text IMMUTABLE LANGUAGE sql AS 'SELECT ''big''';
CREATE TABLE ot (a int, b text DEFAULT o(1), c text GENERATED ALWAYS AS (o(a)) STORED);
CREATE VIEW ov AS SELECT o(1) AS x;
CREATE FUNCTION o(int) RETURNS text IMMUTABLE LANGUAGE sql AS 'SELECT ''int''';
INSERT INTO ot VALUES (1);
SELECT * FROM ot;
SELECT * FROM ov;
DROP FUNCTION o(int);
DROP FUNCTION o(bigint);
DROP FUNCTION o(bigint) CASCADE;
-- A schema change of a function.
CREATE SCHEMA z;
ALTER FUNCTION f2(int) SET SCHEMA z;
\d g
INSERT INTO g VALUES (5);
ALTER FUNCTION z.f2(int) SET SCHEMA public;
DROP FUNCTION f2(int) CASCADE;
\d g
\d i
\d w
\d c
\d r
SELECT typname FROM pg_type WHERE typname IN ('dm', 'dd') ORDER BY 1;
\d ud
-- Sequences.
CREATE SEQUENCE s;
CREATE TABLE sq (a int DEFAULT nextval('s'), b int CHECK (b <> 's'::regclass::oid::int));
CREATE VIEW sv AS SELECT 's'::regclass AS r;
CREATE VIEW sv2 AS SELECT last_value FROM s;
CREATE MATERIALIZED VIEW sm AS SELECT 's'::regclass::text AS r;
CREATE FUNCTION sf() RETURNS bigint LANGUAGE sql RETURN nextval('s');
CREATE FUNCTION sa(x bigint DEFAULT nextval('s')) RETURNS bigint LANGUAGE sql AS 'SELECT x';
CREATE DOMAIN sd AS int DEFAULT nextval('s');
CREATE TABLE sp (a int);
ALTER TABLE sp ENABLE ROW LEVEL SECURITY;
CREATE POLICY spp ON sp USING ('s'::regclass IS NOT NULL);
CREATE INDEX spi ON sp ((a <> 's'::regclass::oid::int));
CREATE TRIGGER spt BEFORE INSERT ON sp FOR EACH ROW WHEN ('s'::regclass IS NOT NULL) EXECUTE FUNCTION tf();
DROP SEQUENCE s;
DROP SEQUENCE s CASCADE;
\d sq
\d sp
\df s?
SELECT relname FROM pg_class WHERE relnamespace = 'public'::regnamespace AND relname LIKE 's%' ORDER BY 1;
-- A table named by a regclass constant.
CREATE TABLE tt (a int);
CREATE TABLE tu (a int DEFAULT 'tt'::regclass::oid::int);
CREATE VIEW tv AS SELECT 'tt'::regclass AS r;
DROP TABLE tt;
DROP TABLE tt CASCADE;
\d tu
