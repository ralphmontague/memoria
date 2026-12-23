-- The store catalog_format_2_s4c.db: made by msql of 6eb89c4b2 (catalog format 2, before
-- S4d of docs/sql-stored-expressions-design.md: a partition's definition keeps neither
-- its bound nor which column options are its own; its SQL does),
-- `msql catalog_format_2_s4c.db -f catalog_format_2_s4c.sql`.
-- Read by tests/unit/sql_l3_test.cpp (S4d).
CREATE FUNCTION d() RETURNS int LANGUAGE sql IMMUTABLE RETURN 7;
CREATE TABLE p (a int, b int, c text) PARTITION BY LIST (a);
CREATE TABLE p1 PARTITION OF p (b DEFAULT d(), c NOT NULL, CONSTRAINT p1b CHECK (b < d() * 10)) FOR VALUES IN (1, 2);
CREATE TABLE p2 PARTITION OF p (b DEFAULT 5) FOR VALUES IN (3) PARTITION BY RANGE (b);
CREATE TABLE p21 PARTITION OF p2 (c DEFAULT 'z') FOR VALUES FROM (MINVALUE) TO (100);
CREATE TABLE pd PARTITION OF p DEFAULT;
INSERT INTO p1 (a, c) VALUES (1, 'x');
