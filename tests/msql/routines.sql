-- msql's statement ends against psql's (tests/msql/psql-oracle.sh writes routines.expected
-- with psql): a SQL-standard body's BEGIN ATOMIC ... END holds its ';' (psqlscan.l's
-- begin_depth), CASE ... END inside it too; a transaction's BEGIN; does not.
CREATE TABLE t(a integer);
CREATE FUNCTION add_two(x integer) RETURNS integer LANGUAGE sql
BEGIN ATOMIC
  INSERT INTO t VALUES (x);
  SELECT CASE WHEN x > 0 THEN x + 2 ELSE 0 END;
END;
CREATE OR REPLACE PROCEDURE fill(n integer) LANGUAGE sql
BEGIN ATOMIC
  INSERT INTO t VALUES (n);
  INSERT INTO t VALUES (n + 1);
END;
CREATE FUNCTION quoted() RETURNS integer LANGUAGE sql AS $$ SELECT 1; $$;
begin;
SELECT add_two(5);
CALL fill(10);
commit;
SELECT a, CASE WHEN a > 5 THEN 'big' ELSE 'small' END AS size FROM t ORDER BY a;
SELECT quoted();
