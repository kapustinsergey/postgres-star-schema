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
 * star_am.insert_mode selects one of three ways to do that: see INSERT below.
 * SELECT reads the fact table as a stream and replaces each dimension key by
 * its value from the dimension table.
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

#include "access/genam.h"
#include "access/heapam.h"
#include "access/skey.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "parser/scansup.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "tcop/utility.h"
#include "utils/acl.h"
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
	STAR_INSERT_STAGING,		/* rows go to a temporary table, then set-based SQL */
} StarInsertMode;

static const struct config_enum_entry star_am_insert_mode_options[] = {
	{"row", STAR_INSERT_ROW, false},
	{"cache", STAR_INSERT_CACHE, false},
	{"staging", STAR_INSERT_STAGING, false},
	{NULL, 0, false}
};

static int	star_am_insert_mode = STAR_INSERT_CACHE;

/*
 * Number of statements that run now and that the hooks of this module see:
 * each ExecutorRun and each utility command adds one while it runs.
 */
static int	star_am_depth = 0;

/* A reader drops its cached dimension values when it holds more than this. */
#define STAR_AM_CACHE_LIMIT 100000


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
 *            plans. The fact row goes directly into the fact table.
 *
 *   staging  The rows go unchanged into a temporary table. At the end of the
 *            statement three kinds of SQL statements move them: one INSERT
 *            ... SELECT DISTINCT for each dimension table, then one INSERT
 *            ... SELECT with joins for the fact table.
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
 * Stores rows in the mode "cache".
 *
 * The fact rows go directly into the fact table, not through SQL. So
 * Postgres does not run the foreign key checks of the fact table: each id
 * comes from the dimension table itself. An index on the fact table needs
 * SQL, so a fact table with an index gets the mode "row".
 */
static void
star_am_cache_insert(Relation rel, TupleTableSlot **slots, int nslots,
					 CommandId cid, int options, BulkInsertState bistate)
{
	int			natts = RelationGetDescr(rel)->natts;
	StarLayout *layout = star_am_layout(rel);
	Relation	fact = table_open(layout->fact, RowExclusiveLock);
	TupleDesc	factdesc = RelationGetDescr(fact);
	int			i;

	/* COPY FREEZE is about the star table. The fact table is an older table. */
	options &= ~TABLE_INSERT_FROZEN;

	if (fact->rd_rel->relhasindex)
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
			slots[i]->tts_tid = fact_slots[i]->tts_tid;
			slots[i]->tts_tableOid = RelationGetRelid(rel);
			ExecDropSingleTupleTableSlot(fact_slots[i]);
		}

		pfree(fact_slots);
	}

	table_close(fact, NoLock);
	pfree(layout);
}


/* ----- mode "staging" ----- */

/*
 * The staging table of one star table in this session. It is a temporary
 * table with the columns of the star table and the name
 * star_am_stage_<OID of the star table>. It stays until the session ends.
 *
 * Rows are in it only while a statement runs. The statement moves them to
 * the side tables before it ends:
 *   - INSERT: star_am_ExecutorFinish().
 *   - COPY: star_am_finish_bulk_insert(), or star_am_ProcessUtility() when
 *     COPY inserts row by row.
 * star_am_xact_callback() refuses a commit with rows that did not move.
 */
typedef struct StarStage
{
	Oid			star_table;		/* hash key */
	Oid			stage_table;	/* InvalidOid: find the table by its name */
	bool		pending;		/* the staging table can have rows */
	int			depth;			/* star_am_depth of the statement that added rows */
} StarStage;

static HTAB *star_am_stages = NULL; /* star table OID -> StarStage */
static int	star_am_pending = 0;	/* number of entries with "pending" */
static bool star_am_flushing = false;

static char *
star_am_stage_name(Oid star_table)
{
	return psprintf("star_am_stage_%u", star_table);
}

/* Returns the staging table of a star table, or InvalidOid if there is none. */
static Oid
star_am_stage_table_oid(Oid star_table)
{
	Oid			nsp = LookupExplicitNamespace("pg_temp", true);
	char	   *name;
	Oid			relid;

	if (!OidIsValid(nsp))
		return InvalidOid;

	name = star_am_stage_name(star_table);
	relid = get_relname_relid(name, nsp);
	pfree(name);

	return relid;
}

/* Adds rows to the staging table of "rel". Creates the table if necessary. */
static void
star_am_stage_rows(Relation rel, TupleTableSlot **slots, int nslots, CommandId cid)
{
	Oid			star_table = RelationGetRelid(rel);
	StarStage  *stage;
	Relation	stage_rel = NULL;
	bool		found;
	int			i;

	if (star_am_stages == NULL)
	{
		HASHCTL		ctl;

		memset(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(Oid);
		ctl.entrysize = sizeof(StarStage);
		star_am_stages = hash_create("star_am staging tables", 16, &ctl,
									 HASH_ELEM | HASH_BLOBS);
	}

	stage = hash_search(star_am_stages, &star_table, HASH_ENTER, &found);
	if (!found)
	{
		stage->stage_table = InvalidOid;
		stage->pending = false;
		stage->depth = 0;
	}

	if (OidIsValid(stage->stage_table))
		stage_rel = try_table_open(stage->stage_table, RowExclusiveLock);

	if (stage_rel == NULL)
	{
		stage->stage_table = star_am_stage_table_oid(star_table);

		if (!OidIsValid(stage->stage_table))
		{
			char	   *sql;

			if (SPI_connect() != SPI_OK_CONNECT)
				elog(ERROR, "star_am: SPI_connect failed");

			sql = psprintf("CREATE TEMPORARY TABLE pg_temp.%s (LIKE %s) USING heap",
						   star_am_stage_name(star_table),
						   star_am_qualified_name(star_table));
			if (SPI_execute(sql, false, 0) < 0)
				elog(ERROR, "star_am: could not create the staging table");

			SPI_finish();

			stage = hash_search(star_am_stages, &star_table, HASH_FIND, NULL);
			stage->stage_table = star_am_stage_table_oid(star_table);
		}

		stage_rel = table_open(stage->stage_table, RowExclusiveLock);
	}

	if (!stage->pending)
	{
		stage->pending = true;
		stage->depth = star_am_depth;
		star_am_pending++;
	}
	else
		stage->depth = Max(stage->depth, star_am_depth);

	if (nslots == 1)
	{
		HeapTuple	tuple;

		slot_getallattrs(slots[0]);
		tuple = heap_form_tuple(RelationGetDescr(stage_rel),
								slots[0]->tts_values, slots[0]->tts_isnull);
		heap_insert(stage_rel, tuple, cid, 0, NULL);
		heap_freetuple(tuple);
	}
	else
		heap_multi_insert(stage_rel, slots, nslots, cid, 0, NULL);

	/* The row has no fact row yet, so it has no row pointer. */
	for (i = 0; i < nslots; i++)
	{
		ItemPointerSetInvalid(&slots[i]->tts_tid);
		slots[i]->tts_tableOid = star_table;
	}

	table_close(stage_rel, NoLock);
}

/* Moves the rows of one staging table to the side tables of its star table. */
static void
star_am_flush_stage(Oid star_table)
{
	StarStage  *stage;
	Oid			stage_table;
	Relation	rel;
	TupleDesc	tupdesc;
	StarLayout *layout;
	char	   *stage_name;
	StringInfoData sql;
	StringInfoData joins;
	bool		pushed_snapshot = false;
	int			i;

	if (star_am_stages == NULL)
		return;

	stage = hash_search(star_am_stages, &star_table, HASH_FIND, NULL);
	if (stage == NULL || !stage->pending)
		return;

	stage->pending = false;
	star_am_pending--;

	/* After a rollback to a savepoint the staging table can be gone. */
	stage_table = star_am_stage_table_oid(star_table);
	if (!OidIsValid(stage_table))
		return;

	rel = try_table_open(star_table, AccessShareLock);
	if (rel == NULL)
		return;

	if (!ActiveSnapshotSet())
	{
		PushActiveSnapshot(GetTransactionSnapshot());
		pushed_snapshot = true;
	}

	/* All memory allocated from here is released by SPI_finish(). */
	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "star_am: SPI_connect failed");

	tupdesc = RelationGetDescr(rel);
	layout = star_am_layout(rel);
	stage_name = psprintf("pg_temp.%s", star_am_stage_name(star_table));

	initStringInfo(&sql);
	initStringInfo(&joins);

	/*
	 * New dimension values. If another session adds the same value at the
	 * same time, DO NOTHING waits for that session. In a transaction with a
	 * fixed snapshot Postgres then reports a serialization failure, because
	 * the join below cannot see the row of the other session.
	 */
	for (i = 0; i < tupdesc->natts; i++)
	{
		const char *column = quote_identifier(NameStr(TupleDescAttr(tupdesc, i)->attname));

		if (!OidIsValid(layout->dims[i]))
			continue;

		resetStringInfo(&sql);
		appendStringInfo(&sql,
						 "INSERT INTO %s (value) "
						 "SELECT DISTINCT s.%s FROM %s AS s WHERE s.%s IS NOT NULL "
						 "ON CONFLICT (value) DO NOTHING",
						 star_am_qualified_name(layout->dims[i]),
						 column, stage_name, column);
		if (SPI_execute(sql.data, false, 0) < 0)
			elog(ERROR, "star_am: could not insert into a dimension table");
	}

	/* Fact rows. LEFT JOIN: a NULL dimension value stays NULL in the fact table. */
	resetStringInfo(&sql);
	appendStringInfo(&sql, "INSERT INTO %s SELECT ", star_am_qualified_name(layout->fact));

	for (i = 0; i < tupdesc->natts; i++)
	{
		const char *column = quote_identifier(NameStr(TupleDescAttr(tupdesc, i)->attname));

		if (i > 0)
			appendStringInfoString(&sql, ", ");

		if (OidIsValid(layout->dims[i]))
		{
			appendStringInfo(&sql, "d%d.id", i);
			appendStringInfo(&joins, " LEFT JOIN %s AS d%d ON d%d.value = s.%s",
							 star_am_qualified_name(layout->dims[i]), i, i, column);
		}
		else
			appendStringInfo(&sql, "s.%s", column);
	}

	appendStringInfo(&sql, " FROM %s AS s%s", stage_name, joins.data);
	if (SPI_execute(sql.data, false, 0) < 0)
		elog(ERROR, "star_am: could not insert into the fact table");

	resetStringInfo(&sql);
	appendStringInfo(&sql, "TRUNCATE %s", stage_name);
	if (SPI_execute(sql.data, false, 0) < 0)
		elog(ERROR, "star_am: could not empty the staging table");

	SPI_finish();

	if (pushed_snapshot)
		PopActiveSnapshot();

	table_close(rel, AccessShareLock);
}

/*
 * Moves the rows of each staging table that got rows from a statement deeper
 * than star_am_depth. The caller is the end of such a statement.
 */
static void
star_am_flush_stages(void)
{
	HASH_SEQ_STATUS seq;
	StarStage  *stage;
	List	   *star_tables = NIL;
	ListCell   *lc;

	/* The SQL statements of a flush end here too. */
	if (star_am_flushing || star_am_stages == NULL)
		return;

	hash_seq_init(&seq, star_am_stages);
	while ((stage = hash_seq_search(&seq)) != NULL)
	{
		if (stage->pending && stage->depth > star_am_depth)
			star_tables = lappend_oid(star_tables, stage->star_table);
	}

	star_am_flushing = true;
	PG_TRY();
	{
		foreach(lc, star_tables)
			star_am_flush_stage(lfirst_oid(lc));
	}
	PG_FINALLY();
	{
		star_am_flushing = false;
	}
	PG_END_TRY();

	list_free(star_tables);
}

/* COPY calls it for the table when all rows are in. */
static void
star_am_finish_bulk_insert(Relation rel, int options)
{
	if (star_am_pending == 0 || star_am_flushing)
		return;

	star_am_flushing = true;
	PG_TRY();
	{
		star_am_flush_stage(RelationGetRelid(rel));
	}
	PG_FINALLY();
	{
		star_am_flushing = false;
	}
	PG_END_TRY();
}


/* ----- the callbacks of the access method ----- */

static void
star_am_insert(Relation rel, TupleTableSlot **slots, int nslots,
			   CommandId cid, int options, BulkInsertState bistate,
			   bool bulk)
{
	int			i;

	switch (star_am_insert_mode)
	{
		case STAR_INSERT_STAGING:

			/*
			 * Staging needs a later call that moves the rows. A bulk insert
			 * ends with star_am_finish_bulk_insert(). All other inserts need
			 * the hooks of a statement: star_am_depth > 0. An insert without
			 * them gets the mode "cache".
			 */
			if (bulk || star_am_depth > 0)
			{
				star_am_stage_rows(rel, slots, nslots, cid);
				break;
			}
			/* FALLTHROUGH */

		case STAR_INSERT_CACHE:
			star_am_cache_insert(rel, slots, nslots, cid, options, bistate);
			break;

		default:
			for (i = 0; i < nslots; i++)
				star_am_row_insert(rel, slots[i]);
			break;
	}
}

static void
star_am_tuple_insert(Relation rel, TupleTableSlot *slot, CommandId cid,
					 int options, struct BulkInsertStateData *bistate)
{
	star_am_insert(rel, &slot, 1, cid, options, bistate, false);
}

/* COPY FROM sends rows in batches. */
static void
star_am_multi_insert(Relation rel, TupleTableSlot **slots, int nslots,
					 CommandId cid, int options, struct BulkInsertStateData *bistate)
{
	star_am_insert(rel, slots, nslots, cid, options, bistate, true);
}


/* ----- callbacks and hooks that keep the caches and the staging tables right ----- */

/* Postgres calls it when the definition or the storage of a table changed. */
static void
star_am_relcache_callback(Datum arg, Oid relid)
{
	HASH_SEQ_STATUS seq;

	if (star_am_id_caches != NULL)
	{
		StarIdCache *cache;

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

	if (star_am_stages != NULL)
	{
		StarStage  *stage;

		hash_seq_init(&seq, star_am_stages);
		while ((stage = hash_seq_search(&seq)) != NULL)
		{
			if (!OidIsValid(relid) || stage->stage_table == relid)
				stage->stage_table = InvalidOid;
		}
	}
}

/*
 * A rollback removes the dimension rows, the locks and the staging tables
 * that the rolled back part of the transaction made.
 */
static void
star_am_forget_after_rollback(bool whole_transaction)
{
	HASH_SEQ_STATUS seq;

	if (star_am_id_caches != NULL)
	{
		StarIdCache *cache;

		hash_seq_init(&seq, star_am_id_caches);
		while ((cache = hash_seq_search(&seq)) != NULL)
		{
			cache->valid = false;
			cache->lxid = InvalidLocalTransactionId;
			if (whole_transaction)
				cache->busy = 0;
		}
	}

	if (star_am_stages != NULL)
	{
		StarStage  *stage;

		hash_seq_init(&seq, star_am_stages);
		while ((stage = hash_seq_search(&seq)) != NULL)
		{
			stage->stage_table = InvalidOid;
			if (whole_transaction)
				stage->pending = false;
		}
	}

	if (whole_transaction)
	{
		star_am_pending = 0;
		star_am_flushing = false;
		star_am_depth = 0;
	}
}

static void
star_am_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
		case XACT_EVENT_PRE_PREPARE:
			if (star_am_pending > 0)
				ereport(ERROR,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("star_am: a staging table has rows that did not move to the star table")));
			break;

		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			star_am_forget_after_rollback(true);
			break;

		default:
			break;
	}
}

static void
star_am_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
						 SubTransactionId parentSubid, void *arg)
{
	if (event == SUBXACT_EVENT_ABORT_SUB)
		star_am_forget_after_rollback(false);
}

static ExecutorRun_hook_type star_am_prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type star_am_prev_ExecutorFinish = NULL;
static ProcessUtility_hook_type star_am_prev_ProcessUtility = NULL;

static void
star_am_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction,
					uint64 count, bool execute_once)
{
	star_am_depth++;
	PG_TRY();
	{
		if (star_am_prev_ExecutorRun)
			star_am_prev_ExecutorRun(queryDesc, direction, count, execute_once);
		else
			standard_ExecutorRun(queryDesc, direction, count, execute_once);
	}
	PG_FINALLY();
	{
		star_am_depth--;
	}
	PG_END_TRY();
}

/* The end of a statement that ran in the executor: INSERT, for example. */
static void
star_am_ExecutorFinish(QueryDesc *queryDesc)
{
	if (star_am_pending > 0)
		star_am_flush_stages();

	if (star_am_prev_ExecutorFinish)
		star_am_prev_ExecutorFinish(queryDesc);
	else
		standard_ExecutorFinish(queryDesc);
}

/* A utility command: COPY, for example. */
static void
star_am_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
					   bool readOnlyTree, ProcessUtilityContext context,
					   ParamListInfo params, QueryEnvironment *queryEnv,
					   DestReceiver *dest, QueryCompletion *qc)
{
	/* The command can release "pstmt", so read it now. */
	bool		is_truncate = IsA(pstmt->utilityStmt, TruncateStmt);

	star_am_depth++;
	PG_TRY();
	{
		if (star_am_prev_ProcessUtility)
			star_am_prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
										params, queryEnv, dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
									params, queryEnv, dest, qc);
	}
	PG_FINALLY();
	{
		star_am_depth--;
	}
	PG_END_TRY();

	/*
	 * TRUNCATE on a table that the same transaction created empties the table
	 * in place and sends no relation cache message. So each TRUNCATE in this
	 * session empties all dimension id caches.
	 */
	if (is_truncate)
		star_am_relcache_callback((Datum) 0, InvalidOid);

	if (star_am_pending > 0 && IsTransactionState())
		star_am_flush_stages();
}

void
_PG_init(void)
{
	DefineCustomEnumVariable("star_am.insert_mode",
							 "Selects how INSERT and COPY store rows in a star table.",
							 "row: SQL statements for each row. "
							 "cache: dimension ids from a cache of the session, the fact row written directly. "
							 "staging: rows go to a temporary table, then set-based SQL moves them.",
							 &star_am_insert_mode,
							 STAR_INSERT_CACHE,
							 star_am_insert_mode_options,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	CacheRegisterRelcacheCallback(star_am_relcache_callback, (Datum) 0);
	RegisterXactCallback(star_am_xact_callback, NULL);
	RegisterSubXactCallback(star_am_subxact_callback, NULL);

	star_am_prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = star_am_ExecutorRun;
	star_am_prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = star_am_ExecutorFinish;
	star_am_prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = star_am_ProcessUtility;
}


/* ------------------------------------------------------------------------
 * Reader: builds star table rows from fact table rows.
 *
 * The reader reads the side tables directly, not through SQL. It finds a
 * dimension value through the primary key index of the dimension table and
 * keeps the values that it found in a cache.
 * ------------------------------------------------------------------------
 */

typedef struct StarCacheEntry
{
	int64		id;				/* hash key: id in the dimension table */
	Datum		value;
} StarCacheEntry;

typedef struct StarDimension
{
	Relation	rel;			/* dimension table; NULL for a measure column */
	Relation	index;			/* its primary key index, on the column id */
	IndexScanDesc scan;
	TupleTableSlot *slot;
	HTAB	   *cache;			/* id -> value */
} StarDimension;

typedef struct StarReader
{
	Relation	fact;
	TupleTableSlot *fact_slot;	/* the current fact row */
	int			natts;
	StarDimension *dims;		/* one entry for each column */
	MemoryContext cache_cxt;	/* owns the caches and the cached values */
	long		cached;			/* number of cached values */
} StarReader;

/* Makes empty caches. Releases the old caches and their values. */
static void
star_am_reader_reset_caches(StarReader *reader)
{
	HASHCTL		ctl;
	int			i;

	MemoryContextReset(reader->cache_cxt);
	reader->cached = 0;

	memset(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(int64);
	ctl.entrysize = sizeof(StarCacheEntry);
	ctl.hcxt = reader->cache_cxt;

	for (i = 0; i < reader->natts; i++)
	{
		if (reader->dims[i].rel == NULL)
			continue;

		reader->dims[i].cache = hash_create("star_am dimension cache", 256, &ctl,
											HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
}

/*
 * Opens the side tables of "rel". The reader is allocated in the current
 * memory context. "snapshot" must stay valid until star_am_reader_close().
 */
static StarReader *
star_am_reader_open(Relation rel, Snapshot snapshot)
{
	StarLayout *layout = star_am_layout(rel);
	StarReader *reader = palloc0(sizeof(StarReader));
	int			i;

	reader->natts = RelationGetDescr(rel)->natts;
	reader->fact = table_open(layout->fact, AccessShareLock);
	reader->fact_slot = table_slot_create(reader->fact, NULL);
	reader->dims = palloc0(reader->natts * sizeof(StarDimension));
	reader->cache_cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "star_am dimension caches",
											  ALLOCSET_DEFAULT_SIZES);

	for (i = 0; i < reader->natts; i++)
	{
		StarDimension *dim = &reader->dims[i];
		Oid			index;

		if (!OidIsValid(layout->dims[i]))
			continue;

		dim->rel = table_open(layout->dims[i], AccessShareLock);

		index = RelationGetPrimaryKeyIndex(dim->rel);
		if (!OidIsValid(index))
			elog(ERROR, "star_am: dimension table \"%s\" has no primary key",
				 RelationGetRelationName(dim->rel));

		dim->index = index_open(index, AccessShareLock);
		dim->scan = index_beginscan(dim->rel, dim->index, snapshot, 1, 0);
		dim->slot = table_slot_create(dim->rel, NULL);
	}

	star_am_reader_reset_caches(reader);

	return reader;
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
	pfree(reader->dims);
	pfree(reader);
}

/* Returns the value that the dimension table has for "id". */
static Datum
star_am_reader_dimension_value(StarReader *reader, StarDimension *dim, int64 id)
{
	Form_pg_attribute att = TupleDescAttr(RelationGetDescr(dim->rel), 1);
	StarCacheEntry *entry;
	ScanKeyData key;
	MemoryContext oldcxt;
	Datum		value;
	bool		isnull;

	entry = hash_search(dim->cache, &id, HASH_FIND, NULL);
	if (entry != NULL)
		return entry->value;

	/* Not in the cache: read the row with this id through the index. */
	ScanKeyInit(&key, 1, BTEqualStrategyNumber, F_INT8EQ, Int64GetDatum(id));
	index_rescan(dim->scan, &key, 1, NULL, 0);

	if (!index_getnext_slot(dim->scan, ForwardScanDirection, dim->slot))
		elog(ERROR, "star_am: id " INT64_FORMAT " is not in dimension table \"%s\"",
			 id, RelationGetRelationName(dim->rel));

	/* The dimension table has the columns (id, value). */
	value = slot_getattr(dim->slot, 2, &isnull);
	if (isnull)
		elog(ERROR, "star_am: dimension table \"%s\" has a NULL value",
			 RelationGetRelationName(dim->rel));

	/* Copy the value into the cache memory. A large value is read in full. */
	oldcxt = MemoryContextSwitchTo(reader->cache_cxt);
	if (att->attlen == -1)
		value = PointerGetDatum(PG_DETOAST_DATUM_COPY(value));
	else
		value = datumCopy(value, att->attbyval, att->attlen);
	MemoryContextSwitchTo(oldcxt);

	ExecClearTuple(dim->slot);

	entry = hash_search(dim->cache, &id, HASH_ENTER, NULL);
	entry->value = value;
	reader->cached++;

	return value;
}

/*
 * Builds the star table row for the fact row in reader->fact_slot and stores
 * it in "slot". The values in "slot" stay valid until the next call for this
 * reader or until star_am_reader_close().
 */
static void
star_am_reader_store(StarReader *reader, TupleTableSlot *slot)
{
	TupleTableSlot *fact_slot = reader->fact_slot;
	int			i;

	ExecClearTuple(slot);

	/* The row before this one is not in use now, so the cache can go. */
	if (reader->cached > STAR_AM_CACHE_LIMIT)
		star_am_reader_reset_caches(reader);

	slot_getallattrs(fact_slot);

	for (i = 0; i < reader->natts; i++)
	{
		StarDimension *dim = &reader->dims[i];

		slot->tts_isnull[i] = fact_slot->tts_isnull[i];
		slot->tts_values[i] = fact_slot->tts_values[i];

		/* A dimension column: the fact row has the id, the star row the value. */
		if (dim->rel != NULL && !fact_slot->tts_isnull[i])
			slot->tts_values[i] = star_am_reader_dimension_value(reader, dim,
																 DatumGetInt64(fact_slot->tts_values[i]));
	}

	ExecStoreVirtualTuple(slot);

	/* The row pointer of a star table row is the row pointer of its fact row. */
	slot->tts_tid = fact_slot->tts_tid;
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

		scan->reader = star_am_reader_open(sscan->rs_rd, sscan->rs_snapshot);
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
	reader = star_am_reader_open(rel, IsMVCCSnapshot(snapshot) ? snapshot : GetActiveSnapshot());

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
	star_am_methods.finish_bulk_insert = star_am_finish_bulk_insert;

	star_am_methods.tuple_delete = star_am_tuple_delete;
	star_am_methods.tuple_fetch_row_version = star_am_tuple_fetch_row_version;

	star_am_methods.tuple_update = star_am_tuple_update;
	star_am_methods.tuple_lock = star_am_tuple_lock;

	PG_RETURN_POINTER(&star_am_methods);
}
