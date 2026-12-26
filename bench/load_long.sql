-- Benchmark data with long dimension values: the same 5,000,000 rows as load.sql,
-- but each dimension value has a long tail (region 43 to 44 bytes, product 85 to 87,
-- customer 136 to 140).
-- Tables: plain_long (heap) and star_long (star_am). No source table: both loads
-- read the same generated rows.
--   psql -U postgres -X -f load_long.sql
-- Then: LONG=1 bash bench.sh queries

\timing on

DROP TABLE IF EXISTS plain_long, star_long;

CREATE VIEW pg_temp.src_long AS
SELECT 'region_' || (g % 50) || repeat('_region_long_value', 2) AS region,
       'product_' || ((g * 7919) % 1000) || repeat('_product_long_value', 4) AS product,
       'customer_' || ((g * 104729) % 100000) || repeat('_customer_long_value', 6) AS customer,
       (g % 10 + 1)::int AS quantity,
       (((g * 31) % 1000000) / 100.0)::numeric(12,2) AS amount
FROM generate_series(1::bigint, 5000000) g;

CREATE TABLE plain_long (region text, product text, customer text, quantity int, amount numeric(12,2));
CREATE TABLE star_long (region text, product text, customer text, quantity int, amount numeric(12,2)) USING star_am;

\echo ===== LOAD plain_long
INSERT INTO plain_long SELECT * FROM pg_temp.src_long;
\echo ===== LOAD star_long
INSERT INTO star_long SELECT * FROM pg_temp.src_long;

VACUUM ANALYZE plain_long;
VACUUM ANALYZE star_long_fact;
VACUUM ANALYZE star_long_dim_region;
VACUUM ANALYZE star_long_dim_product;
VACUUM ANALYZE star_long_dim_customer;
VACUUM ANALYZE star_long;
CHECKPOINT;

\timing off
\echo ===== sizes
SELECT 'plain_long' AS item, pg_size_pretty(pg_total_relation_size('plain_long')) AS size
UNION ALL SELECT 'star_long: fact table', pg_size_pretty(pg_total_relation_size('star_long_fact'))
UNION ALL SELECT 'star_long: 3 dimension tables with indexes', pg_size_pretty(sum(pg_total_relation_size(c.oid))) FROM pg_class c WHERE c.relname LIKE 'star\_long\_dim\_%' AND c.relkind = 'r';

\echo ===== same content
SELECT 'plain_long' AS t, count(*), sum(amount), sum(quantity), sum(length(customer)) FROM plain_long
UNION ALL SELECT 'star_long', count(*), sum(amount), sum(quantity), sum(length(customer)) FROM star_long;
