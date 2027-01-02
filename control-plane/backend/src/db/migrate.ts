import 'dotenv/config';
import { isDeepStrictEqual } from 'node:util';
import { DrizzleQueryError } from 'drizzle-orm/errors';
import { readMigrationFiles } from 'drizzle-orm/migrator';
import { drizzle } from 'drizzle-orm/node-postgres';
import { migrate } from 'drizzle-orm/node-postgres/migrator';
import pg from 'pg';

const config = { migrationsFolder: './drizzle' };
const tables = ['route_rules', 'route_targets'];

async function describeTable(client: pg.Client, relation: string) {
  const { rows } = await client.query(
    `SELECT
      (SELECT jsonb_build_array(relispartition, relrowsecurity, relforcerowsecurity,
                               EXISTS (SELECT 1 FROM pg_inherits WHERE inhrelid = oid))
       FROM pg_class WHERE oid = $1::regclass) AS properties,
      (SELECT jsonb_agg(jsonb_build_array(attname, atttypid, atttypmod, attnotnull, attcollation,
                                        attidentity, attgenerated, pg_get_expr(adbin, adrelid)) ORDER BY attname)
       FROM pg_attribute LEFT JOIN pg_attrdef ON adrelid = attrelid AND adnum = attnum
       WHERE attrelid = $1::regclass AND attnum > 0 AND NOT attisdropped) AS columns,
      (SELECT jsonb_object_agg(conname, jsonb_build_array(pg_get_constraintdef(oid), convalidated))
       FROM pg_constraint WHERE conrelid = $1::regclass) AS constraints,
      (SELECT jsonb_object_agg(relname, jsonb_build_array(
                 substring(pg_get_indexdef(indexrelid) FROM ' USING .*'),
                 indisunique, indisprimary, indimmediate, indisvalid, indisready, indislive))
       FROM pg_index JOIN pg_class ON oid = indexrelid WHERE indrelid = $1::regclass) AS indexes`,
    [relation],
  );
  return rows[0];
}

async function baselineV2(client: pg.Client) {
  const migrations = readMigrationFiles(config);
  const [initial, , callCaps] = migrations;
  const {
    rows: [history],
  } = await client.query('SELECT to_regclass(\'drizzle.__drizzle_migrations\') AS relation');
  if (history.relation) {
    const { rowCount } = await client.query(
      'SELECT 1 FROM drizzle.__drizzle_migrations WHERE created_at >= $1 LIMIT 1',
      [initial.folderMillis],
    );
    if (rowCount) return;
  }

  const {
    rows: [layout],
  } = await client.query(`
    SELECT
      EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = to_regclass('public.route_rules') AND attname = 'uri' AND NOT attisdropped
      ) AS legacy,
      to_regclass('public.route_rules_legacy') AS archive,
      to_regclass('public.route_rules_v2') AS old_rules,
      to_regclass('public.route_targets_v2') AS old_targets,
      to_regclass('public.route_targets') AS targets
  `);
  if (layout.old_rules || layout.old_targets) {
    throw new Error('Found intermediate v2 route tables. Reconcile their data before running this migration.');
  }
  if (layout.archive) {
    throw new Error(
      'Found public.route_rules_legacy without migration history. Verify the previous upgrade before retrying.',
    );
  }
  if (layout.legacy) {
    if (layout.targets)
      throw new Error('Found legacy route_rules alongside route_targets. Resolve the partial schema first.');
    return;
  }

  const { rows: existing } = await client.query<{ relname: string; relkind: string; relpersistence: string }>(
    `SELECT relname, relkind, relpersistence FROM pg_class
     WHERE relnamespace = 'public'::regnamespace AND relname = ANY($1::text[])`,
    [tables],
  );
  if (existing.length === 0) throw new Error('No routing schema found. For a fresh database, run npm run db:push.');
  if (existing.length !== tables.length) {
    const missing = tables.find((table) => !existing.some((relation) => relation.relname === table));
    throw new Error(`Cannot baseline migration 0000: partial v2 schema (public.${missing} is missing).`);
  }
  for (const { relname, relkind, relpersistence } of existing) {
    if (relkind !== 'r' || relpersistence !== 'p') {
      throw new Error(`Cannot baseline migration 0000: public.${relname} must be a permanent table.`);
    }
  }

  // Hold off schema changes until verification and the history insert both commit.
  await client.query('LOCK TABLE public.route_rules, public.route_targets IN SHARE UPDATE EXCLUSIVE MODE');
  await client.query('SET LOCAL search_path TO pg_catalog, public, pg_temp');
  const actual = [];
  for (const table of tables) {
    actual.push(await describeTable(client, `public.${table}`));
  }

  const ruleColumns: unknown[][] = actual[0].columns;
  const hasCallCaps = ruleColumns.some(([name]) => name === 'max_calls');
  if (hasCallCaps) {
    await client.query('LOCK TABLE public.sip_users IN SHARE UPDATE EXCLUSIVE MODE');
  }

  // Use 0000 itself as the reference so the baseline check cannot drift from its DDL.
  await client.query('SET LOCAL search_path TO pg_catalog, pg_temp');
  await client.query('CREATE TEMP TABLE route_tables (table_id text PRIMARY KEY)');
  // The first statement archives the legacy layout. The rest defines the original v2 tables.
  for (const statement of initial.sql.slice(1)) {
    await client.query(statement.replace(/^\s*CREATE TABLE/, 'CREATE TEMP TABLE').replaceAll('"public".', 'pg_temp.'));
  }
  if (hasCallCaps) {
    // Build the cap definition from 0002 as well, including its type, default and nullability.
    await client.query('CREATE TEMP TABLE sip_users (id integer)');
    for (const statement of callCaps.sql) {
      await client.query(statement.replace(/ALTER TABLE "(route_rules|sip_users)"/, 'ALTER TABLE pg_temp."$1"'));
    }
    const expectedUser = await describeTable(client, 'pg_temp.sip_users');
    const actualUser = await describeTable(client, 'public.sip_users');
    const capColumn = (columns: unknown[][]) => columns.find(([name]) => name === 'max_calls');
    if (!isDeepStrictEqual(capColumn(actualUser.columns), capColumn(expectedUser.columns))) {
      throw new Error('Cannot baseline migration 0002: public.sip_users max_calls differs from the migration.');
    }
    await client.query('DROP TABLE pg_temp.sip_users');
  }
  for (const [index, table] of tables.entries()) {
    const expected = await describeTable(client, `pg_temp.${table}`);
    for (const part of ['properties', 'columns', 'constraints', 'indexes']) {
      if (!isDeepStrictEqual(actual[index][part], expected[part])) {
        throw new Error(`Cannot baseline migration 0000: public.${table} ${part} differ from the migration.`);
      }
    }
  }
  await client.query('DROP TABLE pg_temp.route_targets, pg_temp.route_rules, pg_temp.route_tables');

  await client.query('CREATE SCHEMA IF NOT EXISTS drizzle');
  await client.query(`CREATE TABLE IF NOT EXISTS drizzle.__drizzle_migrations (
    id serial PRIMARY KEY, hash text NOT NULL, created_at bigint
  )`);
  // A pushed current schema already includes 0002; replaying it would add duplicate columns.
  const baseline = hasCallCaps ? migrations.slice(0, 3) : [initial];
  for (const migration of baseline) {
    await client.query('INSERT INTO drizzle.__drizzle_migrations (hash, created_at) VALUES ($1, $2)', [
      migration.hash,
      migration.folderMillis,
    ]);
  }
}

async function runMigrations() {
  if (!process.env.DATABASE_URL) throw new Error('DATABASE_URL is required.');

  const client = new pg.Client({ connectionString: process.env.DATABASE_URL });
  await client.connect();
  try {
    await client.query('SET search_path TO public, pg_temp');
    // Serialize baseline checks and migrations across invocations of this runner.
    await client.query('SELECT pg_advisory_lock(hashtextextended(\'sbc.backend.migrations\', 0))');
    await client.query('BEGIN');
    try {
      await baselineV2(client);
      await client.query('COMMIT');
    } catch (error) {
      await client.query('ROLLBACK');
      throw error;
    }
    await migrate(drizzle(client), config);
    console.log('Database migrations applied.');
  } finally {
    await client.end();
  }
}

runMigrations().catch((error: unknown) => {
  const cause = error instanceof DrizzleQueryError && error.cause ? error.cause : error;
  console.error(cause instanceof Error ? cause.message : cause);
  process.exitCode = 1;
});
