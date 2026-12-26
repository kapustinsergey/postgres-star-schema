/*
 * star_am - sample table access method that stores a table as a star schema.
 *
 * A table created with USING star_am holds no rows itself. Its rows are in
 * side tables that the event trigger in star_am--1.0.sql creates:
 *
 *   <table>_dim_<column>   one dimension table for each dimension column
 *   <table>_fact           the fact table. It has the same number of columns
 *                          in the same order: a key column <column>_id for
 *                          each dimension, and all other columns unchanged.
 *
 * INSERT splits each row into dimension rows and one fact row. The setting
 * star_am.insert_mode selects one of two ways to do that: see INSERT below.
 * SELECT reads the fact table as a stream and replaces each dimension key by
 * its value from the dimension table. The planner hook makes it a custom scan
 * that reads only the columns of the query: see "Custom scan" below.
 * DELETE deletes the fact row. A row of the star table has the row pointer
 * (ctid) of its fact row.
 * DROP TABLE also drops the side tables: star_am_attach_side_table() makes
 * each side table an internal part of its star table.
 * TRUNCATE also empties the side tables: a trigger in star_am--1.0.sql.
 *
 * The handler copies the heap access method and replaces the callbacks for
 * insert, sequential scan and delete. The callbacks for UPDATE and row locks
 * report an error.
 *
 * Written against the PostgreSQL 17 headers.
 */
#include "postgres.h"

#include <math.h>

#include "access/genam.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_am.h"
#include "catalog/pg_class.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "executor/tuptable.h"
#include "commands/explain.h"
#include "common/hashfn.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/plancat.h"
#include "optimizer/planner.h"
#include "optimizer/prep.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/tlist.h"
#include "utils/ruleutils.h"
#include "fmgr.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "parser/parse_oper.h"
#include "parser/parsetree.h"
#include "parser/scansup.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/selfuncs.h"
#include "utils/snapmgr.h"

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(star_am_handler);
PG_FUNCTION_INFO_V1(star_am_attach_side_table);

void		_PG_init(void);

static TableAmRoutine star_am_methods;

/* The values of the setting star_am.insert_mode. */
typedef enum StarInsertMode
{
	STAR_INSERT_ROW,			/* SQL statements for each row */
	STAR_INSERT_CACHE,			/* ids from a cache, fact row written directly */
} StarInsertMode;

static const struct config_enum_entry star_am_insert_mode_options[] = {
	{"row", STAR_INSERT_ROW, false},
	{"cache", STAR_INSERT_CACHE, false},
	{NULL, 0, false}
};

static int	star_am_insert_mode = STAR_INSERT_CACHE;



/* ------------------------------------------------------------------------
 * Layout: where each column of a star table is stored.
 * IMPORTANT: star_am--1.0.sql creates the side tables with the same names.
 * ------------------------------------------------------------------------
 */

typedef struct StarLayout
{
	Oid			fact;			/* the fact table */
	Oid			dims[FLEXIBLE_ARRAY_MEMBER];	/* for each column: its
												 * dimension table, or
												 * InvalidOid for a measure */
} StarLayout;

#define StarLayoutSize(natts) (offsetof(StarLayout, dims) + (natts) * sizeof(Oid))

/* Returns the OID of the side table "<table><suffix>". */
static Oid
star_am_side_table_oid(Relation rel, const char *suffix)
{
	char	   *name = psprintf("%s%s", RelationGetRelationName(rel), suffix);
	Oid			relid;

	/* CREATE TABLE cut the name to the maximum identifier length. */
	truncate_identifier(name, strlen(name), false);

	relid = get_relname_relid(name, RelationGetNamespace(rel));
	if (!OidIsValid(relid))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("star_am: side table \"%s\" of table \"%s\" does not exist",
						name, RelationGetRelationName(rel))));

	pfree(name);

	return relid;
}

/*
 * Returns the layout of "rel" in memory of the caller.
 *
 * The first call for a table finds the side tables by name and keeps the
 * result in rel->rd_amcache. Postgres can release rd_amcache at any time
 * that it reads the system catalogs, so the caller gets a copy.
 */
static StarLayout *
star_am_layout(Relation rel)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	Size		size = StarLayoutSize(tupdesc->natts);
	StarLayout *layout = palloc(size);
	Relation	fact;
	TupleDesc	factdesc;
	int			i;

	if (rel->rd_amcache != NULL)
	{
		memcpy(layout, rel->rd_amcache, size);
		return layout;
	}

	layout->fact = star_am_side_table_oid(rel, "_fact");

	fact = table_open(layout->fact, AccessShareLock);
	factdesc = RelationGetDescr(fact);

	if (factdesc->natts != tupdesc->natts)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("star_am: the columns of table \"%s\" do not match its fact table",
						RelationGetRelationName(rel)),
				 errhint("star_am does not support ALTER TABLE.")));

	for (i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		Form_pg_attribute factatt = TupleDescAttr(factdesc, i);

		layout->dims[i] = InvalidOid;

		/*
		 * A measure has the same name in the fact table. A dimension has the
		 * name <column>_id there.
		 */
		if (strcmp(NameStr(att->attname), NameStr(factatt->attname)) != 0)
		{
			char	   *suffix = psprintf("_dim_%s", NameStr(att->attname));

			layout->dims[i] = star_am_side_table_oid(rel, suffix);
			pfree(suffix);
		}
	}

	table_close(fact, AccessShareLock);

	/* The catalog reads above can have released an older rd_amcache. */
	if (rel->rd_amcache == NULL)
	{
		rel->rd_amcache = MemoryContextAlloc(CacheMemoryContext, size);
		memcpy(rel->rd_amcache, layout, size);
	}

	return layout;
}

/* Returns the quoted name "<schema>"."<table>" of a side table. */
static char *
star_am_qualified_name(Oid relid)
{
	return quote_qualified_identifier(get_namespace_name(get_rel_namespace(relid)),
									  get_rel_name(relid));
}


/* ------------------------------------------------------------------------
 * CREATE TABLE and DROP TABLE
 * ------------------------------------------------------------------------
 */

/*
 * The table itself stores no rows, so it needs no TOAST table. The side
 * tables are heap tables and have their own TOAST tables.
 */
static bool
star_am_relation_needs_toast_table(Relation rel)
{
	return false;
}

static void
star_am_check_owner(Oid relid)
{
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER,
					   get_relkind_objtype(get_rel_relkind(relid)),
					   get_rel_name(relid));
}

/*
 * star_am_attach_side_table(side_table regclass, star_table regclass)
 *
 * Makes a fact table or a dimension table an internal part of its star
 * table. After that, DROP TABLE on the star table also drops the side table,
 * and Postgres refuses a direct DROP TABLE on the side table.
 *
 * The event trigger in star_am--1.0.sql calls this function for each side
 * table that it creates. IMPORTANT: the access method name "star_am" is the
 * name in CREATE ACCESS METHOD in star_am--1.0.sql.
 */
Datum
star_am_attach_side_table(PG_FUNCTION_ARGS)
{
	Oid			side_table = PG_GETARG_OID(0);
	Oid			star_table = PG_GETARG_OID(1);
	ObjectAddress side;
	ObjectAddress star;

	star_am_check_owner(side_table);
	star_am_check_owner(star_table);

	if (get_rel_relam(star_table) != get_table_am_oid("star_am", false))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("table \"%s\" does not use star_am",
						get_rel_name(star_table))));

	ObjectAddressSet(side, RelationRelationId, side_table);
	ObjectAddressSet(star, RelationRelationId, star_table);
	recordDependencyOn(&side, &star, DEPENDENCY_INTERNAL);

	PG_RETURN_VOID();
}


/* ------------------------------------------------------------------------
 * INSERT
 *
 * The setting star_am.insert_mode selects how a row gets into the side
 * tables:
 *
 *   row      Each row runs SQL statements: one or two for each dimension
 *            value and one for the fact row. Postgres maintains the indexes
 *            and checks the constraints of the side tables.
 *
 *   cache    Each session keeps the ids of the dimension values that it saw.
 *            A value that is in the cache needs no SQL. A value that is not
 *            there runs the SQL statements of the mode "row", with saved
 *            plans. The fact row goes directly into the fact table, and
 *            from there into the indexes of the fact table.
 * ------------------------------------------------------------------------
 */

/* ----- mode "row" ----- */

/*
 * Returns the id of "value" in a dimension table. Adds the value to the
 * dimension table if it is not there. The caller must be connected to SPI.
 */
static Datum
star_am_dimension_id(Oid dim_table, Oid value_type, Datum value)
{
	Oid			argtypes[1] = {value_type};
	Datum		values[1] = {value};
	char	   *name = star_am_qualified_name(dim_table);
	bool		isnull;
	char	   *sql;

	sql = psprintf("SELECT id FROM %s WHERE value = $1", name);
	if (SPI_execute_with_args(sql, 1, argtypes, values, NULL, false, 1) < 0)
		elog(ERROR, "star_am: could not read %s", name);

	if (SPI_processed == 0)
	{
		/* DO UPDATE makes RETURNING give the id if another session added the value. */
		sql = psprintf("INSERT INTO %s (value) VALUES ($1) "
					   "ON CONFLICT (value) DO UPDATE SET value = EXCLUDED.value "
					   "RETURNING id",
					   name);
		if (SPI_execute_with_args(sql, 1, argtypes, values, NULL, false, 0) < 0)
			elog(ERROR, "star_am: could not insert into %s", name);
	}

	return SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull);
}

/*
 * Stores one row: each dimension value becomes an id from its dimension
 * table, then one row goes into the fact table.
 */
static void
star_am_row_insert(Relation rel, TupleTableSlot *slot)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	int			natts = tupdesc->natts;
	StarLayout *layout;
	Oid		   *argtypes;
	Datum	   *values;
	char	   *nulls;
	StringInfoData sql;
	int			i;

	slot_getallattrs(slot);

	/* All memory allocated from here is released by SPI_finish(). */
	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "star_am: SPI_connect failed");

	layout = star_am_layout(rel);
	argtypes = palloc(natts * sizeof(Oid));
	values = palloc(natts * sizeof(Datum));
	nulls = palloc(natts * sizeof(char));

	initStringInfo(&sql);
	appendStringInfo(&sql, "INSERT INTO %s", star_am_qualified_name(layout->fact));
	appendStringInfoString(&sql, natts > 0 ? " VALUES (" : " DEFAULT VALUES");

	for (i = 0; i < natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		bool		is_dimension = OidIsValid(layout->dims[i]);

		appendStringInfo(&sql, "%s$%d", i > 0 ? ", " : "", i + 1);

		argtypes[i] = is_dimension ? INT8OID : att->atttypid;
		values[i] = slot->tts_values[i];
		nulls[i] = slot->tts_isnull[i] ? 'n' : ' ';

		/* A NULL dimension value stays NULL in the fact table. */
		if (is_dimension && !slot->tts_isnull[i])
			values[i] = star_am_dimension_id(layout->dims[i], att->atttypid,
											 slot->tts_values[i]);
	}

	if (natts > 0)
		appendStringInfoChar(&sql, ')');

	if (SPI_execute_with_args(sql.data, natts, argtypes, values, nulls, false, 0) < 0)
		elog(ERROR, "star_am: could not insert into the fact table");

	SPI_finish();

	slot->tts_tableOid = RelationGetRelid(rel);
}


/* ----- mode "cache" ----- */

/*
 * A dimension id cache releases its values when it uses more memory than
 * this. Each session has one cache for each dimension table that it inserts
 * into.
 */
#define STAR_AM_ID_CACHE_BYTES (64 * 1024 * 1024)

typedef struct StarIdEntry
{
	Datum		value;			/* hash key: a dimension value */
	int64		id;				/* its id in the dimension table */
	uint32		hash;
	char		status;
} StarIdEntry;

struct starid_hash;
static uint32 star_am_value_hash(struct starid_hash *tb, Datum value);
static bool star_am_value_equal(struct starid_hash *tb, Datum a, Datum b);

#define SH_PREFIX starid
#define SH_ELEMENT_TYPE StarIdEntry
#define SH_KEY_TYPE Datum
#define SH_KEY value
#define SH_HASH_KEY(tb, key) star_am_value_hash(tb, key)
#define SH_EQUAL(tb, a, b) star_am_value_equal(tb, a, b)
#define SH_SCOPE static inline
#define SH_STORE_HASH
#define SH_GET_HASH(tb, a) (a)->hash
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

/*
 * The cache of one dimension table: value -> id. It lives as long as the
 * session.
 *
 * An id in the cache is correct while its dimension row exists. A dimension
 * row goes away in two cases:
 *   - The transaction that added it rolls back. star_am_xact_callback() and
 *     star_am_subxact_callback() then mark all caches as not valid.
 *   - TRUNCATE on the star table. That sends a relation cache message for
 *     the dimension table, and star_am_relcache_callback() marks the cache
 *     as not valid. A session reads those messages when it locks the
 *     dimension table, and star_am_id_cache_get() locks it once in each
 *     transaction, before the first use of the cache. The lock also stops a
 *     TRUNCATE of another session until this transaction ends.
 */
typedef struct StarIdCache
{
	Oid			dim_table;		/* hash key */
	bool		valid;			/* false: empty the cache before the next use */
	LocalTransactionId lxid;	/* transaction that holds the lock on dim_table */
	int16		typlen;			/* type of the values */
	bool		typbyval;
	MemoryContext cxt;			/* owns "ids" and the cached values */
	starid_hash *ids;
	SPIPlanPtr	select_plan;	/* saved plans for a value that is not cached */
	SPIPlanPtr	insert_plan;
	int			busy;			/* > 0 while a saved plan runs */
} StarIdCache;

static HTAB *star_am_id_caches = NULL;	/* dimension table OID -> StarIdCache */

/*
 * Two values are the same cache key if they have the same bytes. Values that
 * the type calls equal but that have different bytes get two cache entries
 * with the same id: the SQL statements find the id of each of them.
 */
static uint32
star_am_value_hash(struct starid_hash *tb, Datum value)
{
	StarIdCache *cache = (StarIdCache *) tb->private_data;

	return datum_image_hash(value, cache->typbyval, cache->typlen);
}

static bool
star_am_value_equal(struct starid_hash *tb, Datum a, Datum b)
{
	StarIdCache *cache = (StarIdCache *) tb->private_data;

	return datum_image_eq(a, b, cache->typbyval, cache->typlen);
}

/* Makes the cache empty. */
static void
star_am_id_cache_reset(StarIdCache *cache)
{
	cache->valid = false;
	cache->ids = NULL;

	if (cache->cxt == NULL)
		cache->cxt = AllocSetContextCreate(CacheMemoryContext,
										   "star_am dimension id cache",
										   ALLOCSET_DEFAULT_SIZES);
	else
		MemoryContextReset(cache->cxt);

	cache->ids = starid_create(cache->cxt, 256, cache);
	cache->valid = true;
}

/*
 * Returns the cache of a dimension table, ready for use in the current
 * transaction. "att" is the dimension column of the star table.
 */
static StarIdCache *
star_am_id_cache_get(Oid dim_table, Form_pg_attribute att)
{
	StarIdCache *cache;
	bool		found;

	if (star_am_id_caches == NULL)
	{
		HASHCTL		ctl;

		memset(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(Oid);
		ctl.entrysize = sizeof(StarIdCache);
		star_am_id_caches = hash_create("star_am dimension id caches", 16, &ctl,
										HASH_ELEM | HASH_BLOBS);
	}

	cache = hash_search(star_am_id_caches, &dim_table, HASH_ENTER, &found);
	if (!found)
	{
		cache->valid = false;
		cache->lxid = InvalidLocalTransactionId;
		cache->cxt = NULL;
		cache->ids = NULL;
		cache->select_plan = NULL;
		cache->insert_plan = NULL;
		cache->busy = 0;
	}

	cache->typlen = att->attlen;
	cache->typbyval = att->attbyval;

	/* The first use in a transaction: see the comment of StarIdCache. */
	if (cache->lxid != MyProc->vxid.lxid)
	{
		LockRelationOid(dim_table, RowExclusiveLock);
		cache->lxid = MyProc->vxid.lxid;
	}

	if (!cache->valid)
	{
		/* The saved plans name the dimension table, which can be a new one. */
		if (cache->busy == 0)
		{
			if (cache->select_plan != NULL)
				SPI_freeplan(cache->select_plan);
			if (cache->insert_plan != NULL)
				SPI_freeplan(cache->insert_plan);
			cache->select_plan = NULL;
			cache->insert_plan = NULL;
		}

		star_am_id_cache_reset(cache);
	}

	return cache;
}

/*
 * Returns the id of "value" in the dimension table of "cache", through SQL.
 * Adds the value to the dimension table if it is not there.
 */
static int64
star_am_dimension_id_planned(StarIdCache *cache, Oid value_type, Datum value)
{
	Datum		values[1] = {value};
	bool		isnull;
	int64		id;

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "star_am: SPI_connect failed");

	if (cache->select_plan == NULL || cache->insert_plan == NULL)
	{
		Oid			argtypes[1] = {value_type};
		char	   *name = star_am_qualified_name(cache->dim_table);
		SPIPlanPtr	plan;

		plan = SPI_prepare(psprintf("SELECT id FROM %s WHERE value = $1", name),
						   1, argtypes);
		if (plan == NULL || SPI_keepplan(plan) != 0)
			elog(ERROR, "star_am: could not prepare the read of %s", name);
		cache->select_plan = plan;

		/* DO UPDATE makes RETURNING give the id if another session added the value. */
		plan = SPI_prepare(psprintf("INSERT INTO %s (value) VALUES ($1) "
									"ON CONFLICT (value) DO UPDATE SET value = EXCLUDED.value "
									"RETURNING id",
									name),
						   1, argtypes);
		if (plan == NULL || SPI_keepplan(plan) != 0)
			elog(ERROR, "star_am: could not prepare the insert into %s", name);
		cache->insert_plan = plan;
	}

	cache->busy++;

	if (SPI_execute_plan(cache->select_plan, values, NULL, false, 1) < 0)
		elog(ERROR, "star_am: could not read a dimension table");

	if (SPI_processed == 0 &&
		SPI_execute_plan(cache->insert_plan, values, NULL, false, 0) < 0)
		elog(ERROR, "star_am: could not insert into a dimension table");

	id = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
									 SPI_tuptable->tupdesc, 1, &isnull));

	cache->busy--;

	SPI_finish();

	return id;
}

/* Returns the id of "value" in a dimension table: from the cache, or through SQL. */
static Datum
star_am_cached_dimension_id(Oid dim_table, Form_pg_attribute att, Datum value)
{
	StarIdCache *cache = star_am_id_cache_get(dim_table, att);
	StarIdEntry *entry;
	MemoryContext oldcxt;
	Datum		copy;
	int64		id;
	bool		found;

	entry = starid_lookup(cache->ids, value);
	if (entry != NULL)
		return Int64GetDatum(entry->id);

	id = star_am_dimension_id_planned(cache, att->atttypid, value);

	/* The SQL statements can have marked the cache as not valid. */
	cache = star_am_id_cache_get(dim_table, att);

	if (MemoryContextMemAllocated(cache->cxt, false) > STAR_AM_ID_CACHE_BYTES)
		star_am_id_cache_reset(cache);

	/* The cache keeps its own copy of the value. A large value is read in full. */
	oldcxt = MemoryContextSwitchTo(cache->cxt);
	if (att->attlen == -1)
		copy = PointerGetDatum(PG_DETOAST_DATUM_COPY(value));
	else
		copy = datumCopy(value, att->attbyval, att->attlen);
	MemoryContextSwitchTo(oldcxt);

	entry = starid_insert(cache->ids, copy, &found);
	if (found)
		pfree(DatumGetPointer(copy));
	else
		entry->id = id;

	return Int64GetDatum(id);
}

/*
 * Fills "values" and "nulls" with the fact row for the star table row in
 * "slot": a dimension value becomes its id, a measure stays.
 */
static void
star_am_fact_values(Relation rel, StarLayout *layout, TupleTableSlot *slot,
					Datum *values, bool *nulls)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	int			i;

	slot_getallattrs(slot);

	for (i = 0; i < tupdesc->natts; i++)
	{
		values[i] = slot->tts_values[i];
		nulls[i] = slot->tts_isnull[i];

		/* A NULL dimension value stays NULL in the fact table. */
		if (OidIsValid(layout->dims[i]) && !nulls[i])
			values[i] = star_am_cached_dimension_id(layout->dims[i],
													TupleDescAttr(tupdesc, i),
													values[i]);
	}
}

/*
 * The indexes of a fact table, open for the direct write of the mode "cache".
 */
typedef struct StarFactIndexes
{
	int			count;
	Relation   *rels;
	IndexInfo **infos;
} StarFactIndexes;

/*
 * Opens the indexes of the fact table. Returns false, with no index open, if
 * one index needs the executor of Postgres: an index on an expression, a
 * partial index, an exclusion constraint or a deferrable unique constraint.
 */
static bool
star_am_open_fact_indexes(Relation fact, StarFactIndexes *indexes)
{
	List	   *oids = RelationGetIndexList(fact);
	bool		direct = true;
	ListCell   *lc;
	int			i;

	indexes->count = 0;
	indexes->rels = palloc(list_length(oids) * sizeof(Relation));
	indexes->infos = palloc(list_length(oids) * sizeof(IndexInfo *));

	foreach(lc, oids)
	{
		Relation	index = index_open(lfirst_oid(lc), RowExclusiveLock);
		IndexInfo  *info = BuildIndexInfo(index);

		if (info->ii_Expressions != NIL || info->ii_Predicate != NIL ||
			info->ii_ExclusionOps != NULL || !index->rd_index->indimmediate)
			direct = false;

		indexes->rels[indexes->count] = index;
		indexes->infos[indexes->count] = info;
		indexes->count++;
	}

	list_free(oids);

	if (!direct)
	{
		for (i = 0; i < indexes->count; i++)
			index_close(indexes->rels[i], NoLock);
		indexes->count = 0;
	}

	return direct;
}

/* Adds the fact row "values" at "tid" to each index of the fact table. */
static void
star_am_fact_index_insert(Relation fact, StarFactIndexes *indexes,
						  Datum *values, bool *nulls, ItemPointer tid)
{
	int			i;

	for (i = 0; i < indexes->count; i++)
	{
		Relation	index = indexes->rels[i];
		IndexInfo  *info = indexes->infos[i];
		Datum		index_values[INDEX_MAX_KEYS];
		bool		index_nulls[INDEX_MAX_KEYS];
		int			k;

		/* CREATE INDEX CONCURRENTLY has not made the index ready yet. */
		if (!info->ii_ReadyForInserts)
			continue;

		for (k = 0; k < info->ii_NumIndexAttrs; k++)
		{
			int			column = info->ii_IndexAttrNumbers[k] - 1;

			index_values[k] = values[column];
			index_nulls[k] = nulls[column];
		}

		index_insert(index, index_values, index_nulls, tid, fact,
					 index->rd_index->indisunique ? UNIQUE_CHECK_YES : UNIQUE_CHECK_NO,
					 false, info);
	}
}

static void
star_am_close_fact_indexes(StarFactIndexes *indexes)
{
	int			i;

	for (i = 0; i < indexes->count; i++)
	{
		index_insert_cleanup(indexes->rels[i], indexes->infos[i]);
		index_close(indexes->rels[i], NoLock);
	}
}

/*
 * Stores rows in the mode "cache".
 *
 * The fact rows go directly into the fact table, not through SQL. So
 * Postgres does not run the foreign key checks of the fact table: each id
 * comes from the dimension table itself. This function adds the rows to the
 * indexes of the fact table itself. A fact table with an index that needs
 * the executor gets the mode "row": see star_am_open_fact_indexes().
 */
static void
star_am_cache_insert(Relation rel, TupleTableSlot **slots, int nslots,
					 CommandId cid, int options, BulkInsertState bistate)
{
	int			natts = RelationGetDescr(rel)->natts;
	StarLayout *layout = star_am_layout(rel);
	Relation	fact = table_open(layout->fact, RowExclusiveLock);
	TupleDesc	factdesc = RelationGetDescr(fact);
	StarFactIndexes indexes = {0};
	int			i;

	/* COPY FREEZE is about the star table. The fact table is an older table. */
	options &= ~TABLE_INSERT_FROZEN;

	if (fact->rd_rel->relhasindex && !star_am_open_fact_indexes(fact, &indexes))
	{
		for (i = 0; i < nslots; i++)
			star_am_row_insert(rel, slots[i]);
	}
	else if (nslots == 1)
	{
		Datum	   *values = palloc(natts * sizeof(Datum));
		bool	   *nulls = palloc(natts * sizeof(bool));
		HeapTuple	tuple;

		star_am_fact_values(rel, layout, slots[0], values, nulls);

		tuple = heap_form_tuple(factdesc, values, nulls);
		heap_insert(fact, tuple, cid, options, bistate);
		star_am_fact_index_insert(fact, &indexes, values, nulls, &tuple->t_self);

		/* The row pointer of a star table row is the row pointer of its fact row. */
		slots[0]->tts_tid = tuple->t_self;
		slots[0]->tts_tableOid = RelationGetRelid(rel);

		heap_freetuple(tuple);
		pfree(values);
		pfree(nulls);
	}
	else
	{
		TupleTableSlot **fact_slots = palloc(nslots * sizeof(TupleTableSlot *));

		/* The fact slots point to the measure values in "slots". */
		for (i = 0; i < nslots; i++)
		{
			fact_slots[i] = MakeSingleTupleTableSlot(factdesc, &TTSOpsVirtual);
			star_am_fact_values(rel, layout, slots[i],
								fact_slots[i]->tts_values, fact_slots[i]->tts_isnull);
			ExecStoreVirtualTuple(fact_slots[i]);
		}

		heap_multi_insert(fact, fact_slots, nslots, cid, options, bistate);

		for (i = 0; i < nslots; i++)
		{
			star_am_fact_index_insert(fact, &indexes, fact_slots[i]->tts_values,
									  fact_slots[i]->tts_isnull, &fact_slots[i]->tts_tid);
			slots[i]->tts_tid = fact_slots[i]->tts_tid;
			slots[i]->tts_tableOid = RelationGetRelid(rel);
			ExecDropSingleTupleTableSlot(fact_slots[i]);
		}

		pfree(fact_slots);
	}

	star_am_close_fact_indexes(&indexes);
	table_close(fact, NoLock);
	pfree(layout);
}


/* ----- the callbacks of the access method ----- */

/*
 * Stores rows of a star table. Postgres checked that the user can insert into
 * the star table. The SQL statements on the side tables run as the owner of
 * the star table, who also owns the side tables: a user needs no privilege on
 * the side tables. The foreign key checks of Postgres do the same.
 */
static void
star_am_insert(Relation rel, TupleTableSlot **slots, int nslots,
			   CommandId cid, int options, struct BulkInsertStateData *bistate)
{
	Oid			save_userid;
	int			save_sec_context;
	int			i;

	/* An error restores the user: Postgres does that when it rolls back. */
	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	SetUserIdAndSecContext(rel->rd_rel->relowner,
						   save_sec_context | SECURITY_LOCAL_USERID_CHANGE);

	if (star_am_insert_mode == STAR_INSERT_ROW)
	{
		for (i = 0; i < nslots; i++)
			star_am_row_insert(rel, slots[i]);
	}
	else
		star_am_cache_insert(rel, slots, nslots, cid, options, bistate);

	SetUserIdAndSecContext(save_userid, save_sec_context);
}

static void
star_am_tuple_insert(Relation rel, TupleTableSlot *slot, CommandId cid,
					 int options, struct BulkInsertStateData *bistate)
{
	star_am_insert(rel, &slot, 1, cid, options, bistate);
}

/* COPY FROM sends rows in batches. */
static void
star_am_multi_insert(Relation rel, TupleTableSlot **slots, int nslots,
					 CommandId cid, int options, struct BulkInsertStateData *bistate)
{
	star_am_insert(rel, slots, nslots, cid, options, bistate);
}


/* ----- callbacks and a hook that keep the dimension id caches right ----- */

/* Postgres calls it when the definition or the storage of a table changed. */
static void
star_am_relcache_callback(Datum arg, Oid relid)
{
	HASH_SEQ_STATUS seq;
	StarIdCache *cache;

	if (star_am_id_caches == NULL)
		return;

	if (OidIsValid(relid))
	{
		cache = hash_search(star_am_id_caches, &relid, HASH_FIND, NULL);
		if (cache != NULL)
			cache->valid = false;
	}
	else
	{
		hash_seq_init(&seq, star_am_id_caches);
		while ((cache = hash_seq_search(&seq)) != NULL)
			cache->valid = false;
	}
}

/*
 * A rollback removes the dimension rows and the locks that the rolled back
 * part of the transaction made.
 */
static void
star_am_forget_after_rollback(bool whole_transaction)
{
	HASH_SEQ_STATUS seq;
	StarIdCache *cache;

	if (star_am_id_caches == NULL)
		return;

	hash_seq_init(&seq, star_am_id_caches);
	while ((cache = hash_seq_search(&seq)) != NULL)
	{
		cache->valid = false;
		cache->lxid = InvalidLocalTransactionId;
		if (whole_transaction)
			cache->busy = 0;
	}
}

static void
star_am_xact_callback(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
		star_am_forget_after_rollback(true);
}

static void
star_am_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
						 SubTransactionId parentSubid, void *arg)
{
	if (event == SUBXACT_EVENT_ABORT_SUB)
		star_am_forget_after_rollback(false);
}

static ProcessUtility_hook_type star_am_prev_ProcessUtility = NULL;

/* Runs around each utility command. It is here for TRUNCATE. */
static void
star_am_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
					   bool readOnlyTree, ProcessUtilityContext context,
					   ParamListInfo params, QueryEnvironment *queryEnv,
					   DestReceiver *dest, QueryCompletion *qc)
{
	/* The command can release "pstmt", so read it now. */
	bool		is_truncate = IsA(pstmt->utilityStmt, TruncateStmt);

	if (star_am_prev_ProcessUtility)
		star_am_prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
									params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);

	/*
	 * TRUNCATE on a table that the same transaction created empties the table
	 * in place and sends no relation cache message. So each TRUNCATE in this
	 * session empties all dimension id caches.
	 */
	if (is_truncate)
		star_am_relcache_callback((Datum) 0, InvalidOid);
}


/* ------------------------------------------------------------------------
 * Reader: builds star table rows from fact table rows.
 *
 * The reader reads the side tables directly, not through SQL. It finds a
 * dimension value through the primary key index of the dimension table and
 * keeps the values that it found in a cache.
 *
 * The caller can name the columns that it reads. The reader then leaves the
 * other columns NULL and does not look up their dimension values.
 *
 * The caller can give a filter for a dimension column: a condition on the
 * value. The reader evaluates it once for each different id, not once for
 * each row, and skips the fact rows whose id did not pass.
 * ------------------------------------------------------------------------
 */

/*
 * A reader releases its cached dimension values when they use more memory
 * than this.
 */
#define STAR_AM_VALUE_CACHE_BYTES (64 * 1024 * 1024)

/*
 * When a reader has looked up this number of ids of one dimension through
 * the index, it reads the full dimension table into the cache with one
 * sequential scan. That is much faster than one index lookup for each id.
 */
#define STAR_AM_PRELOAD_AFTER 1000

/* The largest id that the bit map of refused ids of a dimension can hold. */
#define STAR_AM_REFUSED_MAX_ID (64 * 1024 * 1024)

typedef struct StarValueEntry
{
	int64		id;				/* hash key: id in the dimension table */
	Datum		value;
	bool		passes;			/* the value passed the filter of its column */
	char		status;
} StarValueEntry;

#define SH_PREFIX starval
#define SH_ELEMENT_TYPE StarValueEntry
#define SH_KEY_TYPE int64
#define SH_KEY id
#define SH_HASH_KEY(tb, key) murmurhash32((uint32) (key) ^ (uint32) ((uint64) (key) >> 32))
#define SH_EQUAL(tb, a, b) ((a) == (b))
#define SH_SCOPE static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

typedef struct StarDimension
{
	Relation	rel;			/* dimension table; NULL: a measure column, or
								 * a column that the caller does not read */
	Relation	index;			/* its primary key index, on the column id */
	IndexScanDesc scan;
	TupleTableSlot *slot;
	starval_hash *cache;		/* id -> value */
	ExprState  *filter;			/* condition on the value; NULL: no filter */
	int			null_passes;	/* the filter result for a NULL value: 1 or 0;
								 * -1: not evaluated yet */
	int			lookups;		/* number of ids read through the index */
	bool		preloaded;		/* the reader read the full table once; it
								 * does that one time only */

	/*
	 * Bit map of the ids that the filter refused: bit "id" is set. NULL: no
	 * bit map. It is in the cache memory. See star_am_reader_preload().
	 */
	uint8	   *refused;
	int64		refused_max;	/* the largest id in the bit map */
} StarDimension;

typedef struct StarReader
{
	Relation	fact;
	Snapshot	snapshot;
	TupleTableSlot *fact_slot;	/* the current fact row */
	int			natts;
	bool	   *used;			/* for each column: the caller reads it */
	int			last_used;		/* number of fact columns up to the last used one */
	StarDimension *dims;		/* one entry for each column */
	MemoryContext cache_cxt;	/* owns the caches and the cached values */
	bool		cache_full;		/* empty the caches before the next row */

	/* Filters. See star_am_reader_set_filter(). */
	int			nfilters;
	int		   *filter_columns; /* the columns that have a filter */
	ExprContext *filter_econtext;
	TupleTableSlot *filter_slot;
} StarReader;

/* Makes empty caches. Releases the old caches and their values. */
static void
star_am_reader_reset_caches(StarReader *reader)
{
	int			i;

	MemoryContextReset(reader->cache_cxt);
	reader->cache_full = false;

	for (i = 0; i < reader->natts; i++)
	{
		reader->dims[i].refused = NULL;
		if (reader->dims[i].rel != NULL)
			reader->dims[i].cache = starval_create(reader->cache_cxt, 1024, NULL);
	}
}

/*
 * Opens the side tables of "rel". The reader is allocated in the current
 * memory context. "snapshot" must stay valid until star_am_reader_close().
 *
 * "used" has one entry for each column: true if the caller reads the column.
 * NULL means all columns.
 */
static StarReader *
star_am_reader_open(Relation rel, Snapshot snapshot, const bool *used)
{
	StarLayout *layout = star_am_layout(rel);
	StarReader *reader = palloc0(sizeof(StarReader));
	int			i;

	reader->natts = RelationGetDescr(rel)->natts;
	reader->snapshot = snapshot;
	reader->fact = table_open(layout->fact, AccessShareLock);
	reader->fact_slot = table_slot_create(reader->fact, NULL);
	reader->used = palloc(reader->natts * sizeof(bool));
	reader->dims = palloc0(reader->natts * sizeof(StarDimension));
	reader->filter_columns = palloc(reader->natts * sizeof(int));
	reader->cache_cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "star_am dimension caches",
											  ALLOCSET_DEFAULT_SIZES);

	for (i = 0; i < reader->natts; i++)
	{
		StarDimension *dim = &reader->dims[i];
		Oid			index;

		reader->used[i] = (used == NULL || used[i]);
		if (reader->used[i])
			reader->last_used = i + 1;

		if (!OidIsValid(layout->dims[i]) || !reader->used[i])
			continue;

		dim->rel = table_open(layout->dims[i], AccessShareLock);

		index = RelationGetPrimaryKeyIndex(dim->rel);
		if (!OidIsValid(index))
			elog(ERROR, "star_am: dimension table \"%s\" has no primary key",
				 RelationGetRelationName(dim->rel));

		dim->index = index_open(index, AccessShareLock);
		dim->scan = index_beginscan(dim->rel, dim->index, snapshot, 1, 0);
		dim->slot = table_slot_create(dim->rel, NULL);
		dim->null_passes = -1;
	}

	star_am_reader_reset_caches(reader);
	pfree(layout);

	return reader;
}

/*
 * Gives the reader a filter for the dimension column "column" (numbered from
 * 0). The caller must read that column: see star_am_reader_open().
 *
 * "filter" reads the value from the scan row of "econtext". "slot" is the row
 * that the reader puts there: a virtual row of the star table with NULL in
 * all columns. All filters of a reader have the same "econtext" and "slot".
 */
static void
star_am_reader_set_filter(StarReader *reader, int column, ExprState *filter,
						  ExprContext *econtext, TupleTableSlot *slot)
{
	Assert(reader->dims[column].rel != NULL);

	reader->dims[column].filter = filter;
	reader->filter_columns[reader->nfilters++] = column;
	reader->filter_econtext = econtext;
	reader->filter_slot = slot;
}

static void
star_am_reader_close(StarReader *reader)
{
	int			i;

	for (i = 0; i < reader->natts; i++)
	{
		StarDimension *dim = &reader->dims[i];

		if (dim->rel == NULL)
			continue;

		index_endscan(dim->scan);
		ExecDropSingleTupleTableSlot(dim->slot);
		index_close(dim->index, NoLock);
		table_close(dim->rel, NoLock);
	}

	ExecDropSingleTupleTableSlot(reader->fact_slot);
	table_close(reader->fact, NoLock);
	MemoryContextDelete(reader->cache_cxt);
	pfree(reader->filter_columns);
	pfree(reader->dims);
	pfree(reader->used);
	pfree(reader);
}

/* Returns true if a value of the column passes the filter of the column. */
static bool
star_am_reader_filter(StarReader *reader, int column, Datum value, bool isnull)
{
	TupleTableSlot *slot = reader->filter_slot;
	ExprContext *econtext = reader->filter_econtext;
	bool		passes;

	slot->tts_values[column] = value;
	slot->tts_isnull[column] = isnull;
	econtext->ecxt_scantuple = slot;

	passes = ExecQual(reader->dims[column].filter, econtext);

	ResetExprContext(econtext);
	slot->tts_values[column] = (Datum) 0;
	slot->tts_isnull[column] = true;

	return passes;
}

/* Returns true if a NULL in the column passes the filter of the column. */
static bool
star_am_reader_null_passes(StarReader *reader, int column)
{
	StarDimension *dim = &reader->dims[column];

	if (dim->null_passes < 0)
		dim->null_passes = star_am_reader_filter(reader, column, (Datum) 0, true) ? 1 : 0;

	return dim->null_passes == 1;
}

/*
 * Fills a new cache entry with the result of the filter and a copy of
 * "value". A value that the filter refuses gets no copy: no row needs it.
 */
static void
star_am_reader_fill_entry(StarReader *reader, int column, StarValueEntry *entry,
						  Datum value)
{
	StarDimension *dim = &reader->dims[column];
	Form_pg_attribute att = TupleDescAttr(RelationGetDescr(dim->rel), 1);
	MemoryContext oldcxt;

	entry->value = (Datum) 0;
	entry->passes = (dim->filter == NULL ||
					 star_am_reader_filter(reader, column, value, false));
	if (!entry->passes)
		return;

	/* Copy the value into the cache memory. A large value is read in full. */
	oldcxt = MemoryContextSwitchTo(reader->cache_cxt);
	if (att->attlen == -1)
		entry->value = PointerGetDatum(PG_DETOAST_DATUM_COPY(value));
	else
		entry->value = datumCopy(value, att->attbyval, att->attlen);
	MemoryContextSwitchTo(oldcxt);
}

/* Returns the column "value" of the dimension table row in dim->slot. */
static Datum
star_am_reader_slot_value(StarDimension *dim)
{
	Datum		value;
	bool		isnull;

	/* The dimension table has the columns (id, value). */
	value = slot_getattr(dim->slot, 2, &isnull);
	if (isnull)
		elog(ERROR, "star_am: dimension table \"%s\" has a NULL value",
			 RelationGetRelationName(dim->rel));

	return value;
}

/*
 * Reads the full dimension table of "column" into the cache. It stops if the
 * caches get too large; the reader then goes on with the index.
 *
 * For a dimension with a filter it also makes a bit map of the refused ids.
 * A filter that keeps few values refuses most fact rows, and a test of one
 * bit is much faster than a search in the cache.
 */
static void
star_am_reader_preload(StarReader *reader, int column)
{
	StarDimension *dim = &reader->dims[column];
	TableScanDesc scan;
	int64		refused_max = -1;

	dim->preloaded = true;

	scan = table_beginscan(dim->rel, reader->snapshot, 0, NULL);

	while (table_scan_getnextslot(scan, ForwardScanDirection, dim->slot))
	{
		StarValueEntry *entry;
		bool		isnull;
		bool		found;
		int64		id;

		CHECK_FOR_INTERRUPTS();

		id = DatumGetInt64(slot_getattr(dim->slot, 1, &isnull));
		entry = starval_insert(dim->cache, id, &found);
		if (found)
			continue;

		star_am_reader_fill_entry(reader, column, entry,
								  star_am_reader_slot_value(dim));

		if (!entry->passes && id > refused_max)
			refused_max = id;

		if (MemoryContextMemAllocated(reader->cache_cxt, true) > STAR_AM_VALUE_CACHE_BYTES)
		{
			reader->cache_full = true;
			break;
		}
	}

	ExecClearTuple(dim->slot);
	table_endscan(scan);

	if (!reader->cache_full && refused_max >= 0 && refused_max <= STAR_AM_REFUSED_MAX_ID)
	{
		starval_iterator iterator;
		StarValueEntry *entry;

		dim->refused = MemoryContextAllocZero(reader->cache_cxt, refused_max / 8 + 1);
		dim->refused_max = refused_max;

		starval_start_iterate(dim->cache, &iterator);
		while ((entry = starval_iterate(dim->cache, &iterator)) != NULL)
		{
			if (!entry->passes && entry->id >= 0)
				dim->refused[entry->id / 8] |= (uint8) (1 << (entry->id % 8));
		}
	}
}

/*
 * Returns the cache entry of "id" in the dimension of "column": the value
 * that the dimension table has for the id, and the result of the filter.
 * The entry itself is valid only until the next call.
 */
static StarValueEntry *
star_am_reader_dimension_entry(StarReader *reader, int column, int64 id)
{
	StarDimension *dim = &reader->dims[column];
	StarValueEntry *entry;
	ScanKeyData key;
	bool		found;

	entry = starval_lookup(dim->cache, id);
	if (entry != NULL)
		return entry;

	/* Many ids were not in the cache: read the full table one time. */
	if (!dim->preloaded && ++dim->lookups > STAR_AM_PRELOAD_AFTER)
	{
		star_am_reader_preload(reader, column);

		entry = starval_lookup(dim->cache, id);
		if (entry != NULL)
			return entry;
	}

	/* Not in the cache: read the row with this id through the index. */
	ScanKeyInit(&key, 1, BTEqualStrategyNumber, F_INT8EQ, Int64GetDatum(id));
	index_rescan(dim->scan, &key, 1, NULL, 0);

	if (!index_getnext_slot(dim->scan, ForwardScanDirection, dim->slot))
		elog(ERROR, "star_am: id " INT64_FORMAT " is not in dimension table \"%s\"",
			 id, RelationGetRelationName(dim->rel));

	entry = starval_insert(dim->cache, id, &found);
	star_am_reader_fill_entry(reader, column, entry, star_am_reader_slot_value(dim));

	ExecClearTuple(dim->slot);

	/*
	 * The row that is built now can point to cached values, so the caches
	 * stay until the next row.
	 */
	if (MemoryContextMemAllocated(reader->cache_cxt, true) > STAR_AM_VALUE_CACHE_BYTES)
		reader->cache_full = true;

	return entry;
}

/*
 * Builds the star table row for the fact row in reader->fact_slot and stores
 * it in "slot". The values in "slot" stay valid until the next call for this
 * reader or until star_am_reader_close().
 *
 * Returns false and stores no row if a filter refuses the row.
 */
static bool
star_am_reader_store(StarReader *reader, TupleTableSlot *slot)
{
	TupleTableSlot *fact_slot = reader->fact_slot;
	int			i;

	ExecClearTuple(slot);

	/* The row before this one is not in use now, so the caches can go. */
	if (reader->cache_full)
		star_am_reader_reset_caches(reader);

	slot_getsomeattrs(fact_slot, reader->last_used);

	/* The filters first: a refused row needs no other dimension value. */
	for (i = 0; i < reader->nfilters; i++)
	{
		int			column = reader->filter_columns[i];

		if (fact_slot->tts_isnull[column])
		{
			if (!star_am_reader_null_passes(reader, column))
				return false;
		}
		else
		{
			StarDimension *dim = &reader->dims[column];
			int64		id = DatumGetInt64(fact_slot->tts_values[column]);

			if (dim->refused != NULL && id >= 0 && id <= dim->refused_max &&
				(dim->refused[id / 8] & (1 << (id % 8))) != 0)
				return false;

			if (!star_am_reader_dimension_entry(reader, column, id)->passes)
				return false;
		}
	}

	for (i = 0; i < reader->natts; i++)
	{
		if (!reader->used[i] || fact_slot->tts_isnull[i])
		{
			slot->tts_values[i] = (Datum) 0;
			slot->tts_isnull[i] = true;
			continue;
		}

		slot->tts_isnull[i] = false;

		/* A dimension column: the fact row has the id, the star row the value. */
		if (reader->dims[i].rel != NULL)
			slot->tts_values[i] = star_am_reader_dimension_entry(reader, i,
																 DatumGetInt64(fact_slot->tts_values[i]))->value;
		else
			slot->tts_values[i] = fact_slot->tts_values[i];
	}

	ExecStoreVirtualTuple(slot);

	/* The row pointer of a star table row is the row pointer of its fact row. */
	slot->tts_tid = fact_slot->tts_tid;

	return true;
}


/* ------------------------------------------------------------------------
 * SELECT (sequential scan)
 * ------------------------------------------------------------------------
 */

/*
 * Scan state.
 *
 * NOTE: some heap callbacks that this access method keeps (for example the
 * index build) cast the scan descriptor to HeapScanDesc. The heap part comes
 * first and stays zeroed, so that those casts read valid memory.
 */
typedef struct StarScanDescData
{
	HeapScanDescData heap;
	MemoryContext cxt;			/* memory context of the scan */
	StarReader *reader;			/* NULL until the first fetch */
	TableScanDesc fact_scan;	/* scan of the fact table */
} StarScanDescData;

typedef struct StarScanDescData *StarScanDesc;

/* A row of the star table is built from values, not stored as one tuple. */
static const TupleTableSlotOps *
star_am_slot_callbacks(Relation rel)
{
	return &TTSOpsVirtual;
}

static TableScanDesc
star_am_scan_begin(Relation rel, Snapshot snapshot, int nkeys,
				   struct ScanKeyData *key, ParallelTableScanDesc pscan,
				   uint32 flags)
{
	StarScanDesc scan;

	/* ANALYZE starts a scan too. star_am_scan_analyze_next_block() ends it. */
	if (!(flags & (SO_TYPE_SEQSCAN | SO_TYPE_ANALYZE)))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("star_am supports only sequential scans")));

	scan = palloc0(sizeof(StarScanDescData));
	scan->heap.rs_base.rs_rd = rel;
	scan->heap.rs_base.rs_snapshot = snapshot;
	scan->heap.rs_base.rs_nkeys = nkeys;
	scan->heap.rs_base.rs_flags = flags;
	scan->heap.rs_base.rs_parallel = pscan;
	scan->cxt = CurrentMemoryContext;

	/* The side tables are opened at the first fetch, so that EXPLAIN reads nothing. */
	return (TableScanDesc) scan;
}

static bool
star_am_scan_getnextslot(TableScanDesc sscan, ScanDirection direction,
						 TupleTableSlot *slot)
{
	StarScanDesc scan = (StarScanDesc) sscan;

	if (scan->reader == NULL)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(scan->cxt);

		Relation	fact;

		scan->reader = star_am_reader_open(sscan->rs_rd, sscan->rs_snapshot, NULL);
		fact = scan->reader->fact;

		/*
		 * The scan of the fact table has the type and the options of this
		 * scan. In a parallel scan it also has the shared state, so that the
		 * workers divide the blocks of the fact table between them. This
		 * scan owns the snapshot, so the fact table scan must not release it.
		 */
		scan->fact_scan = fact->rd_tableam->scan_begin(fact, sscan->rs_snapshot,
													   0, NULL,
													   sscan->rs_parallel,
													   sscan->rs_flags & ~SO_TEMP_SNAPSHOT);
		MemoryContextSwitchTo(oldcxt);
	}

	ExecClearTuple(slot);

	/* One fact row gives one star table row. */
	if (!table_scan_getnextslot(scan->fact_scan, direction, scan->reader->fact_slot))
		return false;

	star_am_reader_store(scan->reader, slot);
	slot->tts_tableOid = RelationGetRelid(sscan->rs_rd);

	return true;
}

static void
star_am_scan_rescan(TableScanDesc sscan, struct ScanKeyData *key,
					bool set_params, bool allow_strat,
					bool allow_sync, bool allow_pagemode)
{
	StarScanDesc scan = (StarScanDesc) sscan;

	if (scan->fact_scan != NULL)
		table_rescan(scan->fact_scan, NULL);
}

static void
star_am_scan_end(TableScanDesc sscan)
{
	StarScanDesc scan = (StarScanDesc) sscan;

	if (scan->reader != NULL)
	{
		table_endscan(scan->fact_scan);
		star_am_reader_close(scan->reader);
	}

	if (sscan->rs_flags & SO_TEMP_SNAPSHOT)
		UnregisterSnapshot(sscan->rs_snapshot);

	pfree(scan);
}


/* ------------------------------------------------------------------------
 * Parallel scan
 * ------------------------------------------------------------------------
 */

/*
 * Fills the state that the processes of a parallel scan share. The rows are
 * in the fact table, so the state describes the blocks of the fact table.
 * star_am_scan_getnextslot() gives this state to the fact table scan.
 *
 * The other two callbacks for the shared state are the heap callbacks. They
 * do not read the table.
 */
static Size
star_am_parallelscan_initialize(Relation rel, ParallelTableScanDesc pscan)
{
	Relation	fact = table_open(star_am_side_table_oid(rel, "_fact"),
								  AccessShareLock);
	Size		size = table_block_parallelscan_initialize(fact, pscan);

	/* Postgres expects the table of the query here, not the fact table. */
	pscan->phs_relid = RelationGetRelid(rel);

	table_close(fact, NoLock);

	return size;
}


/* ------------------------------------------------------------------------
 * Planner and ANALYZE
 * ------------------------------------------------------------------------
 */

/*
 * The planner asks for the size of the table. The rows are in the fact
 * table, so the answer is the size of the fact table.
 */
static void
star_am_relation_estimate_size(Relation rel, int32 *attr_widths,
							   BlockNumber *pages, double *tuples,
							   double *allvisfrac)
{
	Relation	fact = table_open(star_am_side_table_oid(rel, "_fact"),
								  AccessShareLock);

	/* attr_widths is for the columns of "rel", so the fact table gets none. */
	table_relation_estimate_size(fact, NULL, pages, tuples, allvisfrac);

	table_close(fact, NoLock);
}

/*
 * ANALYZE samples blocks of the table itself, and the table itself has no
 * blocks. The answer "no more blocks" lets ANALYZE finish without rows. The
 * side tables are heap tables, and ANALYZE collects their statistics.
 */
static bool
star_am_scan_analyze_next_block(TableScanDesc scan, ReadStream *stream)
{
	return false;
}


/* ------------------------------------------------------------------------
 * DELETE
 * ------------------------------------------------------------------------
 */

/*
 * Deletes the fact row. The dimension rows stay, also if no fact row uses
 * them after the delete.
 */
static TM_Result
star_am_tuple_delete(Relation rel, ItemPointer tid, CommandId cid,
					 Snapshot snapshot, Snapshot crosscheck, bool wait,
					 TM_FailureData *tmfd, bool changingPart)
{
	Relation	fact = table_open(star_am_side_table_oid(rel, "_fact"),
								  RowExclusiveLock);
	TM_Result	result;

	/* The row pointer of a star table row is the row pointer of its fact row. */
	result = table_tuple_delete(fact, tid, cid, snapshot, crosscheck, wait,
								tmfd, changingPart);

	table_close(fact, NoLock);

	return result;
}

/*
 * Fetches the row with the row pointer "tid". DELETE ... RETURNING uses it to
 * read the row that it deleted.
 */
static bool
star_am_tuple_fetch_row_version(Relation rel, ItemPointer tid,
								Snapshot snapshot, TupleTableSlot *slot)
{
	StarReader *reader;
	bool		found;

	/*
	 * DELETE ... RETURNING passes a snapshot that sees all row versions. The
	 * index scans of the dimension tables need a normal snapshot.
	 */
	reader = star_am_reader_open(rel, IsMVCCSnapshot(snapshot) ? snapshot : GetActiveSnapshot(),
								 NULL);

	ExecClearTuple(slot);

	found = table_tuple_fetch_row_version(reader->fact, tid, snapshot,
										  reader->fact_slot);
	if (found)
	{
		star_am_reader_store(reader, slot);
		slot->tts_tableOid = RelationGetRelid(rel);

		/* Copy the values into the slot before the reader releases them. */
		ExecMaterializeSlot(slot);
	}

	star_am_reader_close(reader);

	return found;
}


/* ------------------------------------------------------------------------
 * Commands that the sample does not implement
 * ------------------------------------------------------------------------
 */

static void
star_am_not_supported(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("star_am does not support UPDATE, MERGE and row locks")));
}

static TM_Result
star_am_tuple_update(Relation rel, ItemPointer otid, TupleTableSlot *slot,
					 CommandId cid, Snapshot snapshot, Snapshot crosscheck,
					 bool wait, TM_FailureData *tmfd, LockTupleMode *lockmode,
					 TU_UpdateIndexes *update_indexes)
{
	star_am_not_supported();
	return TM_Ok;				/* not reached */
}

static TM_Result
star_am_tuple_lock(Relation rel, ItemPointer tid, Snapshot snapshot,
				   TupleTableSlot *slot, CommandId cid, LockTupleMode mode,
				   LockWaitPolicy wait_policy, uint8 flags,
				   TM_FailureData *tmfd)
{
	star_am_not_supported();
	return TM_Ok;				/* not reached */
}


/* ------------------------------------------------------------------------
 * Custom scan "StarScan"
 *
 * The sequential scan above gets no information about the query: it must
 * build all columns of all rows. So the planner hook below replaces each
 * sequential scan of a star table by the custom scan "StarScan". A custom
 * scan sees the plan, and that gives two things:
 *
 *   - It reads only the columns that the query uses. An unused dimension
 *     column costs no lookup.
 *   - A WHERE condition on one dimension column becomes a filter of the
 *     reader: evaluated once for each different value, and a refused fact
 *     row is not built.
 *
 * The sequential scan stays for the callers that do not plan a query, COPY
 * TO for example, and for star_am.custom_scan = off.
 *
 * Index on the fact table: the owner can create a B-tree index on the fact
 * table whose first column is the id column of a dimension, for example
 * CREATE INDEX ON sales_fact (customer_id). For a condition "column = value"
 * or "column IN (values)" on that dimension the planner then also gets a
 * StarScan path that reads the fact table through the index:
 *
 *   1. find the ids of the values in the dimension table;
 *   2. for each id, read the fact rows with that id through the index.
 *
 * The planner selects it by cost, as it selects an index scan of a heap
 * table. That path does not run in parallel workers.
 *
 * Dimension ids: for GROUP BY on a dimension column the scan can return the
 * id of the fact row in place of the value. See "GROUP BY on dimension ids"
 * below. The plan node then has a row of its own: all columns of the table,
 * then one bigint column for each such id.
 * ------------------------------------------------------------------------
 */

static bool star_am_custom_scan = true; /* the setting star_am.custom_scan */

static set_rel_pathlist_hook_type star_am_prev_set_rel_pathlist = NULL;

static Plan *star_am_plan_custom_path(PlannerInfo *root, RelOptInfo *rel,
									  CustomPath *best_path, List *tlist,
									  List *clauses, List *custom_plans);
static Node *star_am_create_scan_state(CustomScan *cscan);
static void star_am_custom_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *star_am_custom_exec(CustomScanState *node);
static void star_am_custom_end(CustomScanState *node);
static void star_am_custom_rescan(CustomScanState *node);
static Size star_am_custom_estimate_dsm(CustomScanState *node, ParallelContext *pcxt);
static void star_am_custom_initialize_dsm(CustomScanState *node, ParallelContext *pcxt,
										  void *coordinate);
static void star_am_custom_reinitialize_dsm(CustomScanState *node, ParallelContext *pcxt,
											void *coordinate);
static void star_am_custom_initialize_worker(CustomScanState *node, shm_toc *toc,
											 void *coordinate);
static void star_am_custom_explain(CustomScanState *node, List *ancestors,
								   ExplainState *es);

static const CustomPathMethods star_am_path_methods = {
	.CustomName = "StarScan",
	.PlanCustomPath = star_am_plan_custom_path,
};

static const CustomScanMethods star_am_scan_methods = {
	.CustomName = "StarScan",
	.CreateCustomScanState = star_am_create_scan_state,
};

static const CustomExecMethods star_am_exec_methods = {
	.CustomName = "StarScan",
	.BeginCustomScan = star_am_custom_begin,
	.ExecCustomScan = star_am_custom_exec,
	.EndCustomScan = star_am_custom_end,
	.ReScanCustomScan = star_am_custom_rescan,
	.EstimateDSMCustomScan = star_am_custom_estimate_dsm,
	.InitializeDSMCustomScan = star_am_custom_initialize_dsm,
	.ReInitializeDSMCustomScan = star_am_custom_reinitialize_dsm,
	.InitializeWorkerCustomScan = star_am_custom_initialize_worker,
	.ExplainCustomScan = star_am_custom_explain,
};

typedef struct StarScanState
{
	CustomScanState css;		/* must be first */
	bool	   *used;			/* for each column: the plan reads it */
	ExprState **filters;		/* for each column: its filter, or NULL */
	ExprContext *filter_econtext;
	TupleTableSlot *filter_slot;
	StarReader *reader;			/* NULL until the first fetch */
	TableScanDesc fact_scan;	/* scan of the fact table */

	/* Scan through an index of the fact table. See star_am_custom_next_indexed(). */
	Oid			fact_index_oid; /* InvalidOid: the scan reads the full fact table */
	int			index_column;	/* the dimension column of the index condition */
	Oid			index_opno;		/* its operator: column = value */
	Oid			index_collation;	/* the collation that the operator uses */
	bool		index_is_array; /* the condition is column = ANY (array) */
	ExprState  *index_values;	/* the value or the array of the condition */
	Relation	fact_index;		/* NULL until the first fetch */
	IndexScanDesc index_scan;
	int64	   *ids;			/* the dimension ids to read, in rising order */
	int			nids;
	int			next_id;		/* the entry of "ids" that the scan reads next */
	bool		id_open;		/* the index scan is in the rows of an id */

	/* Dimension columns (from 0) whose id the scan returns in an extra column. */
	int			nid_columns;
	int		   *id_columns;
} StarScanState;

/*
 * The private list of a StarScan path and plan node. NIL: a scan of the full
 * fact table that returns no ids. Else three entries:
 *   1. the index of the fact table that the scan reads through, or 0;
 *   2. the column (from 1) of the condition for that index, or 0;
 *   3. the dimension columns (from 1) whose id the scan returns.
 */
static Oid
star_am_private_fact_index(List *private)
{
	return (private == NIL) ? InvalidOid : (Oid) intVal(linitial(private));
}

static List *
star_am_private_id_columns(List *private)
{
	return (private == NIL) ? NIL : (List *) lthird(private);
}

/*
 * The expression that stands for "the id of this dimension column" in a
 * plan. No one evaluates it: the scan stores the id, and the plan nodes above
 * the scan read it as a column of their input.
 */
static Node *
star_am_id_expr(Var *var)
{
	return (Node *) makeRelabelType((Expr *) copyObject(var), INT8OID, -1, InvalidOid,
									COERCE_IMPLICIT_CAST);
}


/* ----- planner ----- */

/*
 * Replaces each sequential scan path in "paths" by a StarScan path with the
 * same costs and the same row estimate. A path for parallel workers stays a
 * path for parallel workers.
 */
static void
star_am_replace_seqscan_paths(List *paths)
{
	ListCell   *lc;

	foreach(lc, paths)
	{
		Path	   *path = (Path *) lfirst(lc);
		CustomPath *cpath;

		if (path->pathtype != T_SeqScan)
			continue;

		cpath = makeNode(CustomPath);
		cpath->path = *path;
		cpath->path.type = T_CustomPath;
		cpath->path.pathtype = T_CustomScan;
		cpath->flags = CUSTOMPATH_SUPPORT_BACKWARD_SCAN | CUSTOMPATH_SUPPORT_PROJECTION;
		cpath->methods = &star_am_path_methods;

		lfirst(lc) = cpath;
	}
}

/* Returns "node" without the type relabels that the parser put around it. */
static Node *
star_am_strip_relabel(Node *node)
{
	while (node != NULL && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node;
}

/*
 * Tests if "clause" has the form that an index of the fact table can serve:
 * "column = value" or "column = ANY (array)", where the column is a column of
 * the table "relid" and the other side reads no column.
 *
 * Returns the number of the column (from 1), or 0. For a match it sets the
 * operator (with the column on the left), the collation of the comparison,
 * the expression of the value or array, and "is_array".
 */
static AttrNumber
star_am_index_clause_column(Node *clause, Index relid, Oid *opno, Oid *collation,
							Node **values, bool *is_array)
{
	Node	   *left;
	Node	   *right;
	Var		   *var;

	if (IsA(clause, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) clause;

		if (list_length(op->args) != 2)
			return 0;

		left = (Node *) linitial(op->args);
		right = (Node *) lsecond(op->args);
		*opno = op->opno;
		*collation = op->inputcollid;
		*is_array = false;

		/* value = column: use the operator for column = value. */
		if (!IsA(star_am_strip_relabel(left), Var))
		{
			Node	   *swap = left;

			left = right;
			right = swap;
			*opno = get_commutator(op->opno);
			if (!OidIsValid(*opno))
				return 0;
		}
	}
	else if (IsA(clause, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *op = (ScalarArrayOpExpr *) clause;

		if (!op->useOr)
			return 0;

		left = (Node *) linitial(op->args);
		right = (Node *) lsecond(op->args);
		*opno = op->opno;
		*collation = op->inputcollid;
		*is_array = true;
	}
	else
		return 0;

	/* The operator must be an "equal" operator of a B-tree. */
	if (!op_mergejoinable(*opno, exprType(left)))
		return 0;

	var = (Var *) star_am_strip_relabel(left);
	if (!IsA(var, Var) || var->varno != relid || var->varlevelsup != 0 ||
		var->varattno <= 0 || contain_var_clause(right))
		return 0;

	*values = right;

	return var->varattno;
}

/*
 * Returns true if a query can read through the B-tree index now. Postgres
 * has the same tests for the indexes of a heap table.
 */
static bool
star_am_index_usable(Relation index)
{
	Form_pg_index form = index->rd_index;

	if (index->rd_rel->relam != BTREE_AM_OID || !form->indisvalid)
		return false;

	/* A partial index has not all rows. */
	if (!heap_attisnull(index->rd_indextuple, Anum_pg_index_indpred, NULL))
		return false;

	/* A new index can miss rows that an old snapshot still sees. */
	if (form->indcheckxmin &&
		!TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),
							   TransactionXmin))
		return false;

	return true;
}

/*
 * Returns an index of the fact table whose first column is the column
 * "attno" (from 1) of the fact table, or InvalidOid.
 */
static Oid
star_am_fact_index_for(Relation fact, AttrNumber attno)
{
	List	   *oids = RelationGetIndexList(fact);
	Oid			result = InvalidOid;
	ListCell   *lc;

	foreach(lc, oids)
	{
		Relation	index = index_open(lfirst_oid(lc), AccessShareLock);

		if (star_am_index_usable(index) &&
			index->rd_index->indkey.values[0] == attno &&
			index->rd_opcintype[0] == INT8OID)
			result = RelationGetRelid(index);

		index_close(index, NoLock);

		if (OidIsValid(result))
			break;
	}

	list_free(oids);

	return result;
}

static bool star_am_is_dimension_filter(RelOptInfo *rel, StarLayout *layout,
										RestrictInfo *rinfo);

/*
 * Adds a StarScan path through an index of the fact table for each condition
 * of the query that such an index can serve.
 */
static void
star_am_add_index_paths(PlannerInfo *root, RelOptInfo *rel, Relation relation)
{
	StarLayout *layout;
	Relation	fact = NULL;
	ListCell   *lc;

	/* A path of this table alone cannot read columns of other tables. */
	if (!bms_is_empty(rel->lateral_relids))
		return;

	layout = star_am_layout(relation);

	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		AttrNumber	attno;
		Oid			opno;
		Oid			collation;
		Node	   *values;
		bool		is_array;
		Oid			index;
		Relation	dim;
		BlockNumber dim_pages;
		double		dim_tuples;
		double		dim_allvisfrac;
		double		nvalues;
		double		rows;
		double		pages;
		CustomPath *cpath;

		if (rinfo->pseudoconstant || !star_am_is_dimension_filter(rel, layout, rinfo))
			continue;

		attno = star_am_index_clause_column((Node *) rinfo->clause, rel->relid,
											&opno, &collation, &values, &is_array);
		if (attno == 0)
			continue;

		/* The lock stays until the end of the transaction, as for the star table. */
		if (fact == NULL)
			fact = table_open(layout->fact, AccessShareLock);
		if (!fact->rd_rel->relhasindex)
			break;

		index = star_am_fact_index_for(fact, attno);
		if (!OidIsValid(index))
			continue;

		/*
		 * Row estimate: each value of the dimension has the same number of
		 * fact rows.
		 */
		dim = table_open(layout->dims[attno - 1], AccessShareLock);
		estimate_rel_size(dim, NULL, &dim_pages, &dim_tuples, &dim_allvisfrac);
		table_close(dim, NoLock);

		nvalues = is_array ? estimate_array_length(root, values) : 1;
		rows = clamp_row_est(rel->tuples * Min(1.0, nvalues / Max(dim_tuples, 1.0)));

		/* Each row can be in another page, but there are no more pages than that. */
		pages = Min(rows, (double) rel->pages);

		cpath = makeNode(CustomPath);
		cpath->path.pathtype = T_CustomScan;
		cpath->path.parent = rel;
		cpath->path.pathtarget = rel->reltarget;
		cpath->path.param_info = NULL;
		cpath->path.parallel_aware = false;
		cpath->path.parallel_safe = rel->consider_parallel;
		cpath->path.parallel_workers = 0;
		cpath->path.rows = rel->rows;
		cpath->path.pathkeys = NIL;

		/* For each value: a search in an index of the dimension and of the fact table. */
		cpath->path.startup_cost = rel->baserestrictcost.startup;
		cpath->path.total_cost = cpath->path.startup_cost +
			nvalues * 4 * random_page_cost +
			pages * random_page_cost +
			ceil(rows / 256) * random_page_cost +
			rows * (cpu_index_tuple_cost + cpu_tuple_cost + rel->baserestrictcost.per_tuple) +
			rel->reltarget->cost.startup + rows * rel->reltarget->cost.per_tuple;

		cpath->flags = CUSTOMPATH_SUPPORT_PROJECTION;
		cpath->custom_private = list_make3(makeInteger((int) index), makeInteger(attno), NIL);
		cpath->methods = &star_am_path_methods;

		add_path(rel, &cpath->path);
	}

	if (fact != NULL)
		table_close(fact, NoLock);
	pfree(layout);
}

/* The planner calls it when it has the scan paths of a table. */
static void
star_am_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel, Index rti,
						 RangeTblEntry *rte)
{
	Relation	relation;
	bool		is_star_table;

	if (star_am_prev_set_rel_pathlist)
		star_am_prev_set_rel_pathlist(root, rel, rti, rte);

	if (!star_am_custom_scan ||
		rte->rtekind != RTE_RELATION ||
		rte->relkind != RELKIND_RELATION ||
		rte->tablesample != NULL)
		return;

	/* The planner holds a lock on the table. */
	relation = table_open(rte->relid, NoLock);
	is_star_table = (relation->rd_tableam == &star_am_methods);

	if (is_star_table)
	{
		star_am_replace_seqscan_paths(rel->pathlist);
		star_am_replace_seqscan_paths(rel->partial_pathlist);
		star_am_add_index_paths(root, rel, relation);
	}

	table_close(relation, NoLock);
}

/* Returns true if the expression reads a parameter that can change in a rescan. */
static bool
star_am_exec_param_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC)
		return true;
	return expression_tree_walker(node, star_am_exec_param_walker, context);
}

/*
 * Returns true if the reader can evaluate the condition once for each
 * different value of one dimension column:
 *   - it reads this table only, and exactly one column, a dimension;
 *   - its result for one value does not change while the query runs;
 *   - row level security permits to evaluate it before other conditions.
 */
static bool
star_am_is_dimension_filter(RelOptInfo *rel, StarLayout *layout, RestrictInfo *rinfo)
{
	Node	   *clause = (Node *) rinfo->clause;
	Bitmapset  *attrs = NULL;
	int			attno;

	if (!bms_equal(rinfo->clause_relids, rel->relids))
		return false;

	if (!restriction_is_securely_promotable(rinfo, rel))
		return false;

	if (contain_volatile_functions(clause) ||
		contain_subplans(clause) ||
		star_am_exec_param_walker(clause, NULL))
		return false;

	pull_varattnos(clause, rel->relid, &attrs);
	if (bms_membership(attrs) != BMS_SINGLETON)
		return false;

	/* Not a system column and not the whole row. */
	attno = bms_singleton_member(attrs) + FirstLowInvalidHeapAttributeNumber;
	if (attno <= 0)
		return false;

	return OidIsValid(layout->dims[attno - 1]);
}

/* Makes the plan node of a StarScan path. */
static Plan *
star_am_plan_custom_path(PlannerInfo *root, RelOptInfo *rel,
						 CustomPath *best_path, List *tlist,
						 List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);
	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	Relation	relation = table_open(rte->relid, NoLock);
	StarLayout *layout = star_am_layout(relation);
	List	   *filters = NIL;
	List	   *quals = NIL;
	List	   *id_columns = star_am_private_id_columns(best_path->custom_private);
	ListCell   *lc;

	/*
	 * A scan that returns ids has a row of its own: the columns of the table,
	 * then the ids.
	 */
	if (id_columns != NIL)
	{
		TupleDesc	tupdesc = RelationGetDescr(relation);
		List	   *scan_tlist = NIL;
		int			i;

		for (i = 0; i < tupdesc->natts; i++)
		{
			Form_pg_attribute att = TupleDescAttr(tupdesc, i);
			Expr	   *expr;

			if (att->attisdropped)
				expr = (Expr *) makeNullConst(INT4OID, -1, InvalidOid);
			else
				expr = (Expr *) makeVar(rel->relid, i + 1, att->atttypid, att->atttypmod,
										att->attcollation, 0);

			scan_tlist = lappend(scan_tlist, makeTargetEntry(expr, i + 1, NULL, false));
		}

		foreach(lc, id_columns)
		{
			Form_pg_attribute att = TupleDescAttr(tupdesc, lfirst_int(lc) - 1);
			Var		   *var = makeVar(rel->relid, lfirst_int(lc), att->atttypid,
									  att->atttypmod, att->attcollation, 0);

			scan_tlist = lappend(scan_tlist,
								 makeTargetEntry((Expr *) star_am_id_expr(var),
												 list_length(scan_tlist) + 1, NULL, false));
		}

		cscan->custom_scan_tlist = scan_tlist;
	}

	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		/* Postgres evaluates a condition without columns above the scan. */
		if (rinfo->pseudoconstant)
			continue;

		if (star_am_is_dimension_filter(rel, layout, rinfo))
			filters = lappend(filters, rinfo->clause);
		else
			quals = lappend(quals, rinfo->clause);
	}

	/*
	 * A saved plan depends on the indexes of the fact table: CREATE INDEX
	 * and DROP INDEX on the fact table make Postgres plan the query again.
	 */
	root->glob->relationOids = lappend_oid(root->glob->relationOids, layout->fact);

	table_close(relation, NoLock);
	pfree(layout);

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = quals;
	cscan->scan.scanrelid = rel->relid;
	cscan->flags = best_path->flags;
	cscan->custom_exprs = filters;	/* the filters of the reader */
	cscan->custom_private = best_path->custom_private;
	cscan->methods = &star_am_scan_methods;

	return &cscan->scan.plan;
}


/* ----- executor ----- */

static Node *
star_am_create_scan_state(CustomScan *cscan)
{
	StarScanState *state = (StarScanState *) newNode(sizeof(StarScanState),
													 T_CustomScanState);

	state->css.methods = &star_am_exec_methods;

	return (Node *) state;
}

/*
 * Finds the columns that the plan reads and prepares the filters. It does
 * not open the side tables, so that EXPLAIN reads nothing.
 */
static void
star_am_custom_begin(CustomScanState *node, EState *estate, int eflags)
{
	StarScanState *state = (StarScanState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	Index		scanrelid = cscan->scan.scanrelid;
	TupleDesc	tupdesc = RelationGetDescr(node->ss.ss_currentRelation);
	int			natts = tupdesc->natts;
	Bitmapset  *attrs = NULL;
	List	  **clauses = palloc0(natts * sizeof(List *));
	List	   *id_columns = star_am_private_id_columns(cscan->custom_private);
	bool		whole_row;
	ListCell   *lc;
	int			i;

	/*
	 * A scan that returns ids has a row of its own, and the expressions of
	 * the plan node read that row: column i of it is column i of the table.
	 */
	if (id_columns != NIL)
		scanrelid = INDEX_VAR;

	state->nid_columns = list_length(id_columns);
	state->id_columns = palloc(state->nid_columns * sizeof(int));
	i = 0;
	foreach(lc, id_columns)
		state->id_columns[i++] = lfirst_int(lc) - 1;

	pull_varattnos((Node *) cscan->scan.plan.targetlist, scanrelid, &attrs);
	pull_varattnos((Node *) cscan->scan.plan.qual, scanrelid, &attrs);
	pull_varattnos((Node *) cscan->custom_exprs, scanrelid, &attrs);

	whole_row = bms_is_member(0 - FirstLowInvalidHeapAttributeNumber, attrs);

	state->used = palloc(natts * sizeof(bool));
	for (i = 0; i < natts; i++)
		state->used[i] = whole_row ||
			bms_is_member(i + 1 - FirstLowInvalidHeapAttributeNumber, attrs);

	/* Each filter reads one column: star_am_is_dimension_filter(). */
	foreach(lc, cscan->custom_exprs)
	{
		Node	   *clause = (Node *) lfirst(lc);
		Bitmapset  *clause_attrs = NULL;

		pull_varattnos(clause, scanrelid, &clause_attrs);
		i = bms_singleton_member(clause_attrs) + FirstLowInvalidHeapAttributeNumber - 1;
		clauses[i] = lappend(clauses[i], clause);
	}

	state->filters = palloc0(natts * sizeof(ExprState *));
	for (i = 0; i < natts; i++)
	{
		if (clauses[i] != NIL)
			state->filters[i] = ExecInitQual(clauses[i], &node->ss.ps);
	}

	if (cscan->custom_exprs != NIL)
	{
		state->filter_econtext = CreateExprContext(estate);

		/* The row that a filter reads: NULL in all columns but its own. */
		state->filter_slot = MakeSingleTupleTableSlot(tupdesc, &TTSOpsVirtual);
		memset(state->filter_slot->tts_values, 0, natts * sizeof(Datum));
		memset(state->filter_slot->tts_isnull, true, natts * sizeof(bool));
		ExecStoreVirtualTuple(state->filter_slot);
	}

	/* The scan through an index of the fact table: find its condition. */
	if (OidIsValid(star_am_private_fact_index(cscan->custom_private)))
	{
		state->fact_index_oid = star_am_private_fact_index(cscan->custom_private);
		state->index_column = intVal(lsecond(cscan->custom_private)) - 1;

		foreach(lc, cscan->custom_exprs)
		{
			Node	   *values;

			if (star_am_index_clause_column((Node *) lfirst(lc), scanrelid,
											&state->index_opno, &state->index_collation,
											&values, &state->index_is_array) ==
				state->index_column + 1)
			{
				state->index_values = ExecInitExpr((Expr *) values, &node->ss.ps);
				break;
			}
		}

		if (state->index_values == NULL)
			elog(ERROR, "star_am: the plan has no condition for the index of the fact table");
	}
}

/* Opens the side tables if they are not open. */
static void
star_am_custom_open(StarScanState *state)
{
	EState	   *estate = state->css.ss.ps.state;
	Relation	rel = state->css.ss.ss_currentRelation;
	MemoryContext oldcxt;
	int			i;

	if (state->reader != NULL)
		return;

	oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

	state->reader = star_am_reader_open(rel, estate->es_snapshot, state->used);

	for (i = 0; i < state->reader->natts; i++)
	{
		if (state->filters[i] != NULL)
			star_am_reader_set_filter(state->reader, i, state->filters[i],
									  state->filter_econtext, state->filter_slot);
	}

	/* The reader must read the fact columns of the ids that the scan returns. */
	for (i = 0; i < state->nid_columns; i++)
		state->reader->last_used = Max(state->reader->last_used, state->id_columns[i] + 1);

	MemoryContextSwitchTo(oldcxt);
}

static int
star_am_compare_ids(const void *a, const void *b)
{
	int64		ia = *(const int64 *) a;
	int64		ib = *(const int64 *) b;

	return (ia > ib) - (ia < ib);
}

static void
star_am_custom_add_id(StarScanState *state, int *capacity, int64 id)
{
	if (state->nids == *capacity)
	{
		*capacity *= 2;
		state->ids = repalloc(state->ids, *capacity * sizeof(int64));
	}
	state->ids[state->nids++] = id;
}

/*
 * Fills state->ids with the ids of the dimension values that pass the index
 * condition. The caller is in the memory context of the query.
 *
 * Fast way: the dimension table has a unique index on the value. If the
 * operator of the condition is the "equal" operator of that index, each value
 * of the condition is one search in the index.
 *
 * Other way (another collation or type than the index has): read the full
 * dimension table and evaluate the filter of the column for each value.
 */
static void
star_am_custom_collect_ids(StarScanState *state)
{
	StarReader *reader = state->reader;
	int			column = state->index_column;
	StarDimension *dim = &reader->dims[column];
	Relation	value_index = NULL;
	Oid			righttype = InvalidOid;
	List	   *oids = RelationGetIndexList(dim->rel);
	int			capacity = 16;
	bool		isnull;
	ListCell   *lc;
	int			i;
	int			n;

	state->ids = palloc(capacity * sizeof(int64));
	state->nids = 0;

	/* The dimension table has the columns (id, value). */
	foreach(lc, oids)
	{
		Relation	index = index_open(lfirst_oid(lc), AccessShareLock);

		if (star_am_index_usable(index) &&
			index->rd_index->indkey.values[0] == 2 &&
			index->rd_indcollation[0] == state->index_collation &&
			get_op_opfamily_strategy(state->index_opno, index->rd_opfamily[0]) == BTEqualStrategyNumber)
		{
			Oid			lefttype;
			int			strategy;

			get_op_opfamily_properties(state->index_opno, index->rd_opfamily[0], false,
									   &strategy, &lefttype, &righttype);
			if (lefttype == index->rd_opcintype[0])
			{
				value_index = index;
				break;
			}
		}

		index_close(index, NoLock);
	}

	list_free(oids);

	if (value_index != NULL)
	{
		ExprContext *econtext = state->css.ss.ps.ps_ExprContext;
		IndexScanDesc scan;
		Datum		value;
		Datum	   *values = &value;
		bool	   *nulls = &isnull;
		int			nvalues = 1;

		value = ExecEvalExprSwitchContext(state->index_values, econtext, &isnull);

		if (state->index_is_array)
		{
			nvalues = 0;

			if (!isnull)
			{
				ArrayType  *array = DatumGetArrayTypeP(value);
				int16		typlen;
				bool		typbyval;
				char		typalign;

				get_typlenbyvalalign(ARR_ELEMTYPE(array), &typlen, &typbyval, &typalign);
				deconstruct_array(array, ARR_ELEMTYPE(array), typlen, typbyval, typalign,
								  &values, &nulls, &nvalues);
			}
		}

		scan = index_beginscan(dim->rel, value_index, reader->snapshot, 1, 0);

		/* "column = NULL" is not true for any row. */
		for (i = 0; i < nvalues; i++)
		{
			ScanKeyData key;

			if (nulls[i])
				continue;

			ScanKeyEntryInitialize(&key, 0, 1, BTEqualStrategyNumber, righttype,
								   state->index_collation, get_opcode(state->index_opno),
								   values[i]);
			index_rescan(scan, &key, 1, NULL, 0);

			while (index_getnext_slot(scan, ForwardScanDirection, dim->slot))
				star_am_custom_add_id(state, &capacity,
									  DatumGetInt64(slot_getattr(dim->slot, 1, &isnull)));
		}

		index_endscan(scan);
		index_close(value_index, NoLock);
	}
	else
	{
		TableScanDesc scan = table_beginscan(dim->rel, reader->snapshot, 0, NULL);

		while (table_scan_getnextslot(scan, ForwardScanDirection, dim->slot))
		{
			CHECK_FOR_INTERRUPTS();

			if (star_am_reader_filter(reader, column, star_am_reader_slot_value(dim), false))
				star_am_custom_add_id(state, &capacity,
									  DatumGetInt64(slot_getattr(dim->slot, 1, &isnull)));
		}

		table_endscan(scan);
	}

	ExecClearTuple(dim->slot);

	/* Rising order, and each id one time: IN ('a', 'a'). */
	qsort(state->ids, state->nids, sizeof(int64), star_am_compare_ids);
	for (i = 0, n = 0; i < state->nids; i++)
	{
		if (n == 0 || state->ids[n - 1] != state->ids[i])
			state->ids[n++] = state->ids[i];
	}
	state->nids = n;
}

/*
 * Reads the next fact row through the index of the fact table into the fact
 * row of the reader: the rows of the first id, then of the next id.
 * Returns false at the end.
 */
static bool
star_am_custom_next_indexed(StarScanState *state)
{
	EState	   *estate = state->css.ss.ps.state;
	StarReader *reader = state->reader;

	if (state->fact_index == NULL)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

		star_am_custom_collect_ids(state);

		state->fact_index = index_open(state->fact_index_oid, AccessShareLock);
		state->index_scan = index_beginscan(reader->fact, state->fact_index,
											estate->es_snapshot, 1, 0);
		MemoryContextSwitchTo(oldcxt);
	}

	for (;;)
	{
		if (!state->id_open)
		{
			ScanKeyData key;

			if (state->next_id >= state->nids)
				return false;

			ScanKeyInit(&key, 1, BTEqualStrategyNumber, F_INT8EQ,
						Int64GetDatum(state->ids[state->next_id]));
			index_rescan(state->index_scan, &key, 1, NULL, 0);
			state->next_id++;
			state->id_open = true;
		}

		if (index_getnext_slot(state->index_scan, ForwardScanDirection, reader->fact_slot))
			return true;

		state->id_open = false;
	}
}

/* Stores the ids in "slot": the columns after the columns of the table. */
static pg_noinline void
star_am_custom_store_ids(StarScanState *state, TupleTableSlot *slot)
{
	TupleTableSlot *fact_slot = state->reader->fact_slot;
	int			natts = state->reader->natts;
	int			i;

	for (i = 0; i < state->nid_columns; i++)
	{
		slot->tts_values[natts + i] = fact_slot->tts_values[state->id_columns[i]];
		slot->tts_isnull[natts + i] = fact_slot->tts_isnull[state->id_columns[i]];
	}
}

/* Returns the next row that passes the filters of the reader. */
static TupleTableSlot *
star_am_custom_next(ScanState *ss)
{
	StarScanState *state = (StarScanState *) ss;
	EState	   *estate = ss->ps.state;
	TupleTableSlot *slot = ss->ss_ScanTupleSlot;

	star_am_custom_open(state);

	/* A scan in parallel workers has its fact table scan already. */
	if (state->fact_scan == NULL && !OidIsValid(state->fact_index_oid))
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

		state->fact_scan = table_beginscan(state->reader->fact, estate->es_snapshot,
										   0, NULL);
		MemoryContextSwitchTo(oldcxt);
	}

	for (;;)
	{
		CHECK_FOR_INTERRUPTS();

		if (OidIsValid(state->fact_index_oid))
		{
			if (!star_am_custom_next_indexed(state))
				return ExecClearTuple(slot);
		}
		else if (!table_scan_getnextslot(state->fact_scan, estate->es_direction,
										 state->reader->fact_slot))
			return ExecClearTuple(slot);

		if (star_am_reader_store(state->reader, slot))
		{
			if (state->nid_columns > 0)
				star_am_custom_store_ids(state, slot);

			slot->tts_tableOid = RelationGetRelid(ss->ss_currentRelation);
			return slot;
		}
	}
}

/* Postgres calls it for a row that another transaction changed. No UPDATE here. */
static bool
star_am_custom_recheck(ScanState *ss, TupleTableSlot *slot)
{
	return true;
}

/* ExecScan() evaluates the other conditions and builds the result row. */
static TupleTableSlot *
star_am_custom_exec(CustomScanState *node)
{
	return ExecScan(&node->ss, star_am_custom_next, star_am_custom_recheck);
}

static void
star_am_custom_rescan(CustomScanState *node)
{
	StarScanState *state = (StarScanState *) node;

	if (state->fact_scan != NULL)
		table_rescan(state->fact_scan, NULL);

	/* The ids stay: the values of the condition do not change in a rescan. */
	state->next_id = 0;
	state->id_open = false;

	ExecScanReScan(&node->ss);
}

static void
star_am_custom_end(CustomScanState *node)
{
	StarScanState *state = (StarScanState *) node;

	if (state->fact_scan != NULL)
		table_endscan(state->fact_scan);

	if (state->fact_index != NULL)
	{
		index_endscan(state->index_scan);
		index_close(state->fact_index, NoLock);
	}

	if (state->reader != NULL)
		star_am_reader_close(state->reader);

	if (state->filter_slot != NULL)
		ExecDropSingleTupleTableSlot(state->filter_slot);
}

/*
 * Parallel scan: the processes share the state of a parallel scan of the
 * fact table, so they divide the blocks of the fact table between them.
 */
static Size
star_am_custom_estimate_dsm(CustomScanState *node, ParallelContext *pcxt)
{
	StarScanState *state = (StarScanState *) node;

	star_am_custom_open(state);

	return table_parallelscan_estimate(state->reader->fact, node->ss.ps.state->es_snapshot);
}

static void
star_am_custom_initialize_dsm(CustomScanState *node, ParallelContext *pcxt,
							  void *coordinate)
{
	StarScanState *state = (StarScanState *) node;
	EState	   *estate = node->ss.ps.state;
	ParallelTableScanDesc pscan = (ParallelTableScanDesc) coordinate;
	MemoryContext oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

	table_parallelscan_initialize(state->reader->fact, pscan, estate->es_snapshot);
	state->fact_scan = table_beginscan_parallel(state->reader->fact, pscan);

	MemoryContextSwitchTo(oldcxt);
}

static void
star_am_custom_reinitialize_dsm(CustomScanState *node, ParallelContext *pcxt,
								void *coordinate)
{
	StarScanState *state = (StarScanState *) node;

	table_parallelscan_reinitialize(state->reader->fact,
									(ParallelTableScanDesc) coordinate);
}

static void
star_am_custom_initialize_worker(CustomScanState *node, shm_toc *toc,
								 void *coordinate)
{
	StarScanState *state = (StarScanState *) node;
	MemoryContext oldcxt;

	star_am_custom_open(state);

	oldcxt = MemoryContextSwitchTo(node->ss.ps.state->es_query_cxt);
	state->fact_scan = table_beginscan_parallel(state->reader->fact,
												(ParallelTableScanDesc) coordinate);
	MemoryContextSwitchTo(oldcxt);
}

/* Returns the names of the columns (numbered from 1) of a table: "a, b". */
static char *
star_am_column_names(Oid table, List *columns)
{
	StringInfoData buf;
	ListCell   *lc;

	initStringInfo(&buf);
	foreach(lc, columns)
	{
		if (buf.len > 0)
			appendStringInfoString(&buf, ", ");
		appendStringInfoString(&buf, quote_identifier(get_attname(table, lfirst_int(lc), false)));
	}

	return buf.data;
}

/* EXPLAIN shows the conditions that the reader evaluates. */
static void
star_am_custom_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	List	   *id_columns = star_am_private_id_columns(cscan->custom_private);
	List	   *context;
	char	   *text;

	if (OidIsValid(star_am_private_fact_index(cscan->custom_private)))
		ExplainPropertyText("Fact Index",
							get_rel_name(star_am_private_fact_index(cscan->custom_private)), es);

	if (id_columns != NIL)
		ExplainPropertyText("Dimension Ids",
							star_am_column_names(RelationGetRelid(node->ss.ss_currentRelation),
												 id_columns), es);

	if (cscan->custom_exprs == NIL)
		return;

	context = set_deparse_context_plan(es->deparse_cxt, node->ss.ps.plan, ancestors);
	text = deparse_expression((Node *) make_ands_explicit(cscan->custom_exprs),
							  context, false, false);

	ExplainPropertyText("Dimension Filter", text, es);
}


/* ------------------------------------------------------------------------
 * GROUP BY on dimension ids
 *
 * Two rows have the same value in a dimension column if and only if their
 * fact rows have the same id. So for GROUP BY on a dimension column the
 * planner hook below adds this plan:
 *
 *   StarValues                     for each group: id -> value
 *     -> HashAggregate             groups on the id, a number
 *          -> StarScan             returns the id, with no lookup of the value
 *
 * and with parallel workers:
 *
 *   StarValues
 *     -> Finalize HashAggregate
 *          -> Gather
 *               -> Partial HashAggregate
 *                    -> Parallel StarScan
 *
 * The aggregate compares numbers and not values, and each value is read one
 * time for a group and not one time for a row.
 *
 * A GROUP BY column gets this if:
 *   - it is a dimension column, alone (no expression on it);
 *   - GROUP BY compares it as the unique index on the value of its dimension
 *     table does (same operator, same collation);
 *   - the query reads the column nowhere else above the scan: not in an
 *     aggregate, not in HAVING, not in another output expression.
 * WHERE conditions on the column are permitted: the scan evaluates them.
 *
 * "StarValues" is a custom scan that reads the rows of its child plan.
 * ------------------------------------------------------------------------
 */

static bool star_am_group_by_id = true; /* the setting star_am.group_by_id */

static create_upper_paths_hook_type star_am_prev_create_upper_paths = NULL;

static Plan *star_am_plan_values_path(PlannerInfo *root, RelOptInfo *rel,
									  CustomPath *best_path, List *tlist,
									  List *clauses, List *custom_plans);
static Node *star_am_create_values_state(CustomScan *cscan);
static void star_am_values_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *star_am_values_exec(CustomScanState *node);
static void star_am_values_end(CustomScanState *node);
static void star_am_values_rescan(CustomScanState *node);
static void star_am_values_explain(CustomScanState *node, List *ancestors,
								   ExplainState *es);

static const CustomPathMethods star_am_values_path_methods = {
	.CustomName = "StarValues",
	.PlanCustomPath = star_am_plan_values_path,
};

static const CustomScanMethods star_am_values_scan_methods = {
	.CustomName = "StarValues",
	.CreateCustomScanState = star_am_create_values_state,
};

static const CustomExecMethods star_am_values_exec_methods = {
	.CustomName = "StarValues",
	.BeginCustomScan = star_am_values_begin,
	.ExecCustomScan = star_am_values_exec,
	.EndCustomScan = star_am_values_end,
	.ReScanCustomScan = star_am_values_rescan,
	.ExplainCustomScan = star_am_values_explain,
};

typedef struct StarValuesState
{
	CustomScanState css;		/* must be first */
	Oid			table;			/* the star table */
	int			ncolumns;		/* number of columns of the input row */

	/*
	 * For each column of the input row: the dimension column (from 0) whose
	 * id the input row has there, or -1 for a column that stays as it is.
	 */
	int		   *columns;
	Relation	rel;			/* the star table; NULL until the first fetch */
	StarReader *reader;			/* reads the dimension tables */
} StarValuesState;


/* ----- planner ----- */

/*
 * Returns true if two collations give the same answer to "are these two
 * values equal". Each deterministic collation says "equal" for the same bytes
 * only.
 */
static bool
star_am_same_equality(Oid a, Oid b)
{
	if (a == b)
		return true;

	return OidIsValid(a) && OidIsValid(b) &&
		get_collation_isdeterministic(a) && get_collation_isdeterministic(b);
}

/*
 * Returns true if GROUP BY with the operator "eqop" and the collation
 * "collation" puts two values of the dimension table "dim_oid" in one group
 * exactly when they are the same row of that table: the table has a unique
 * index on the value with that operator and that collation.
 */
static bool
star_am_dimension_groups_by(Oid dim_oid, Oid eqop, Oid collation)
{
	/* The lock stays until the end of the transaction, as for the star table. */
	Relation	dim = table_open(dim_oid, AccessShareLock);
	List	   *oids = RelationGetIndexList(dim);
	bool		result = false;
	ListCell   *lc;

	/* The dimension table has the columns (id, value). */
	foreach(lc, oids)
	{
		Relation	index = index_open(lfirst_oid(lc), AccessShareLock);
		Form_pg_index form = index->rd_index;

		if (star_am_index_usable(index) &&
			form->indisunique && form->indimmediate &&
			form->indnkeyatts == 1 && form->indkey.values[0] == 2 &&
			star_am_same_equality(index->rd_indcollation[0], collation) &&
			get_op_opfamily_strategy(eqop, index->rd_opfamily[0]) == BTEqualStrategyNumber)
		{
			Oid			lefttype;
			Oid			righttype;
			int			strategy;

			get_op_opfamily_properties(eqop, index->rd_opfamily[0], false,
									   &strategy, &lefttype, &righttype);
			result = (lefttype == index->rd_opcintype[0] && righttype == lefttype);
		}

		index_close(index, NoLock);

		if (result)
			break;
	}

	list_free(oids);
	table_close(dim, NoLock);

	return result;
}

/*
 * Returns the column of the table "relid" if "expr" is that column alone,
 * else NULL. A change of the type name only (varchar to text) is permitted.
 */
static Var *
star_am_bare_column(Node *expr, Index relid)
{
	Var		   *var = (Var *) star_am_strip_relabel(expr);

	if (var != NULL && IsA(var, Var) && var->varno == relid &&
		var->varlevelsup == 0 && var->varattno > 0)
		return var;

	return NULL;
}

/*
 * Returns the GROUP BY columns (numbered from 1) of the star table that the
 * plan can group by id. "target" is the row that the aggregation returns.
 * See the conditions at the start of this section.
 */
static Bitmapset *
star_am_group_id_columns(PlannerInfo *root, Index relid, StarLayout *layout,
						 PathTarget *target, Node *having)
{
	Bitmapset  *columns = NULL;
	List	   *others = NIL;
	List	   *vars;
	ListCell   *lc;
	int			i = 0;

	foreach(lc, target->exprs)
	{
		Node	   *expr = (Node *) lfirst(lc);
		Index		ref = get_pathtarget_sortgroupref(target, i);
		SortGroupClause *clause = NULL;
		Var		   *var = star_am_bare_column(expr, relid);

		i++;

		if (ref != 0)
			clause = get_sortgroupref_clause_noerr(ref, root->processed_groupClause);

		if (clause != NULL && var != NULL &&
			OidIsValid(layout->dims[var->varattno - 1]) &&
			exprCollation(expr) == var->varcollid &&
			star_am_dimension_groups_by(layout->dims[var->varattno - 1], clause->eqop,
										var->varcollid))
			columns = bms_add_member(columns, var->varattno);
		else if (clause != NULL || var == NULL)
			others = lappend(others, expr);

		/*
		 * Else: the column alone, a second time in the output. It gets the
		 * value from the id too.
		 */
	}

	if (having != NULL)
		others = lappend(others, having);

	/* A column that the query reads in another place must keep its value. */
	vars = pull_var_clause((Node *) others,
						   PVC_RECURSE_AGGREGATES | PVC_RECURSE_WINDOWFUNCS |
						   PVC_RECURSE_PLACEHOLDERS);
	foreach(lc, vars)
	{
		Var		   *var = (Var *) lfirst(lc);

		if (var->varno == relid && var->varlevelsup == 0 && var->varattno > 0)
			columns = bms_del_member(columns, var->varattno);
	}

	return columns;
}

/* Returns a copy of "target" with the id in place of each column of "columns". */
static PathTarget *
star_am_id_target(PlannerInfo *root, PathTarget *target, Index relid, Bitmapset *columns)
{
	PathTarget *result = copy_pathtarget(target);
	ListCell   *lc;

	foreach(lc, result->exprs)
	{
		Var		   *var = star_am_bare_column((Node *) lfirst(lc), relid);

		if (var != NULL && bms_is_member(var->varattno, columns))
			lfirst(lc) = star_am_id_expr(var);
	}

	return set_pathtarget_cost_width(root, result);
}

/*
 * Makes a StarScan path that returns the ids of "columns", from the cheapest
 * StarScan path in "paths". Returns NULL if "paths" has no StarScan path.
 */
static Path *
star_am_id_scan_path(PlannerInfo *root, List *paths, Index relid, Bitmapset *columns)
{
	Path	   *best = NULL;
	CustomPath *best_scan = NULL;
	CustomPath *scan;
	List	   *id_columns = NIL;
	ListCell   *lc;
	int			column = -1;

	foreach(lc, paths)
	{
		Path	   *path = (Path *) lfirst(lc);
		Path	   *inner = path;

		/* The planner puts the list of the output columns above the scan. */
		if (IsA(inner, ProjectionPath))
			inner = ((ProjectionPath *) inner)->subpath;

		if (!IsA(inner, CustomPath) ||
			((CustomPath *) inner)->methods != &star_am_path_methods ||
			path->param_info != NULL)
			continue;

		if (best == NULL || path->total_cost < best->total_cost)
		{
			best = path;
			best_scan = (CustomPath *) inner;
		}
	}

	if (best == NULL)
		return NULL;

	while ((column = bms_next_member(columns, column)) >= 0)
		id_columns = lappend_int(id_columns, column);

	scan = makeNode(CustomPath);
	*scan = *best_scan;
	scan->path.pathtarget = star_am_id_target(root, best->pathtarget, relid, columns);
	scan->path.rows = best->rows;
	scan->path.startup_cost = best->startup_cost;

	/*
	 * The scan looks up no value for these columns. That makes this path
	 * cheaper than the scan that returns the values, so the planner selects
	 * the aggregation on ids.
	 */
	scan->path.total_cost = Max(best->startup_cost,
								best->total_cost -
								best->rows * cpu_operator_cost * list_length(id_columns));

	if (best_scan->custom_private == NIL)
		scan->custom_private = list_make3(makeInteger(0), makeInteger(0), id_columns);
	else
		scan->custom_private = list_make3(linitial(best_scan->custom_private),
										  lsecond(best_scan->custom_private),
										  id_columns);

	return &scan->path;
}

/*
 * Makes the StarValues path above "subpath". "target" is the row that the
 * aggregation of the query returns; "subpath" returns the same row with ids
 * in place of the values of "columns".
 */
static Path *
star_am_values_path(RelOptInfo *rel, Path *subpath, PathTarget *target, Oid table,
					Index relid, Bitmapset *columns)
{
	CustomPath *cpath = makeNode(CustomPath);
	List	   *map = NIL;
	ListCell   *lc;

	/* For each column of the row: the dimension column of its id, or 0. */
	foreach(lc, target->exprs)
	{
		Var		   *var = star_am_bare_column((Node *) lfirst(lc), relid);

		if (var != NULL && bms_is_member(var->varattno, columns))
			map = lappend_int(map, var->varattno);
		else
			map = lappend_int(map, 0);
	}

	cpath->path.pathtype = T_CustomScan;
	cpath->path.parent = rel;
	cpath->path.pathtarget = target;
	cpath->path.param_info = NULL;
	cpath->path.parallel_aware = false;
	cpath->path.parallel_safe = rel->consider_parallel && subpath->parallel_safe;
	cpath->path.parallel_workers = 0;
	cpath->path.rows = subpath->rows;
	cpath->path.pathkeys = NIL;

	/* One lookup for each id of each group. */
	cpath->path.startup_cost = subpath->startup_cost;
	cpath->path.total_cost = subpath->total_cost +
		subpath->rows * 0.5 * cpu_operator_cost * bms_num_members(columns);

	cpath->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cpath->custom_paths = list_make1(subpath);

	/*
	 * The third entry is for star_am_plan_values_path() only: the planner can
	 * give this path another list of output columns later.
	 */
	cpath->custom_private = list_make3(makeInteger((int) table), map,
									   list_copy(target->exprs));
	cpath->methods = &star_am_values_path_methods;

	return &cpath->path;
}

/* Adds the aggregation paths that group by dimension ids. */
static void
star_am_add_group_paths(PlannerInfo *root, RelOptInfo *input_rel, RelOptInfo *output_rel,
						GroupPathExtraData *extra)
{
	Query	   *parse = root->parse;
	Index		relid = input_rel->relid;
	RangeTblEntry *rte;
	Relation	relation;
	Bitmapset  *columns = NULL;
	Bitmapset  *attrs = NULL;
	PathTarget *target = output_rel->reltarget;
	PathTarget *id_target;
	RelOptInfo *partial_rel = NULL;
	List	   *clauses = NIL;
	List	   *group_exprs;
	Path	   *scan;
	Oid			ltop;
	Oid			eqop;
	bool		hashable;
	double		ngroups;
	ListCell   *lc;
	int			i;

	/* A hash aggregate with GROUP BY columns, on one table. */
	if (parse->groupClause == NIL || parse->groupingSets != NIL ||
		root->processed_groupClause == NIL ||
		(extra->flags & GROUPING_CAN_USE_HASH) == 0 ||
		input_rel->reloptkind != RELOPT_BASEREL)
		return;

	rte = planner_rt_fetch(relid, root);
	if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION)
		return;

	/* The planner holds a lock on the table. */
	relation = table_open(rte->relid, NoLock);
	if (relation->rd_tableam == &star_am_methods)
	{
		StarLayout *layout = star_am_layout(relation);

		columns = star_am_group_id_columns(root, relid, layout, target, extra->havingQual);
		pfree(layout);
	}
	table_close(relation, NoLock);

	if (bms_is_empty(columns))
		return;

	/*
	 * The row of a scan that returns ids has the columns of the table only:
	 * no system column and no "whole row".
	 */
	pull_varattnos((Node *) input_rel->reltarget->exprs, relid, &attrs);
	foreach(lc, input_rel->baserestrictinfo)
		pull_varattnos((Node *) lfirst_node(RestrictInfo, lc)->clause, relid, &attrs);
	for (i = FirstLowInvalidHeapAttributeNumber + 1; i <= 0; i++)
	{
		if (bms_is_member(i - FirstLowInvalidHeapAttributeNumber, attrs))
			return;
	}

	/* GROUP BY compares the ids as numbers. */
	get_sort_group_operators(INT8OID, true, true, false, &ltop, &eqop, NULL, &hashable);

	foreach(lc, root->processed_groupClause)
	{
		SortGroupClause *clause = lfirst_node(SortGroupClause, lc);

		for (i = 0; i < list_length(target->exprs); i++)
		{
			Var		   *var = star_am_bare_column((Node *) list_nth(target->exprs, i), relid);

			if (get_pathtarget_sortgroupref(target, i) == clause->tleSortGroupRef &&
				var != NULL && bms_is_member(var->varattno, columns))
			{
				clause = copyObject(clause);
				clause->eqop = eqop;
				clause->sortop = ltop;
				clause->hashable = hashable;
				break;
			}
		}

		clauses = lappend(clauses, clause);
	}

	id_target = star_am_id_target(root, target, relid, columns);
	group_exprs = get_sortgrouplist_exprs(root->processed_groupClause, extra->targetList);
	ngroups = estimate_num_groups(root, group_exprs, input_rel->cheapest_total_path->rows,
								  NULL, NULL);

	/* In one process. */
	scan = star_am_id_scan_path(root, input_rel->pathlist, relid, columns);
	if (scan != NULL)
	{
		AggClauseCosts costs;
		Path	   *agg;

		MemSet(&costs, 0, sizeof(AggClauseCosts));
		if (parse->hasAggs)
			get_agg_clause_costs(root, AGGSPLIT_SIMPLE, &costs);

		agg = (Path *) create_agg_path(root, output_rel, scan, id_target,
									   AGG_HASHED, AGGSPLIT_SIMPLE, clauses,
									   (List *) extra->havingQual, &costs, ngroups);

		add_path(output_rel, star_am_values_path(output_rel, agg, target, rte->relid,
												 relid, columns));
	}

	/* With parallel workers, if the planner has such an aggregation too. */
	if ((extra->flags & GROUPING_CAN_PARTIAL_AGG) == 0 || !extra->partial_costs_set)
		return;

	foreach(lc, root->upper_rels[UPPERREL_PARTIAL_GROUP_AGG])
	{
		RelOptInfo *rel = lfirst_node(RelOptInfo, lc);

		if (bms_equal(rel->relids, output_rel->relids))
			partial_rel = rel;
	}

	if (partial_rel == NULL || partial_rel->reltarget->exprs == NIL)
		return;

	scan = star_am_id_scan_path(root, input_rel->partial_pathlist, relid, columns);
	if (scan != NULL)
	{
		Path	   *agg;
		double		rows;

		agg = (Path *) create_agg_path(root, partial_rel, scan,
									   star_am_id_target(root, partial_rel->reltarget,
														 relid, columns),
									   AGG_HASHED, AGGSPLIT_INITIAL_SERIAL, clauses, NIL,
									   &extra->agg_partial_costs,
									   estimate_num_groups(root, group_exprs, scan->rows,
														   NULL, NULL));

		rows = agg->rows * agg->parallel_workers;
		agg = (Path *) create_gather_path(root, partial_rel, agg, agg->pathtarget,
										  NULL, &rows);

		agg = (Path *) create_agg_path(root, output_rel, agg, id_target,
									   AGG_HASHED, AGGSPLIT_FINAL_DESERIAL, clauses,
									   (List *) extra->havingQual,
									   &extra->agg_final_costs, ngroups);

		add_path(output_rel, star_am_values_path(output_rel, agg, target, rte->relid,
												 relid, columns));
	}
}

/* The planner calls it when it has the paths of a step above the scans. */
static void
star_am_create_upper_paths(PlannerInfo *root, UpperRelationKind stage,
						   RelOptInfo *input_rel, RelOptInfo *output_rel, void *extra)
{
	if (star_am_prev_create_upper_paths)
		star_am_prev_create_upper_paths(root, stage, input_rel, output_rel, extra);

	if (stage == UPPERREL_GROUP_AGG && star_am_custom_scan && star_am_group_by_id)
		star_am_add_group_paths(root, input_rel, output_rel, (GroupPathExtraData *) extra);
}

/* Makes the plan node of a StarValues path. */
static Plan *
star_am_plan_values_path(PlannerInfo *root, RelOptInfo *rel,
						 CustomPath *best_path, List *tlist,
						 List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);
	List	   *scan_tlist = NIL;
	ListCell   *lc;

	/*
	 * The row that the node builds: the row of the aggregation of the query,
	 * with the values. The child plan returns the same columns with ids.
	 */
	foreach(lc, (List *) lthird(best_path->custom_private))
		scan_tlist = lappend(scan_tlist,
							 makeTargetEntry((Expr *) copyObject(lfirst(lc)),
											 list_length(scan_tlist) + 1, NULL, false));

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.scanrelid = 0;
	cscan->flags = best_path->flags;
	cscan->custom_plans = custom_plans;
	cscan->custom_scan_tlist = scan_tlist;
	cscan->custom_private = list_make2(linitial(best_path->custom_private),
									   lsecond(best_path->custom_private));
	cscan->methods = &star_am_values_scan_methods;

	return &cscan->scan.plan;
}


/* ----- executor ----- */

static Node *
star_am_create_values_state(CustomScan *cscan)
{
	StarValuesState *state = (StarValuesState *) newNode(sizeof(StarValuesState),
														 T_CustomScanState);

	state->css.methods = &star_am_values_exec_methods;

	return (Node *) state;
}

static void
star_am_values_begin(CustomScanState *node, EState *estate, int eflags)
{
	StarValuesState *state = (StarValuesState *) node;
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	List	   *map = (List *) lsecond(cscan->custom_private);
	PlanState  *child;
	ListCell   *lc;
	int			i = 0;

	state->table = (Oid) intVal(linitial(cscan->custom_private));
	state->ncolumns = list_length(map);
	state->columns = palloc(state->ncolumns * sizeof(int));
	foreach(lc, map)
		state->columns[i++] = lfirst_int(lc) - 1;

	child = ExecInitNode((Plan *) linitial(cscan->custom_plans), estate, eflags);
	node->custom_ps = list_make1(child);

	if (ExecGetResultType(child)->natts != state->ncolumns)
		elog(ERROR, "star_am: the input of StarValues has %d columns, not %d",
			 ExecGetResultType(child)->natts, state->ncolumns);
}

/* Opens the dimension tables if they are not open. */
static void
star_am_values_open(StarValuesState *state)
{
	EState	   *estate = state->css.ss.ps.state;
	MemoryContext oldcxt;
	bool	   *used;
	int			i;

	if (state->reader != NULL)
		return;

	oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

	state->rel = table_open(state->table, AccessShareLock);

	used = palloc0(RelationGetDescr(state->rel)->natts * sizeof(bool));
	for (i = 0; i < state->ncolumns; i++)
	{
		if (state->columns[i] >= 0)
			used[state->columns[i]] = true;
	}

	state->reader = star_am_reader_open(state->rel, estate->es_snapshot, used);
	pfree(used);

	for (i = 0; i < state->ncolumns; i++)
	{
		if (state->columns[i] >= 0 && state->reader->dims[state->columns[i]].rel == NULL)
			elog(ERROR, "star_am: column %d of StarValues is not a dimension column", i + 1);
	}

	MemoryContextSwitchTo(oldcxt);
}

/*
 * Returns the next row of the child plan with the value in place of each id.
 * It does not use ExecScan(): the node has no table row of its own.
 */
static TupleTableSlot *
star_am_values_exec(CustomScanState *node)
{
	StarValuesState *state = (StarValuesState *) node;
	PlanState  *child = (PlanState *) linitial(node->custom_ps);
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	ProjectionInfo *projection = node->ss.ps.ps_ProjInfo;
	TupleTableSlot *input;
	int			i;

	CHECK_FOR_INTERRUPTS();

	input = ExecProcNode(child);
	if (TupIsNull(input))
		return NULL;

	star_am_values_open(state);

	/* The row before this one is not in use now, so the caches can go. */
	if (state->reader->cache_full)
		star_am_reader_reset_caches(state->reader);

	ExecClearTuple(slot);
	slot_getallattrs(input);

	for (i = 0; i < state->ncolumns; i++)
	{
		slot->tts_isnull[i] = input->tts_isnull[i];

		if (input->tts_isnull[i])
			slot->tts_values[i] = (Datum) 0;
		else if (state->columns[i] >= 0)
			slot->tts_values[i] = star_am_reader_dimension_entry(state->reader,
																 state->columns[i],
																 DatumGetInt64(input->tts_values[i]))->value;
		else
			slot->tts_values[i] = input->tts_values[i];
	}

	ExecStoreVirtualTuple(slot);

	if (projection == NULL)
		return slot;

	ResetExprContext(node->ss.ps.ps_ExprContext);
	node->ss.ps.ps_ExprContext->ecxt_scantuple = slot;

	return ExecProject(projection);
}

static void
star_am_values_rescan(CustomScanState *node)
{
	PlanState  *child = (PlanState *) linitial(node->custom_ps);

	/* Postgres does this for the usual child plans only. */
	if (node->ss.ps.chgParam != NULL)
		UpdateChangedParamSet(child, node->ss.ps.chgParam);

	ExecReScan(child);
}

static void
star_am_values_end(CustomScanState *node)
{
	StarValuesState *state = (StarValuesState *) node;

	ExecEndNode((PlanState *) linitial(node->custom_ps));

	if (state->reader != NULL)
	{
		star_am_reader_close(state->reader);
		table_close(state->rel, NoLock);
	}
}

/* EXPLAIN shows the columns that get their values here. */
static void
star_am_values_explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
	CustomScan *cscan = (CustomScan *) node->ss.ps.plan;
	List	   *columns = NIL;
	ListCell   *lc;

	foreach(lc, (List *) lsecond(cscan->custom_private))
	{
		if (lfirst_int(lc) > 0)
			columns = list_append_unique_int(columns, lfirst_int(lc));
	}

	ExplainPropertyText("Dimension Values",
						star_am_column_names((Oid) intVal(linitial(cscan->custom_private)),
											 columns), es);
}


/* ------------------------------------------------------------------------
 * Handler. Postgres calls it to get the callback table of the access method.
 * ------------------------------------------------------------------------
 */
Datum
star_am_handler(PG_FUNCTION_ARGS)
{
	/* Start from heap. The table itself is then an empty heap table. */
	star_am_methods = *GetHeapamTableAmRoutine();

	star_am_methods.slot_callbacks = star_am_slot_callbacks;
	star_am_methods.relation_needs_toast_table = star_am_relation_needs_toast_table;

	star_am_methods.scan_begin = star_am_scan_begin;
	star_am_methods.scan_getnextslot = star_am_scan_getnextslot;
	star_am_methods.scan_rescan = star_am_scan_rescan;
	star_am_methods.scan_end = star_am_scan_end;
	star_am_methods.parallelscan_initialize = star_am_parallelscan_initialize;

	star_am_methods.relation_estimate_size = star_am_relation_estimate_size;
	star_am_methods.scan_analyze_next_block = star_am_scan_analyze_next_block;

	star_am_methods.tuple_insert = star_am_tuple_insert;
	star_am_methods.multi_insert = star_am_multi_insert;

	star_am_methods.tuple_delete = star_am_tuple_delete;
	star_am_methods.tuple_fetch_row_version = star_am_tuple_fetch_row_version;

	star_am_methods.tuple_update = star_am_tuple_update;
	star_am_methods.tuple_lock = star_am_tuple_lock;

	PG_RETURN_POINTER(&star_am_methods);
}


/* Postgres calls it when it loads the library. */
void
_PG_init(void)
{
	DefineCustomEnumVariable("star_am.insert_mode",
							 "Selects how INSERT and COPY store rows in a star table.",
							 "cache: dimension ids from a cache of the session, the fact row written directly. "
							 "row: SQL statements for each row.",
							 &star_am_insert_mode,
							 STAR_INSERT_CACHE,
							 star_am_insert_mode_options,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("star_am.custom_scan",
							 "Plans the custom scan StarScan in place of a sequential scan of a star table.",
							 "StarScan reads only the columns that the query uses and filters on dimension values.",
							 &star_am_custom_scan,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("star_am.group_by_id",
							 "Plans GROUP BY on a dimension column of a star table as GROUP BY on the dimension id.",
							 "The aggregate compares numbers, and each value is read one time for a group.",
							 &star_am_group_by_id,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	CacheRegisterRelcacheCallback(star_am_relcache_callback, (Datum) 0);
	RegisterXactCallback(star_am_xact_callback, NULL);
	RegisterSubXactCallback(star_am_subxact_callback, NULL);

	star_am_prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = star_am_ProcessUtility;

	/* Parallel workers find the methods of a StarScan plan node by this name. */
	RegisterCustomScanMethods(&star_am_scan_methods);

	RegisterCustomScanMethods(&star_am_values_scan_methods);

	star_am_prev_set_rel_pathlist = set_rel_pathlist_hook;
	set_rel_pathlist_hook = star_am_set_rel_pathlist;

	star_am_prev_create_upper_paths = create_upper_paths_hook;
	create_upper_paths_hook = star_am_create_upper_paths;
}
