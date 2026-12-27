-- A stored definition of a temporary function or sequence: DROP refuses, CASCADE drops, renames are
-- followed (docs/sql-stored-expressions-design.md, S9).
CREATE FUNCTION pg_temp.f(x int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT x + 1';
CREATE TABLE d1 (a int DEFAULT pg_temp.f(5), b int CHECK (pg_temp.f(b) > 0));
CREATE INDEX d1i ON d1 (pg_temp.f(a));
CREATE TEMP TABLE d3 (a int DEFAULT pg_temp.f(5), b int CHECK (pg_temp.f(b) > 0));
CREATE INDEX d3i ON d3 (pg_temp.f(a));
CREATE DOMAIN dd AS int DEFAULT pg_temp.f(1) CHECK (pg_temp.f(VALUE) > 0);
DROP FUNCTION pg_temp.f(int);
ALTER FUNCTION pg_temp.f(int) RENAME TO f2;
\d d1
\d d3
INSERT INTO d1 DEFAULT VALUES;
INSERT INTO d3 DEFAULT VALUES;
DROP FUNCTION pg_temp.f2(int);
DROP FUNCTION pg_temp.f2(int) CASCADE;
\d d1
\d d3
-- Temporary sequences and tables named by constants.
CREATE TEMP SEQUENCE ts;
CREATE TEMP TABLE tq (a int DEFAULT nextval('ts'), b int DEFAULT 'ts'::regclass::oid::int);
CREATE TABLE pq (a int DEFAULT nextval('ts'));
CREATE TEMP VIEW tv AS SELECT 'ts'::regclass AS r, nextval('ts') AS n;
CREATE SEQUENCE ps;
CREATE TEMP TABLE tp (a int DEFAULT nextval('ps'));
\d tq
\d pq
DROP SEQUENCE ts;
ALTER SEQUENCE ts RENAME TO ts2;
\d tq
\d pq
INSERT INTO tq (b) VALUES (1);
INSERT INTO pq DEFAULT VALUES;
SELECT a FROM tq;
SELECT r FROM tv;
SELECT pg_get_viewdef('tv'::regclass);
DROP SEQUENCE ts2 CASCADE;
\d tq
\d pq
DROP SEQUENCE ps;
DISCARD TEMP;
\d pq
INSERT INTO pq VALUES (1);
DROP TABLE pq, d1;
