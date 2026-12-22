-- Names: keywords, mixed case, schemas, a name taken twice across levels.
CREATE SCHEMA s;
CREATE TABLE "Order" ("select" int, "Group" text, user_id int);
CREATE TABLE s.t (a int, b text);
CREATE TABLE t (a int, b text, c numeric(10,2), d bigint, ts timestamptz, j jsonb, n smallint, r real);
CREATE VIEW h1 AS SELECT "select", "Group" FROM "Order" WHERE user_id > 0;
CREATE VIEW h2 AS SELECT t.a, st.b FROM t JOIN s.t st ON st.a = t.a;
CREATE VIEW h3 AS SELECT a FROM s.t WHERE a > 1;
CREATE VIEW h4 AS SELECT t.a FROM t WHERE EXISTS (SELECT 1 FROM t t2 WHERE t2.a = t.a AND EXISTS (SELECT 1 FROM t WHERE t.d = t2.d));
CREATE VIEW h5 AS SELECT x.a FROM t x JOIN t y ON x.a = y.a JOIN t ON t.a = y.a;
CREATE VIEW h6 AS SELECT a FROM t WHERE a IN (SELECT a FROM t WHERE b = 'q');
-- Constants and casts.
CREATE VIEW k1 AS SELECT -1 AS m1, -1.5 AS m15, 1e3 AS e3, 0.5::float8 AS f, 'x'::char(3) AS ch, interval '2 hours' AS iv FROM t;
CREATE VIEW k2 AS SELECT a FROM t WHERE ts > '2024-01-01 00:00:00+00' AND c > 10 AND r < 1.5 AND n = 2;
CREATE VIEW k3 AS SELECT a + n AS an, d * n AS dn, c + a AS ca, r * 2 AS r2 FROM t;
CREATE VIEW k4 AS SELECT ARRAY[1, 2]::bigint[] AS arr, '{1,2}'::int[] AS lit, NULL AS nothing FROM t;
CREATE VIEW k5 AS SELECT j -> 'k' AS jk, j ->> 'k' AS jt, j @> '{"a": 1}' AS has FROM t;
CREATE VIEW k6 AS SELECT a::text || b AS ab, b || a AS ba FROM t;
CREATE VIEW k7 AS SELECT a FROM t WHERE b = ANY (ARRAY['p', 'q']) AND a <> ALL ('{1,2}');
CREATE VIEW k8 AS SELECT CAST(a AS numeric(5,1)) AS an, b::varchar AS bv FROM t;
CREATE VIEW k9 AS SELECT a FROM t WHERE d IN (1, 2, 3) AND c IN (1.5, 2);
CREATE VIEW k10 AS SELECT b COLLATE "C" AS bc FROM t ORDER BY b COLLATE "C";
-- Grouping, windows.
CREATE VIEW g1 AS SELECT a, b, count(*) FROM t GROUP BY GROUPING SETS ((a), (b), ());
CREATE VIEW g2 AS SELECT a, sum(d) OVER (PARTITION BY b ORDER BY a RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS s FROM t;
CREATE VIEW g3 AS SELECT array_agg(a ORDER BY a DESC) FILTER (WHERE a > 0) AS xs FROM t;
CREATE VIEW g4 AS SELECT b, avg(a)::int AS av FROM t GROUP BY b HAVING avg(a) > 2 ORDER BY av DESC NULLS LAST;
CREATE VIEW g5 AS SELECT lag(a, 1) OVER w AS prev, lead(a) OVER w AS nxt FROM t WINDOW w AS (ORDER BY a);
-- Set operations with clauses.
CREATE VIEW o1 AS (SELECT a FROM t ORDER BY a LIMIT 1) UNION ALL (SELECT a FROM t ORDER BY a DESC LIMIT 1);
CREATE VIEW o2 AS SELECT a, b FROM t EXCEPT ALL SELECT a, b FROM s.t;
CREATE VIEW o3 AS SELECT a FROM t UNION SELECT a FROM t UNION ALL SELECT 1;
-- WITH.
CREATE VIEW w1 AS WITH t AS (SELECT 1 AS a) SELECT a FROM t;
CREATE VIEW w2 AS WITH x AS (SELECT a FROM t), y AS (SELECT a FROM x) SELECT x.a FROM x JOIN y USING (a);
-- Mixed.
CREATE VIEW m1 AS SELECT a, CASE WHEN a > 0 THEN (SELECT max(a) FROM t) ELSE NULL END AS mx FROM t;
CREATE VIEW m2 AS SELECT a FROM t WHERE a IS NOT DISTINCT FROM 3 OR b IS NULL;
CREATE VIEW m3 AS SELECT t.* FROM t WHERE (a, b) = (1, 'x');
CREATE VIEW m4 AS SELECT upper(lower(b)) AS ub, length(b) + 1 AS lb, round(c, 1) AS rc, abs(n) AS an FROM t;
CREATE VIEW m5 AS SELECT a FROM t LEFT JOIN LATERAL (SELECT b AS bb FROM s.t WHERE s.t.a = t.a) l ON true;
CREATE VIEW m6 AS SELECT count(*) AS cnt FROM t WHERE NOT (a > 1 AND b = 'z');
CREATE VIEW m7 AS SELECT a FROM t WHERE b SIMILAR TO 'a%' OR b ~ '^x';
CREATE VIEW m8 AS SELECT current_timestamp AS now1, now() AS now2, current_user AS u, session_user AS su FROM t;
CREATE VIEW m9 AS SELECT a FROM t ORDER BY a FETCH FIRST 3 ROWS WITH TIES;
CREATE VIEW m10 AS SELECT DISTINCT a, b FROM t ORDER BY a, b;
CREATE VIEW m11 AS SELECT * FROM t FOR UPDATE;
CREATE MATERIALIZED VIEW mv1 AS SELECT b, sum(a) AS total FROM t GROUP BY b;
