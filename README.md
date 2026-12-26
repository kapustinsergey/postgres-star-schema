# star_am - a star schema storage engine for PostgreSQL 17

`star_am` is a PostgreSQL table access method, written in C as an extension.
A table created with `USING star_am` looks like one flat table to SQL.
The engine stores its rows as a star schema: one fact table and one dimension
table for each dimension column.

Status: a working sample, tested on PostgreSQL 17.12 in Docker. Not for production.

## Example

```sql
CREATE EXTENSION star_am;

CREATE TABLE sales (product text, customer text, amount numeric) USING star_am;

INSERT INTO sales VALUES ('apple', 'Ann', 10.5), ('apple', 'Bob', 3), ('pear', 'Ann', 7);

SELECT * FROM sales;                 -- 3 flat rows
SELECT * FROM sales_fact;            -- (1,1,10.5), (1,2,3), (2,1,7)
SELECT * FROM sales_dim_product;     -- (1,apple), (2,pear)
SELECT * FROM sales_dim_customer;    -- (1,Ann), (2,Bob)
```

## Files

| File | Content |
|---|---|
| `star_am/star_am.c` | The engine: handler, insert, scan, custom scan `StarScan`, delete, planner callbacks |
| `star_am/star_am--1.0.sql` | Extension script: access method, event trigger that creates the side tables, TRUNCATE trigger |
| `star_am/star_am.control` | Extension control file (`relocatable = false`) |
| `star_am/Makefile` | PGXS build |
| `bench/load.sql` | Benchmark data: 5,000,000 rows in a plain table and a star table |
| `bench/bench.sh` | Benchmark queries, index part and delete part |
| `bench/insert_bench.sh` | Insert benchmark: plain table against the insert modes `row` and `cache` |
| `attic/star_am_with_staging_mode.c` | `star_am.c` of 2026-12-26 before the insert mode `staging` was removed. Not built. |
| `deploy.sh`, `.rsyncignore` | Copy the project from the Mac to the server with rsync |

## How it works

The star table itself is an empty heap table. All rows are in the side tables.

### CREATE TABLE

An event trigger on `ddl_command_end` (tag `CREATE TABLE`) runs the function
`star_am_create_side_tables()`. For each new table with the access method `star_am` it creates:

- `<table>_dim_<column>` for each dimension column:
  `(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, value <type> NOT NULL UNIQUE)`.
- `<table>_fact` with the same number and order of columns as the star table.
  A dimension column becomes `<column>_id bigint REFERENCES <dimension table>(id)`.
  A measure column keeps its name and type.

Each side table gets an internal dependency on the star table
(C function `star_am_attach_side_table`, `DEPENDENCY_INTERNAL`).

### Choice of dimension columns

- Default: each `text` column is a dimension. Each other column is a measure.
- Explicit: `SET star_am.dimensions = 'region, year';` before `CREATE TABLE`.
  Then only the named columns are dimensions, of any type.
  A name that the table does not have gives an error and no table.

The C code finds a dimension column by position: the name of the fact column
is different from the name of the star column.

### INSERT and COPY

The setting `star_am.insert_mode` selects how a row gets into the side tables.
Each session can set it: `SET star_am.insert_mode = 'row';`. The default is `cache`
(decision of 2026-12-26; before that the default was `row`).
The SQL statements on the side tables run as the owner of the star table.
A NULL dimension value gives a NULL id in the fact row and no dimension row, in each mode.

**`row`** - SQL through SPI for each row:

1. For each dimension value: `SELECT id` from the dimension table. If there is no row:
   `INSERT ... ON CONFLICT (value) DO UPDATE ... RETURNING id`.
2. `INSERT` into the fact table with the ids and the measures.

**`cache`** - a hash table in the session and a direct write:

1. Each session keeps one hash table `value -> id` for each dimension table. It lives
   as long as the session and holds at most about 64 MB; above that it empties.
2. A value that is in the hash table needs no SQL. A value that is not there runs the
   2 statements of the mode `row`, with saved plans.
3. The fact row goes directly into the fact table (`heap_insert`, `heap_multi_insert`
   for COPY), not through SQL. PostgreSQL does not run the foreign key checks.
4. The hash table empties on rollback (also to a savepoint) and on `TRUNCATE`. The session
   locks each dimension table once in a transaction, so a `TRUNCATE` of another session
   waits for the transaction.
5. A fact table with an index gets the mode `row`: a direct write does not maintain an index.

A third mode, `staging` (temporary table, then set-based SQL), was removed on 2026-12-26:
it was slower than `cache` in each measured case (see the insert benchmark). Its source is
in `attic/star_am_with_staging_mode.c`.

### SELECT

The planner replaces each sequential scan of a star table by the custom scan `StarScan`
(hook `set_rel_pathlist_hook`). `EXPLAIN` shows `Custom Scan (StarScan)`.

`StarScan` reads the fact table directly as a stream (the table scan of the fact table):

1. It reads only the columns that the query uses. A dimension column that the query does
   not use costs no lookup, and its dimension table is not opened.
2. For each dimension id it finds the value in a cache in memory (one hash table
   `id -> value` for each dimension, for the time of one scan).
3. If the id is not in the cache: an index scan on the primary key of the dimension table.
   After 1,000 such lookups in one dimension the scan reads the full dimension table into
   the cache with one sequential scan.
4. The caches of one scan hold at most about 64 MB (`STAR_AM_VALUE_CACHE_BYTES`). Above
   that they empty and fill again through the index.

Dimension filter: a `WHERE` condition that reads exactly 1 dimension column and nothing else
of the table (`region = 'x'`, `customer LIKE 'a%'`, `IN`, `<`, `IS NULL`) is evaluated once
for each different value, not once for each row. A fact row with a refused id is skipped
before any other work. `EXPLAIN` shows these conditions as `Dimension Filter`. Not moved to
the dimension filter: conditions on a measure, on 2 columns, with a volatile function, with
a subquery, and conditions that row level security does not permit to run first.

There is no SQL join and no join node in the plan. The scan supports parallel workers.
The planner gets the row estimate of the fact table. Each query reads all fact rows: a
filter saves the work for each row, not the read of the fact table.

`SET star_am.custom_scan = off` gives the plain sequential scan of the access method. It
builds all columns of each row and evaluates `WHERE` on the built row. `COPY table TO`
always uses it.

### DELETE

A star row has the same row pointer (TID) as its fact row. DELETE removes that fact row.
`DELETE ... RETURNING` and `DELETE ... USING` work. Dimension rows stay.

### TRUNCATE, DROP TABLE, ANALYZE

- `TRUNCATE` on the star table truncates the fact table and the dimension tables
  (statement trigger `star_am_truncate`; its function is `SECURITY DEFINER`).
- `DROP TABLE` on the star table drops the side tables. A direct `DROP TABLE` on a side table is refused.
- `ANALYZE` on the star table finishes and collects no column statistics.

## Limits

- `UPDATE`, `MERGE` and `SELECT ... FOR UPDATE` report the error
  `star_am does not support UPDATE, MERGE and row locks`.
  Decision of 2026-12-26: UPDATE is not implemented. The owner thinks about an
  insert-only direction, as in ClickHouse.
- `CREATE INDEX` on a star table reports `only heap AM is supported`.
- `ALTER TABLE` on a star table is not supported. The side tables do not follow the change.
- A dimension value must fit in an index row (the unique index on `value`).
  A 320,000-character value that does not compress fails with
  `index row requires 320016 bytes, maximum size is 8191`. Make such a column a measure.
- A dimension column name can have at most 60 bytes.
- Only sequential scans. No index scan and no bitmap scan on the star table.
- Insert in the mode `row` is slow: see the insert benchmark.
- Mode `cache`: the fact row is written without foreign key checks. A user who deletes
  rows directly from a dimension table can leave fact rows without a dimension row.
- A dimension filter is evaluated for the values in the dimension table. Dimension rows stay
  after `DELETE`, so a condition that fails with an error for a value (`1 / length(x)`) can
  fail for a value that no row has now.
- `ANALYZE` collects no statistics, so the planner estimates each filter with a default.
- `pg_dump`: a plain dump of the database does not restore without errors. See "Dump and restore".
- Several sessions that add the same new dimension value: the later session waits until the
  transaction of the first session ends. Two bulk loads that add the same new values in
  another order can end with `deadlock detected` for one of them (measured, see the tests).
- `ALTER TABLE ... OWNER TO` on a star table does not change the owner of the side tables.

### Privileges

A user needs privileges on the star table only (`SELECT`, `INSERT`, `DELETE`, `TRUNCATE`).
The engine reads and writes the side tables itself; the SQL statements of the insert run as
the table owner, and the TRUNCATE trigger function is `SECURITY DEFINER`. A user without
privileges on the side tables cannot read or write them directly. Row level security on the
star table works.

### Dump and restore

A dump of the full database contains the star table and its side tables as ordinary
tables. The restore then reports about 10 errors for each star table (`relation already
exists`, duplicate key), and leaves extra tables for dimensions that are not the default.
The data of the star table was right in the test, but do not use it that way.

Tested way: dump without the side tables. The star table data is in the dump as flat rows,
and the restore builds new side tables.

```bash
EXCLUDE=$(psql -At -d olddb -c "SELECT string_agg('--exclude-table=' || quote_ident(n.nspname) || '.' || quote_ident(c.relname), ' ')
  FROM pg_depend d JOIN pg_class c ON c.oid = d.objid JOIN pg_namespace n ON n.oid = c.relnamespace
  JOIN pg_class s ON s.oid = d.refobjid JOIN pg_am am ON am.oid = s.relam
  WHERE d.classid = 'pg_class'::regclass AND d.refclassid = 'pg_class'::regclass
    AND d.deptype = 'i' AND c.relkind = 'r' AND am.amname = 'star_am'")
pg_dump $EXCLUDE olddb > dump.sql
psql -d newdb -f dump.sql
```

What stays wrong with this way:

- The restore reports 1 error for each star table: `trigger "star_am_truncate" ... already
  exists`. It has no effect. `psql -v ON_ERROR_STOP=1` and `pg_restore --exit-on-error` stop there.
- The dump does not have the choice of dimension columns. The restore makes each `text`
  column a dimension. If all star tables of the database have the same list:
  `ALTER DATABASE newdb SET star_am.dimensions = '...'` before the restore and `RESET` after.
- The dimension ids are new numbers.

## Build and test in Docker

```bash
docker run -d --init --name star-am-test -e POSTGRES_PASSWORD=test postgres:17
docker exec star-am-test mkdir -p /build
docker cp star_am star-am-test:/build/star_am
docker exec star-am-test bash -c 'apt-get update -qq && apt-get install -y -qq --no-install-recommends build-essential postgresql-server-dev-17'
docker exec star-am-test bash -c 'cd /build/star_am && make with_llvm=no && make with_llvm=no install'
docker restart star-am-test
docker exec star-am-test psql -U postgres -c 'CREATE EXTENSION star_am'
```

IMPORTANT: restart the container after `apt-get install`. `apt-get` can upgrade the
PostgreSQL files on disk while the old server runs. Without the restart,
`CREATE EXTENSION` fails with `could not load library plpgsql.so: undefined symbol`.

After a change in `star_am.c`: copy the file, run `make` and `make install` again,
and open a new database session. A session that loaded the old library keeps it.

After a change in `star_am--1.0.sql`: `DROP EXTENSION star_am CASCADE;` and
`CREATE EXTENSION star_am;`. NOTE: this drops all star tables.

## Functional tests (2026-12-26, PostgreSQL 17.12, Docker, all passed)

- Insert, `COPY FROM`, NULL dimension value, table with only measures, table with only dimensions.
- Filter, aggregate, group by; the row pointer of a star row is equal to the row pointer of its fact row.
- `DELETE ... WHERE`, `DELETE ... RETURNING *`, `DELETE ... USING ... RETURNING`.
- Rollback of INSERT, DELETE and TRUNCATE.
- `INSERT INTO t SELECT * FROM t` (rows double exactly), join of the table with itself,
  correlated subquery (rescan), SCROLL cursor forward and backward.
- Quoted names with spaces and capitals.
- `star_am.dimensions`: named columns, a non-text dimension, an unknown name, no effect on other tables.
- `ANALYZE` on the table and on the database; planner row estimate.
- Parallel scan: same result as a scan without workers and as the SQL join on the side tables; parallel rescan.
- A dimension with 250,000 different values (above the cache limit): 0 wrong values.
- A 320,000-character measure value and a 100,000-character dimension value that compresses.
- Two sessions insert the same new dimension value: 1 dimension row, 2 fact rows.
- Two sessions delete the same row: the second session deletes nothing after a commit, and deletes the row after a rollback.
- A reader does not see rows of an open transaction.
- Server log: no crash.

Insert modes (the modes gave the same output for each case; run again for `row` and `cache`
after the removal of `staging`):

- Script of 21 cases: VALUES, `INSERT ... SELECT` of 20,000 rows compared with the source in
  both directions, RETURNING, rollback and then the same new values again, rollback to a
  savepoint, exception block in PL/pgSQL, TRUNCATE and insert again in a session with a filled
  cache, CREATE + INSERT + TRUNCATE + INSERT in one transaction, `INSERT INTO t SELECT * FROM t`,
  insert + select + delete in one transaction, COPY in batches, COPY row by row (table with a
  BEFORE INSERT trigger), data-modifying CTE, EXPLAIN ANALYZE, prepared statement, insert in a
  function called for each row of a query, numeric dimension (`1.0` and `1.00`: 1 dimension
  row), large values, 250,000 different values, fact table with an index, no fact row without
  a dimension row, no duplicate in a dimension table.
- Two sessions: the same new value at the same time (1 dimension row); TRUNCATE by another
  session between two inserts of a session with a filled cache (no wrong id); TRUNCATE by
  another session during an open inserting transaction (TRUNCATE waits); COPY as the first
  statement of a new session; REPEATABLE READ with a value that another session added after
  the snapshot (serialization error, no wrong row).

Scan (`StarScan` on and off gave the same output but for `EXPLAIN`; where a heap copy of
the table exists, it gave the same output too):

- All columns, only measures, only dimensions, no column; 13 kinds of filter (`=`, `IN`, `LIKE`, `<`,
  `IS NULL`, `IS DISTINCT FROM`, `OR`, `coalesce`, 2 columns, volatile function, subquery,
  no match, `AND false`); NULL dimension values; whole-row reference; `ctid` and `tableoid`.
- Parallel scan with filters and a parallel self join; nested loop rescans, correlated
  subquery, LATERAL; prepared statements with parameters, custom and generic plan.
- SCROLL cursor forward and backward with a filter; `DELETE` with a dimension filter,
  `RETURNING`, `USING`; `INSERT INTO t SELECT ... FROM t WHERE`; CTE, UNION ALL, EXISTS, window function.
- A dimension of 450,000 values of 224 characters (dimension table 117 MB, above the cache
  limit): sums of hashes equal to the heap copy, with and without filters.
- 6 filters on the 5,000,000-row benchmark table against the plain table: equal.
- `TABLESAMPLE` reports `star_am supports only sequential scans` (as before).

Privileges: a user with `SELECT, INSERT, DELETE, TRUNCATE` on the star table and nothing on
the side tables: all 4 commands work in both insert modes, `COPY` too; direct access to a
side table is refused; `current_user` is unchanged after an insert and after an error.
Row level security with a user who is not the owner: the policy hides the rows, and a
function that is not leakproof gets only the visible rows, with `StarScan` on and off.

Dump and restore: see "Dump and restore" above (plain and custom format).

Several sessions that load at once (mode `cache`):

- 4 sessions, 300,000 rows each in 1 statement, the same new values (50 + 20,000 + 100,000
  shared, 150,000 of each session): 1,200,000 rows, no duplicate dimension value, no fact
  row without a dimension row, no wrong value. The sessions ran one after the other in
  effect: each waited for the first shared new value of the session before (10.8 s; 1
  session alone 3.5 s).
- 2 sessions that add the same 2 new values in opposite order: 1 session gets
  `deadlock detected` and rolls back, the other finishes. No wrong data.
- All values exist, 1,000,000 rows for each session: 1 session 2.7 s and 7.8 s in 2 runs,
  3 sessions 16.5 s and 13.5 s. A heap table had the same pattern (1.5 s and 3.0 s against
  7.0 s and 11.3 s), so the numbers show the limit of the machine, not of `star_am`.

Server log after all tests: no crash.

Not verified: PostgreSQL 18 and 19, isolation levels other than the default (but for the
REPEATABLE READ case above), logical replication, a standby server, `pg_upgrade`,
`VACUUM FULL` and `CLUSTER` on a star table.

## Benchmark: star table against plain table

Date 2026-12-26. Test server: 4 ARM cores, 23 GB memory, Ubuntu 24.04.
Container limit 3 cores, `shared_buffers = 1GB`, PostgreSQL 17.12.
Data (`bench/load.sql`): 5,000,000 rows, dimensions `region` (50 values),
`product` (1,000 values), `customer` (100,000 values), measures `quantity int`
and `amount numeric(12,2)`. The plain table is a heap table with the same 5 columns and no index.

### Load and size

| Item | Plain table | Star table |
|---|---|---|
| Load 5,000,000 rows (`INSERT ... SELECT`) | 28.2 s | 624.8 s (22 times slower), with the insert mode `row`. For the default mode `cache` see the insert benchmark. |
| Size on disk | 391 MB | 338 MB (fact 326 MB, dimensions with indexes 12 MB) |
| Delete 500,000 rows (1 run) | 6.7 s | 12.7 s |

### Queries

Median of 5 runs, in milliseconds. Both tables gave the same result for each query.
Run of 2026-12-26 with `StarScan` (final code). The column "Star before" is the same script
on the same day with the scan before the change.

Without parallel workers (`max_parallel_workers_per_gather = 0`):

| Query | Plain | Star | Star against plain | Star before |
|---|---|---|---|---|
| `count(*)`, `sum(amount)` over all rows | 812 | 922 | 1.14 times slower | 8,860 |
| `sum(quantity)` over all rows | 513 | 625 | 1.22 times slower | 8,644 |
| Group by `region` (50 values) | 1,461 | 1,558 | 1.07 times slower | 10,135 |
| Group by `product` (1,000 values) | 1,471 | 1,696 | 1.15 times slower | 10,695 |
| Group by `customer` (100,000 values) | 3,228 | 4,062 | 1.26 times slower | 12,528 |
| Group by `region`, `product` | 1,738 | 2,010 | 1.16 times slower | 10,896 |
| Filter on one `region` (2% of the rows) | 444 | 407 | 1.09 times faster | 8,835 |
| Filter on one `customer` (50 rows) | 491 | 378 | 1.30 times faster | 8,732 |
| First row (`LIMIT 1`) | 0.7 | 1.5 | 2.1 times slower | 1.4 |

With parallel workers (2 workers planned for both tables):

| Query | Plain | Star | Star against plain | Star before |
|---|---|---|---|---|
| `count(*)`, `sum(amount)` over all rows | 243 | 307 | 1.26 times slower | 1,690 |
| `sum(quantity)` over all rows | 166 | 213 | 1.29 times slower | 1,526 |
| Group by `region` (50 values) | 486 | 534 | 1.10 times slower | 1,911 |
| Group by `product` (1,000 values) | 490 | 589 | 1.20 times slower | 2,061 |
| Group by `customer` (100,000 values) | 1,864 | 2,119 | 1.14 times slower | 3,489 |
| Group by `region`, `product` | 672 | 758 | 1.13 times slower | 2,284 |
| Filter on one `region` (2% of the rows) | 154 | 142 | 1.08 times faster | 1,624 |
| Filter on one `customer` (50 rows) | 161 | 147 | 1.09 times faster | 1,569 |
| First row (`LIMIT 1`) | 0.7 | 1.5 | 2.1 times slower | 1.4 |

Plain table with an index on `customer` (build 14.5 s, 36 MB, earlier run): the filter on
one customer takes 1.7 ms. The star table cannot have an index.

### Why select was slow, and what each change gave

Serial `count(*)`, `sum(amount)` over all rows, same day:

| Code | Time |
|---|---|
| Scan before the change (cache limit of 100,000 values in total) | 8,860 ms |
| New cache with a memory limit, `star_am.custom_scan = off` | 1,679 ms |
| `StarScan`: only the columns of the query | 836 ms (922 ms in the final run) |

- The cause that was "possible, not verified" is confirmed: the benchmark has 101,050
  different dimension values and the old cache emptied at 100,000. The cache change alone
  made the scan 5.3 times faster.
- Reading only the used columns halved the rest.
- Filter on one `customer`: 1,461 ms with the new cache only, 940 ms with `StarScan` and a
  filter result for each id in the hash table, 378 ms with the bit map of refused ids.
- What stays: the star table reads all fact rows for each query, and a query that uses a
  dimension of many values pays 1 hash lookup for each row (group by `customer`).

### Why insert is slow in the mode `row`

For each row, the mode `row` does this:

1. It opens an SPI connection.
2. It runs 1 `SELECT` for each dimension value.
3. It builds the `INSERT` text for the fact table and runs it.
4. PostgreSQL checks the foreign keys of the new fact row, 1 internal query for each dimension.

`SPI_execute_with_args` parses and plans the statement text on each call.

## Insert benchmark: the insert modes

Date 2026-12-26, same server, container and data as above. Script `bench/insert_bench.sh`.
The run is from before the removal of the mode `staging`; the script now runs `row` and `cache` only.
1 run for each number, so small differences mean nothing. Each case fills a new table.
For the 5,000,000-row cases, row count, `sum(amount)` and the number of regions were
equal for the plain table and both modes.

Rows for each second (more is better):

| Case | Plain | `row` | `cache` | `staging` |
|---|---|---|---|---|
| `INSERT ... SELECT`, 5,000,000 rows, empty table | 418,757 | 8,003 (earlier run, 624.8 s) | 228,891 | 40,127 |
| `INSERT ... SELECT`, 200,000 rows, empty table | 829,638 | 6,693 | 57,376 | 30,845 |
| `COPY`, 5,000,000 rows, empty table | 1,040,429 | not run | 261,926 | 40,882 |
| `INSERT ... SELECT`, 1,000,000 rows, all values exist, new session | 96,781 | 8,285 (200,000 rows) | 141,195 | 40,141 |
| `INSERT` of 1,000 rows for each statement, all values exist | 301,754 | 7,724 | 245,858 | 16,910 |
| `INSERT` of 1 row for each statement, 1 session | 1,206 | 963 | 1,157 | 49 |
| `INSERT` of 1 row for each statement, 3 sessions | 1,856 | 1,679 | 1,838 | 148 |
| 2,000,000 rows, each with a new value in 1 dimension | 699,007 | not run | 34,505 | 21,788 |
| The same 2,000,000 rows again, new session | not run | not run | 90,500 | 27,679 |

Times of the 5,000,000-row `INSERT ... SELECT`: plain 11.9 s, `cache` 21.8 s, `staging` 124.6 s.

Mode `staging`, 5,000,000 rows, with other settings:

| Setting | Time |
|---|---|
| Default | 124.6 s |
| `work_mem = 256MB` | 124.1 s |
| Foreign key triggers of the fact table disabled | 21.6 s |
| Both | 22.4 s |

What the numbers show:

- `cache` is faster than `staging` in each case: 1.6 to 24 times.
- The foreign key checks take about 100 of the 125 seconds of `staging`. Without them,
  `staging` (21.6 s) is equal to `cache` (21.8 s) for a bulk load. The join is not the cost.
- For single-row statements `staging` is 24 times slower than `cache`: each statement runs
  5 SQL statements. With 1 row for each transaction, plain, `row` and `cache` are near each
  other: the commit is the cost.
- New dimension values are the weak case of `cache`: 34,505 rows/s when each row adds a
  value (2 SQL statements for each new value).
- The plain table number of the case "all values exist" (96,781) is lower than in the other
  cases. The cause is not known; it is 1 run.

Several sessions that load in bulk at the same time: see the functional tests.

Not measured: memory use, a server with less memory than the data.

## Related work

The owner has a Python library that builds a star schema in PostgreSQL with
triggers: https://github.com/kapustinsergey/pg-star-schema
