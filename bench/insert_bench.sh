#!/usr/bin/env bash
# Insert benchmark: a plain heap table against a star table in each insert mode
# (star_am.insert_mode = row | cache).
#
# Run it in the container, after load.sql made the table "src":
#   bash /build/bench/insert_bench.sh [part ...]
# Parts: setup bulk copy repeat single batch distinct index
# No part: all parts.
#
# Each case fills a new table "b" and drops it at the end. The tables "plain"
# and "star" of load.sql stay as they are.

PSQL="psql -U postgres -X -q -At"
COLS="(region text, product text, customer text, quantity int, amount numeric(12,2))"
SECONDS_PER_PGBENCH=20

# Runs SQL in one session with the given insert mode. Prints the time in ms
# of the statement that follows the line "\echo TIMED".
# usage: timed <mode> <sql before> <timed sql> [<sql after>]
timed() {
    local mode=$1 before=$2 sql=$3 after=$4
    PGOPTIONS="--star_am.insert_mode=$mode" $PSQL -v ON_ERROR_STOP=1 <<EOF | awk '/^Time:/ { print $2 }' | tail -1
$before
\timing on
$sql
\timing off
$after
EOF
}

new_table() {
    local kind=$1
    if [ "$kind" = plain ]; then
        echo "DROP TABLE IF EXISTS b; CREATE TABLE b $COLS;"
    else
        echo "DROP TABLE IF EXISTS b; CREATE TABLE b $COLS USING star_am;"
    fi
}

# plain uses the mode "row": the setting has no effect on a heap table.
mode_of() { [ "$1" = plain ] && echo row || echo "$1"; }

check() {
    $PSQL -c "SELECT '    check: rows=' || count(*) || ' sum(amount)=' || coalesce(sum(amount), 0) || ' regions=' || count(DISTINCT region) FROM b"
}

report() { printf '%-34s %-8s %12s ms %12s rows/s\n' "$1" "$2" "$3" "$(awk -v r="$4" -v t="$3" 'BEGIN { printf "%.0f", r / (t / 1000) }')"; }

part_setup() {
    $PSQL <<'EOF'
DROP TABLE IF EXISTS src1m, src200k;
CREATE TABLE src1m AS SELECT * FROM src LIMIT 1000000;
CREATE TABLE src200k AS SELECT * FROM src LIMIT 200000;
VACUUM ANALYZE src1m; VACUUM ANALYZE src200k;
COPY src TO '/tmp/src.copy';
EOF
}

# One INSERT ... SELECT of 5,000,000 rows into an empty table.
part_bulk() {
    echo "== bulk: INSERT ... SELECT, 5,000,000 rows, empty table"
    for kind in plain cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind)" "INSERT INTO b SELECT * FROM src;")
        report "bulk 5,000,000" $kind "$ms" 5000000
        check
    done
    echo "== bulk: INSERT ... SELECT, 200,000 rows, empty table (the mode row is too slow for 5,000,000)"
    for kind in plain row cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind)" "INSERT INTO b SELECT * FROM src200k;")
        report "bulk 200,000" $kind "$ms" 200000
    done
}

# One COPY of 5,000,000 rows into an empty table.
part_copy() {
    echo "== copy: COPY FROM file, 5,000,000 rows, empty table"
    for kind in plain cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind)" "COPY b FROM '/tmp/src.copy';")
        report "copy 5,000,000" $kind "$ms" 5000000
        check
    done
}

# 1,000,000 rows into a table that has all dimension values, in a new session.
part_repeat() {
    echo "== repeat: INSERT ... SELECT, 1,000,000 rows, all dimension values exist, new session"
    for kind in plain cache; do
        PGOPTIONS="--star_am.insert_mode=$(mode_of $kind)" $PSQL -c "$(new_table $kind)" -c "INSERT INTO b SELECT * FROM src"
        ms=$(timed "$(mode_of $kind)" "" "INSERT INTO b SELECT * FROM src1m;")
        report "repeat 1,000,000" $kind "$ms" 1000000
    done
    echo "== repeat: the same, 200,000 rows, with the mode row"
    PGOPTIONS="--star_am.insert_mode=cache" $PSQL -c "$(new_table row)" -c "INSERT INTO b SELECT * FROM src"
    ms=$(timed row "" "INSERT INTO b SELECT * FROM src200k;")
    report "repeat 200,000" row "$ms" 200000
}

pgbench_case() {
    local label=$1 kind=$2 clients=$3 rows_per_stmt=$4 script=$5
    local tps
    tps=$(PGOPTIONS="--star_am.insert_mode=$(mode_of $kind)" pgbench -U postgres -n -f "$script" -c "$clients" -j "$clients" -T $SECONDS_PER_PGBENCH postgres 2>&1 | awk '/^tps/ { print $3 }')
    printf '%-34s %-8s %12.0f statements/s %10.0f rows/s\n' "$label, $clients session(s)" "$kind" "$tps" "$(awk -v t="$tps" -v r="$rows_per_stmt" 'BEGIN { print t * r }')"
}

# Single-row INSERT statements, each in its own transaction. All dimension values exist.
part_single() {
    echo "== single: one row for each INSERT statement, ${SECONDS_PER_PGBENCH} s, all dimension values exist"
    cat > /tmp/single.pgbench <<'EOF'
\set r random(1, 5000000)
\set region :r % 50
\set product (:r * 7919) % 1000
\set customer (:r * 104729) % 100000
INSERT INTO b VALUES ('region_' || :region, 'product_' || :product, 'customer_' || :customer, :r % 10 + 1, 1.5);
EOF
    for kind in plain row cache; do
        PGOPTIONS="--star_am.insert_mode=cache" $PSQL -c "$(new_table $kind)" -c "INSERT INTO b SELECT * FROM src200k"
        for clients in 1 3; do
            pgbench_case "single row" $kind $clients 1 /tmp/single.pgbench
        done
    done
}

# INSERT statements of 1,000 rows, each in its own transaction.
part_batch() {
    echo "== batch: 1,000 rows for each INSERT statement, ${SECONDS_PER_PGBENCH} s, all dimension values exist"
    cat > /tmp/batch.pgbench <<'EOF'
\set r random(1, 4999000)
INSERT INTO b SELECT 'region_' || (g % 50), 'product_' || ((g * 7919) % 1000), 'customer_' || ((g * 104729) % 100000), (g % 10 + 1)::int, 1.5 FROM generate_series(:r::bigint, :r + 999) g;
EOF
    for kind in plain row cache; do
        PGOPTIONS="--star_am.insert_mode=cache" $PSQL -c "$(new_table $kind)" -c "INSERT INTO b SELECT * FROM src200k"
        pgbench_case "batch of 1,000" $kind 1 1000 /tmp/batch.pgbench
    done
}

# 2,000,000 rows where each row has a new value in one dimension.
part_distinct() {
    echo "== distinct: INSERT ... SELECT, 2,000,000 rows, 2,000,000 different values in one dimension"
    local sql="INSERT INTO b SELECT 'u_' || g, 'product_' || (g % 1000), 'c', 1, 1 FROM generate_series(1, 2000000) g;"
    for kind in plain cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind)" "$sql")
        report "distinct 2,000,000" $kind "$ms" 2000000
    done
    echo "== distinct: the same rows again in a new session: 2,000,000 values that exist, more than a cache holds"
    for kind in cache; do
        PGOPTIONS="--star_am.insert_mode=$kind" $PSQL -c "$(new_table $kind)" -c "$sql"
        ms=$(timed "$kind" "" "$sql")
        report "distinct again 2,000,000" $kind "$ms" 2000000
    done
}

# Inserts into a table that has an index on customer. The index of the star
# table is an index on the id column of its fact table.
index_of() {
    if [ "$1" = plain ]; then
        echo "CREATE INDEX ON b (customer);"
    else
        echo "CREATE INDEX ON b_fact (customer_id);"
    fi
}

part_index() {
    echo "== index: INSERT ... SELECT, 5,000,000 rows, empty table with an index on customer"
    for kind in plain cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind) $(index_of $kind)" "INSERT INTO b SELECT * FROM src;")
        report "index bulk 5,000,000" $kind "$ms" 5000000
        check
    done
    echo "== index: COPY FROM file, 5,000,000 rows, empty table with an index on customer"
    for kind in plain cache; do
        ms=$(timed "$(mode_of $kind)" "$(new_table $kind) $(index_of $kind)" "COPY b FROM '/tmp/src.copy';")
        report "index copy 5,000,000" $kind "$ms" 5000000
    done
    echo "== index: INSERT ... SELECT, 200,000 rows, with the mode row"
    ms=$(timed row "$(new_table row) $(index_of row)" "INSERT INTO b SELECT * FROM src200k;")
    report "index bulk 200,000" row "$ms" 200000
    echo "== index: 1,000 rows for each INSERT statement, ${SECONDS_PER_PGBENCH} s, all dimension values exist"
    for kind in plain cache; do
        PGOPTIONS="--star_am.insert_mode=cache" $PSQL -c "$(new_table $kind) $(index_of $kind)" -c "INSERT INTO b SELECT * FROM src200k"
        pgbench_case "index batch of 1,000" $kind 1 1000 /tmp/batch.pgbench
    done
    echo "== index: one row for each INSERT statement, ${SECONDS_PER_PGBENCH} s, all dimension values exist"
    for kind in plain cache; do
        PGOPTIONS="--star_am.insert_mode=cache" $PSQL -c "$(new_table $kind) $(index_of $kind)" -c "INSERT INTO b SELECT * FROM src200k"
        pgbench_case "index single row" $kind 1 1 /tmp/single.pgbench
    done
}

parts=${*:-setup bulk copy repeat single batch distinct index}
for part in $parts; do
    "part_$part"
done
$PSQL -c "DROP TABLE IF EXISTS b"
