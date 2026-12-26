-- Benchmark data: the same 5,000,000 rows in a plain heap table and in a star table.
-- Run it with psql in a database that has the extension star_am:
--   psql -U postgres -X -f load.sql
-- Then run bench.sh.
--
-- Columns: 3 dimensions with 50, 1,000 and 100,000 different values, 2 measures.

\timing on

DROP TABLE IF EXISTS src, plain, star;

CREATE TABLE src AS
SELECT 'region_' || (g % 50) AS region,
       'product_' || ((g * 7919) % 1000) AS product,
       'customer_' || ((g * 104729) % 100000) AS customer,
       (g % 10 + 1)::int AS quantity,
       (((g * 31) % 1000000) / 100.0)::numeric(12,2) AS amount
FROM generate_series(1::bigint, 5000000) g;

CREATE TABLE plain (region text, product text, customer text, quantity int, amount numeric(12,2));
CREATE TABLE star (region text, product text, customer text, quantity int, amount numeric(12,2)) USING star_am;

\echo ===== LOAD plain
INSERT INTO plain SELECT * FROM src;
\echo ===== LOAD star
INSERT INTO star SELECT * FROM src;

VACUUM ANALYZE plain;
VACUUM ANALYZE star_fact;
VACUUM ANALYZE star_dim_region;
VACUUM ANALYZE star_dim_product;
VACUUM ANALYZE star_dim_customer;
VACUUM ANALYZE star;
CHECKPOINT;

\timing off
\echo ===== sizes
SELECT 'plain' AS item, pg_size_pretty(pg_total_relation_size('plain')) AS size
UNION ALL SELECT 'star: fact table', pg_size_pretty(pg_total_relation_size('star_fact'))
UNION ALL SELECT 'star: 3 dimension tables with indexes', pg_size_pretty(sum(pg_total_relation_size(c.oid))) FROM pg_class c WHERE c.relname LIKE 'star\_dim\_%' AND c.relkind = 'r';

\echo ===== same content
SELECT 'plain' AS t, count(*), sum(amount), sum(quantity) FROM plain
UNION ALL SELECT 'star', count(*), sum(amount), sum(quantity) FROM star;
