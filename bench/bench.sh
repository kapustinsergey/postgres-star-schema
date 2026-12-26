#!/bin/bash
# Benchmark: plain heap table "plain" against star table "star".
# Run it inside the PostgreSQL container, after bench/load.sql.
#
#   bench.sh queries   compare the results, then time each query (5 runs, median)
#   bench.sh index     build an index on the customer of each table and time filters
#   bench.sh delete    delete 10% of the rows from each table (1 run)
#   bench.sh           all three parts, in this order
#
# NOTE: "index" and "delete" change the tables. Run "queries" before them.
#
# LONG=1 bash bench.sh ...   the tables of load_long.sql (long dimension values)

PSQL="psql -U postgres -X -q -At"

# Table names, and the SQL of the values in the filters.
if [ -n "$LONG" ]; then
	PLAIN=plain_long
	STAR=star_long
	REGION_TAIL=" || repeat('_region_long_value', 2)"
	CUSTOMER_TAIL=" || repeat('_customer_long_value', 6)"
else
	PLAIN=plain
	STAR=star
	REGION_TAIL=""
	CUSTOMER_TAIL=""
fi
REGION="'region_7'$REGION_TAIL"
CUSTOMER="'customer_4242'$CUSTOMER_TAIL"
CUSTOMER_LIST=""
for i in 1 2 3 4 5 6 7 8 9 10; do
	CUSTOMER_LIST="$CUSTOMER_LIST${CUSTOMER_LIST:+, }'customer_$i'$CUSTOMER_TAIL"
done

# name|query, with @T@ in place of the table name
QUERIES=(
"aggregate all rows|SELECT count(*), sum(amount) FROM @T@"
"sum of a measure only|SELECT sum(quantity) FROM @T@"
"group by region (50 values)|SELECT count(*), sum(s) FROM (SELECT region, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by product (1,000 values)|SELECT count(*), sum(s) FROM (SELECT product, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by customer (100,000 values)|SELECT count(*), sum(s) FROM (SELECT customer, sum(amount) AS s FROM @T@ GROUP BY 1) x"
"group by region and product|SELECT count(*), sum(s) FROM (SELECT region, product, sum(amount) AS s FROM @T@ GROUP BY 1, 2) x"
"filter one region (2% of rows)|SELECT count(*), sum(amount) FROM @T@ WHERE region = $REGION"
"filter one customer (50 rows)|SELECT count(*), sum(amount) FROM @T@ WHERE customer = $CUSTOMER"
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
		a=$($PSQL -c "${sql//@T@/$PLAIN}" 2>&1)
		b=$($PSQL -c "${sql//@T@/$STAR}" 2>&1)
		if [ "$a" = "$b" ]; then echo "same | $name | $a"; else echo "DIFFERENT | $name | plain: $a | star: $b"; fi
	done

	for mode in serial parallel; do
		opts=""
		[ "$mode" = "serial" ] && opts="-c max_parallel_workers_per_gather=0"
		echo "===== $mode: query | plain ms | star ms"
		for entry in "${QUERIES[@]}"; do
			name="${entry%%|*}"
			sql="${entry#*|}"
			p=$(median_ms "$opts" "${sql//@T@/$PLAIN}")
			s=$(median_ms "$opts" "${sql//@T@/$STAR}")
			echo "$mode | $name | $p | $s"
		done
	done

	echo "===== plans with parallel workers"
	$PSQL -c "EXPLAIN (COSTS OFF) SELECT count(*), sum(amount) FROM $PLAIN" -c "EXPLAIN (COSTS OFF) SELECT count(*), sum(amount) FROM $STAR"
}

# The index of the star table is an index on the id column of its fact table.
part_index() {
	local one="WHERE customer = $CUSTOMER"
	local list="WHERE customer IN ($CUSTOMER_LIST)"

	echo "===== index on customer: build time"
	$PSQL -c "DROP INDEX IF EXISTS ${PLAIN}_customer_idx, ${STAR}_fact_customer_idx"
	echo "plain | $($PSQL -c '\timing on' -c "CREATE INDEX ${PLAIN}_customer_idx ON $PLAIN (customer)" | grep '^Time:')"
	echo "star  | $($PSQL -c '\timing on' -c "CREATE INDEX ${STAR}_fact_customer_idx ON ${STAR}_fact (customer_id)" | grep '^Time:')"
	$PSQL -c "ANALYZE $PLAIN" -c "ANALYZE ${STAR}_fact"
	echo "index size | plain $($PSQL -c "SELECT pg_size_pretty(pg_relation_size('${PLAIN}_customer_idx'))") | star $($PSQL -c "SELECT pg_size_pretty(pg_relation_size('${STAR}_fact_customer_idx'))")"

	echo "===== with the index: query | plain ms | star ms"
	for entry in "one customer (50 rows)|$one" "10 customers in a list (500 rows)|$list" "one region (2% of rows), no index used|WHERE region = $REGION"; do
		name="${entry%%|*}"
		where="${entry#*|}"
		a=$($PSQL -c "SELECT count(*), sum(amount) FROM $PLAIN $where")
		b=$($PSQL -c "SELECT count(*), sum(amount) FROM $STAR $where")
		[ "$a" = "$b" ] || echo "DIFFERENT | $name | plain: $a | star: $b"
		echo "$name | $(median_ms "" "SELECT count(*), sum(amount) FROM $PLAIN $where") | $(median_ms "" "SELECT count(*), sum(amount) FROM $STAR $where")"
	done
	$PSQL -c "EXPLAIN (COSTS OFF) SELECT count(*), sum(amount) FROM $STAR $one"
}

part_delete() {
	echo "===== delete 10% of the rows (1 run for each table)"
	echo "plain | $($PSQL -c '\timing on' -c "DELETE FROM $PLAIN WHERE quantity = 1" 2>&1 | tr '\n' ' ')"
	echo "star  | $($PSQL -c '\timing on' -c "DELETE FROM $STAR WHERE quantity = 1" 2>&1 | tr '\n' ' ')"
	echo "rows after delete | plain $($PSQL -c "SELECT count(*) FROM $PLAIN") | star $($PSQL -c "SELECT count(*) FROM $STAR")"
}

case "${1:-all}" in
	queries) part_queries ;;
	index) part_index ;;
	delete) part_delete ;;
	all) part_queries; part_index; part_delete ;;
	*) echo "usage: bench.sh [queries|index|delete]"; exit 1 ;;
esac
