\echo Use "CREATE EXTENSION star_am" to load this file. \quit

CREATE FUNCTION star_am_handler(internal)
RETURNS table_am_handler
AS 'MODULE_PATHNAME'
LANGUAGE C;

CREATE ACCESS METHOD star_am TYPE TABLE HANDLER star_am_handler;

-- Makes a fact table or a dimension table an internal part of its star table:
-- DROP TABLE on the star table also drops the side table.
CREATE FUNCTION star_am_attach_side_table(side_table regclass, star_table regclass)
RETURNS void
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT;

-- Runs before TRUNCATE on a star table. It empties the side tables of that
-- star table: the tables that star_am_attach_side_table() attached to it.
-- SECURITY DEFINER: a user who can truncate the star table needs no privilege
-- on the side tables. The function is of use only as a trigger, and Postgres
-- runs the trigger only if the user can truncate the star table.
CREATE FUNCTION star_am_truncate_side_tables()
RETURNS trigger
LANGUAGE plpgsql
SECURITY DEFINER
SET search_path = pg_catalog, pg_temp
AS $$
DECLARE
    side_tables text;
BEGIN
    SELECT string_agg(d.objid::regclass::text, ', ')
    INTO side_tables
    FROM pg_depend AS d
    JOIN pg_class AS c ON c.oid = d.objid
    WHERE d.classid = 'pg_class'::regclass
      AND d.refclassid = 'pg_class'::regclass
      AND d.refobjid = TG_RELID
      AND d.deptype = 'i'
      AND c.relkind = 'r';

    IF side_tables IS NULL THEN
        RETURN NULL;
    END IF;

    -- One command for all side tables: the fact table references the
    -- dimension tables.
    EXECUTE 'TRUNCATE ' || side_tables;
    RETURN NULL;
END;
$$;

-- Runs after each CREATE TABLE. For a table that uses star_am it creates:
--   <table>_dim_<column>  one dimension table for each dimension column
--   <table>_fact          one fact table with the same number of columns in
--                         the same order: a key column <column>_id for each
--                         dimension, and all other columns unchanged
--   star_am_truncate      a trigger on the star table for TRUNCATE
--
-- Which columns are dimensions:
--   - If the setting star_am.dimensions is not empty, it is a comma-separated
--     list of column names. Those columns are the dimensions.
--       SET star_am.dimensions = 'product, customer';
--   - If the setting is empty, each column of type text is a dimension.
--
-- IMPORTANT: star_am.c finds the side tables by the same names. It finds a
-- dimension column by its name in the fact table: <column>_id.
CREATE FUNCTION star_am_create_side_tables()
RETURNS event_trigger
LANGUAGE plpgsql
AS $$
DECLARE
    tbl record;
    col record;
    setting text;
    dimension_names text[];
    unknown_names text;
    is_dimension boolean;
    dim_name text;
    fact_name text;
    fact_columns text[];
BEGIN
    setting := btrim(coalesce(current_setting('star_am.dimensions', true), ''));

    IF setting <> '' THEN
        SELECT array_agg(btrim(d.column_name))
        INTO dimension_names
        FROM unnest(string_to_array(setting, ',')) AS d(column_name);
    END IF;

    FOR tbl IN
        SELECT c.oid, n.nspname, c.relname
        FROM pg_event_trigger_ddl_commands() AS cmd
        JOIN pg_class AS c ON c.oid = cmd.objid
        JOIN pg_namespace AS n ON n.oid = c.relnamespace
        JOIN pg_am AS am ON am.oid = c.relam
        WHERE cmd.classid = 'pg_class'::regclass
          AND c.relkind = 'r'
          AND am.amname = 'star_am'
    LOOP
        IF dimension_names IS NOT NULL THEN
            SELECT string_agg(d.column_name, ', ')
            INTO unknown_names
            FROM unnest(dimension_names) AS d(column_name)
            WHERE NOT EXISTS (
                SELECT 1
                FROM pg_attribute AS a
                WHERE a.attrelid = tbl.oid
                  AND a.attnum > 0
                  AND NOT a.attisdropped
                  AND a.attname::text = d.column_name);

            IF unknown_names IS NOT NULL THEN
                RAISE EXCEPTION
                    'star_am.dimensions names columns that table "%" does not have: %',
                    tbl.relname, unknown_names;
            END IF;
        END IF;

        fact_columns := '{}';

        FOR col IN
            SELECT a.attname::text AS attname,
                   a.atttypid,
                   format_type(a.atttypid, a.atttypmod) AS type_name
            FROM pg_attribute AS a
            WHERE a.attrelid = tbl.oid
              AND a.attnum > 0
              AND NOT a.attisdropped
            ORDER BY a.attnum
        LOOP
            is_dimension := CASE
                WHEN dimension_names IS NULL THEN col.atttypid = 'text'::regtype
                ELSE col.attname = ANY (dimension_names)
            END;

            -- A measure: the fact table keeps the column unchanged.
            IF NOT is_dimension THEN
                fact_columns := fact_columns
                    || format('%I %s', col.attname, col.type_name);
                CONTINUE;
            END IF;

            -- A dimension: its values go to a dimension table.
            -- The fact table column <column>_id must fit in an identifier.
            IF octet_length(col.attname) > 60 THEN
                RAISE EXCEPTION
                    'star_am: the name of dimension column "%" is longer than 60 bytes',
                    col.attname;
            END IF;

            dim_name := tbl.relname || '_dim_' || col.attname;

            EXECUTE format(
                'CREATE TABLE %I.%I ('
                '    id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,'
                '    value %s NOT NULL UNIQUE'
                ') USING heap',
                tbl.nspname, dim_name, col.type_name);

            PERFORM @extschema@.star_am_attach_side_table(
                format('%I.%I', tbl.nspname, dim_name)::regclass, tbl.oid);

            fact_columns := fact_columns
                || format('%I bigint REFERENCES %I.%I (id)',
                          col.attname || '_id', tbl.nspname, dim_name);
        END LOOP;

        fact_name := tbl.relname || '_fact';

        EXECUTE format('CREATE TABLE %I.%I (%s) USING heap',
                       tbl.nspname,
                       fact_name,
                       array_to_string(fact_columns, ', '));

        PERFORM @extschema@.star_am_attach_side_table(
            format('%I.%I', tbl.nspname, fact_name)::regclass, tbl.oid);

        EXECUTE format(
            'CREATE TRIGGER star_am_truncate BEFORE TRUNCATE ON %I.%I'
            ' FOR EACH STATEMENT'
            ' EXECUTE FUNCTION @extschema@.star_am_truncate_side_tables()',
            tbl.nspname, tbl.relname);
    END LOOP;
END;
$$;

CREATE EVENT TRIGGER star_am_create_side_tables
ON ddl_command_end
WHEN TAG IN ('CREATE TABLE')
EXECUTE FUNCTION star_am_create_side_tables();
