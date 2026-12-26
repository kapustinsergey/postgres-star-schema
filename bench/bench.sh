#!/bin/bash
# Benchmark: plain heap table "plain" against star table "star".
# Run it inside the PostgreSQL container, after bench/load.sql.
#
#   bench.sh queries   compare the results, then time each query (5 runs, median)
#   bench.sh index     build an index on plain (customer) and time the filter
#   bench.sh delete    delete 10% of the rows from each table (1 run)
#   bench.sh           all three parts, in this order
#
# NOTE: "index" and "delete" change the tables. Run "queries" before them.

PSQL="psql -U postgres -X -q -At"

# name|query, with @T@ in place of the table name
QUERIES=(
"aggregate all rows|SELECT count(*), sum(amount) FROM @T@"
"sum of a measure only|SELECT sum(quantity) FROM @T@"
"group by region (50 values)|SELECT count(*), sum(s) FROM (SELECT region, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by product (1,000 values)|SELECT count(*), sum(s) FROM (SELECT product, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by customer (100,000 values)|SELECT count(*), sum(s) FROM (SELECT customer, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by region and product|SELECT count(*), sum(s) FROM (SELECT region, product, sum(amount) AS s FROM @T@ GROUP BY 1, 2) x"
"filter one region (2% of rows)|SELECT count(*), sum(amount) FROM @T@ WHERE region = 'region_7'"
"filter one customer (50 rows)|SELECT count(*), sum(amount) FROM @T@ WHERE customer = 'customer_4242'"
"first row|SELECT * FROM @T@ LIMIT 1"
)

median_ms() {
	# $1 = PGOPTIONS, $2 = sql. Prints ERROR if a run fails.
	local out t times=()
	for i in 1 2 3 4 5; do
		out=$(PGOPTIONS="$1" $PSQL -v ON_ERROR_STOP=1 -c '\timing on' -c "$2" 2>&1)
		if [ $? -ne 0 ]; then echo "ERROR"; return; fi
		t=$(echo "$out" | grep '^Time:' | tail -1 | awk '{print $2}')
		times+=("$t")
	done
	printf '%s\n' "${times[@]}" | sort -n | sed -n 3p
}

part_queries() {
	echo "===== same result from both tables"
	for entry in "${QUERIES[@]}"; do
		name="${entry%%|*}"
		sql="${entry#*|}"
		[ "$name" = "first row" ] && continue
		a=$($PSQL -c "${sql//@T@/plain}" 2>&1)
		b=$($PSQL -c "${sql//@T@/star}" 2>&1)
		if [ "$a" = "$b" ]; then echo "same | $name | $a"; else echo "DIFFERENT | $name | plain: $a | star: $b"; fi
	done

	for mode in serial parallel; do
		opts=""
		[ "$mode" = "serial" ] && opts="-c max_parallel_workers_per_gather=0"
		echo "===== $mode: query | plain ms | star ms"
		for entry in "${QUERIES[@]}"; do
			name="${entry%%|*}"
			sql="${entry#*|}"
			p=$(median_ms "$opts" "${sql//@T@/plain}")
			s=$(median_ms "$opts" "${sql//@T@/star}")
			echo "$mode | $name | $p | $s"
		done
	done

	echo "===== plans with parallel workers"
	$PSQL -c "EXPLAIN (COSTS OFF) SELECT count(*), sum(amount) FROM plain" -c "EXPLAIN (COSTS OFF) SELECT count(*), sum(amount) FROM star"
}

part_index() {
	echo "===== plain table with an index on customer"
	$PSQL -c '\timing on' -c "CREATE INDEX plain_customer_idx ON plain (customer)" | grep '^Time:'
	$PSQL -c "ANALYZE plain"
	echo "index size: $($PSQL -c "SELECT pg_size_pretty(pg_relation_size('plain_customer_idx'))")"
	echo "filter one customer (50 rows), plain with index | $(median_ms "" "SELECT count(*), sum(amount) FROM plain WHERE customer = 'customer_4242'") ms"
}

part_delete() {
	echo "===== delete 10% of the rows (1 run for each table)"
	echo "plain | $($PSQL -c '\timing on' -c "DELETE FROM plain WHERE quantity = 1" 2>&1 | tr '\n' ' ')"
	echo "star  | $($PSQL -c '\timing on' -c "DELETE FROM star WHERE quantity = 1" 2>&1 | tr '\n' ' ')"
	echo "rows after delete | plain $($PSQL -c "SELECT count(*) FROM plain") | star $($PSQL -c "SELECT count(*) FROM star")"
}

case "${1:-all}" in
	queries) part_queries ;;
	index) part_index ;;
	delete) part_delete ;;
	all) part_queries; part_index; part_delete ;;
	*) echo "usage: bench.sh [queries|index|delete]"; exit 1 ;;
esac
