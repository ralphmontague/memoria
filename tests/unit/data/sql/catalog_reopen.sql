-- A store of each kind of stored expression, read by tests/unit/sql_l3_test.cpp: its
-- catalog_reopen_queries.sql answer catalog_reopen.expected before and after an open.
-- (catalog_format_1.db, a store of an older format, was made from it by 7d6608108.)
CREATE SCHEMA s;
CREATE FUNCTION s.twice(x int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT x * 2';
CREATE DOMAIN posint AS int CHECK (VALUE > 0);
ALTER DOMAIN posint ADD CONSTRAINT small CHECK (VALUE < 1000000);
CREATE SEQUENCE ids;
CREATE TABLE t (
    id int PRIMARY KEY DEFAULT nextval('ids'),
    a int NOT NULL DEFAULT s.twice(21),
    b text COLLATE "C" CHECK (b <> ''),
    c posint,
    g int GENERATED ALWAYS AS (a + 1) STORED,
    CONSTRAINT ab CHECK (a > 0 OR b IS NULL)
);
ALTER TABLE t ADD COLUMN d numeric(10,2) DEFAULT 1.5;
ALTER TABLE t ADD CONSTRAINT dpos CHECK (d >= 0);
ALTER TABLE t RENAME COLUMN b TO bb;
ALTER TABLE t ALTER COLUMN d SET DEFAULT 2.5;
ALTER TABLE t DROP COLUMN c;
CREATE INDEX t_x ON t ((a * 2)) WHERE bb IS NOT NULL;
CREATE UNIQUE INDEX t_bb ON t (bb);
CREATE TABLE u (id serial PRIMARY KEY, t_id int REFERENCES t(id) ON DELETE CASCADE, v text);
CREATE FUNCTION trg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.v := upper(NEW.v); RETURN NEW; END $$;
CREATE TRIGGER u_up BEFORE INSERT OR UPDATE ON u FOR EACH ROW WHEN (NEW.v IS NOT NULL) EXECUTE FUNCTION trg();
CREATE TABLE p (k int, v text, CHECK (k <> 13)) PARTITION BY RANGE (k);
CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (100);
CREATE TABLE p2 PARTITION OF p (CONSTRAINT p2v CHECK (v IS NOT NULL)) FOR VALUES FROM (100) TO (200);
CREATE VIEW tv AS SELECT id, a, bb FROM t WHERE a > 1;
CREATE MATERIALIZED VIEW tm AS SELECT a, count(*) AS n FROM t GROUP BY a;
ALTER TABLE u RENAME TO uu;
INSERT INTO t (a, bb) VALUES (1, 'x'), (5, NULL);
INSERT INTO uu (t_id, v) VALUES (1, 'low');
INSERT INTO p VALUES (1, 'a'), (150, 'b');
