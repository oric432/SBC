const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const { randomUUID } = require('node:crypto');
const { test } = require('node:test');
const { Client } = require('pg');

test('legacy routing migration rolls back, backfills, and safely reruns', async (t) => {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const connectionString = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: connectionString.href });
  const database = `sbc_migration_test_${randomUUID().replaceAll('-', '')}`;
  let created = false;
  let client;
  t.after(async () => {
    try {
      await client?.end();
    } finally {
      try {
        if (created) await admin.query(`DROP DATABASE "${database}"`);
      } finally {
        await admin.end();
      }
    }
  });
  await admin.connect();
  await admin.query(`CREATE DATABASE "${database}" TEMPLATE template0`);
  created = true;
  connectionString.pathname = `/${database}`;
  // node-postgres also accepts a database name in the query string.
  connectionString.searchParams.delete('dbname');
  connectionString.searchParams.delete('database');
  client = new Client({ connectionString: connectionString.href });
  await client.connect();
  const migrate = () =>
    execFileSync(process.execPath, ['dist/db/migrate.js'], {
      env: { ...process.env, DATABASE_URL: connectionString.href },
      stdio: 'pipe',
    });

  await client.query(`
      CREATE TABLE route_tables (table_id text PRIMARY KEY, version integer NOT NULL DEFAULT 1);
      CREATE TABLE sip_users (
        id serial PRIMARY KEY,
        username text NOT NULL,
        realm text NOT NULL,
        ha1 text NOT NULL,
        enabled boolean NOT NULL DEFAULT true,
        UNIQUE (username, realm)
      );
      INSERT INTO sip_users (username, realm, ha1, enabled)
        VALUES ('alice', 'example.test', 'existing-ha1', false);
      CREATE TABLE route_rules (
        id serial PRIMARY KEY,
        table_id text NOT NULL REFERENCES route_tables (table_id) ON DELETE CASCADE,
        priority integer NOT NULL,
        uri text NOT NULL,
        sip_address text NOT NULL,
        port integer NOT NULL,
        codec text,
        UNIQUE (table_id, priority)
      );
      INSERT INTO route_tables VALUES ('default', 7), ('empty', 4), ('other', 12);
      INSERT INTO route_rules (table_id, priority, uri, sip_address, port, codec) VALUES
        ('default', 1, '*', 'fallback.example.test', 5060, NULL),
        ('default', 10, 'SIPS:Alice@[2001:db8::1]:5061;transport=tcp', 'trunk.example.test', 5080, 'PCMA'),
        ('other', 10, 'sip:Alice@other.example.test', 'other.example.test', 5070, 'PCMU'),
        ('default', 20, 'sip:_9XX@example.test', 'bad.example.test', 5060, NULL),
        ('default', 30, 'sip:Alice@example.test', 'alias.example.test', 5060, NULL),
        ('default', 40, 'sip:%5F9XX@example.test', 'escaped.example.test', 5060, NULL);
    `);
  const readLegacyRules = () => client.query('SELECT * FROM public.route_rules ORDER BY id');
  const readVersions = async () =>
    (await client.query('SELECT version FROM public.route_tables ORDER BY table_id')).rows.map(({ version }) => version);
  const legacyRows = (await readLegacyRules()).rows;

  assert.throws(migrate, (error) => {
    const message = error.stderr.toString();
    assert.match(message, /no extractable SIP user: \{6\}/);
    assert.match(message, /SIP user starts with _: \{4\}/);
    assert.match(message, /distinct same-table URIs share a SIP user: \{2,5\}/);
    return true;
  });
  const {
    rows: [state],
  } = await client.query(`
      SELECT to_regclass('public.route_rules_legacy') AS archive,
             to_regclass('public.route_targets') AS targets
    `);
  assert.deepEqual(state, { archive: null, targets: null });
  assert.deepEqual((await readLegacyRules()).rows, legacyRows);
  assert.deepEqual(await readVersions(), [7, 4, 12]);
  const readMigrationHistory = () =>
    client.query('SELECT hash, created_at FROM drizzle.__drizzle_migrations ORDER BY id');
  assert.deepEqual((await readMigrationHistory()).rows, []);

  await client.query("UPDATE route_rules SET uri = 'sips:*@example.test' WHERE id = 4");
  await client.query('UPDATE route_rules SET uri = (SELECT uri FROM route_rules WHERE id = 2) WHERE id = 5');
  await client.query("UPDATE route_rules SET uri = 'sip:Escaped@example.test' WHERE id = 6");
  migrate();
  const migrationHistory = (await readMigrationHistory()).rows;
  assert.equal(migrationHistory.length, 3);
  assert.deepEqual(await readVersions(), [8, 4, 13]);
  migrate();
  assert.deepEqual((await readMigrationHistory()).rows, migrationHistory);
  assert.deepEqual(await readVersions(), [8, 4, 13]);

  const { rows } = await client.query(`
      SELECT id, table_id, priority, dest_pattern, action, source_cidr,
             target_index, kind, address, port, codec
      FROM route_rules JOIN route_targets ON rule_id = id
      ORDER BY id
    `);
  assert.deepEqual(
    rows,
    [
      ['legacy-1', 'default', 1, '_.', 'fallback.example.test', 5060, null],
      ['legacy-2', 'default', 10, 'Alice', 'trunk.example.test', 5080, 'PCMA'],
      ['legacy-3', 'other', 10, 'Alice', 'other.example.test', 5070, 'PCMU'],
      ['legacy-4', 'default', 20, '*', 'bad.example.test', 5060, null],
      ['legacy-5', 'default', 30, 'Alice', 'alias.example.test', 5060, null],
      ['legacy-6', 'default', 40, 'Escaped', 'escaped.example.test', 5060, null],
    ].map(([id, table_id, priority, dest_pattern, address, port, codec]) => ({
      id,
      table_id,
      priority,
      dest_pattern,
      address,
      port,
      codec,
      action: 'route',
      source_cidr: [],
      target_index: 0,
      kind: 'sip',
    })),
  );
  assert.equal((await client.query('SELECT count(*)::int AS count FROM route_rules_legacy')).rows[0].count, 6);

  assert.deepEqual((await client.query('SELECT * FROM sip_users')).rows, [
    { id: 1, username: 'alice', realm: 'example.test', ha1: 'existing-ha1', enabled: false, max_calls: 0 },
  ]);
  assert.ok((await client.query('SELECT max_calls FROM route_rules')).rows.every((row) => row.max_calls === 0));
  for (const table of ['route_rules', 'sip_users']) {
    for (const cap of [0, 1, 2147483647]) {
      await client.query(`UPDATE ${table} SET max_calls = $1`, [cap]);
      assert.ok((await client.query(`SELECT max_calls FROM ${table}`)).rows.every((row) => row.max_calls === cap));
    }
    await assert.rejects(client.query(`UPDATE ${table} SET max_calls = $1`, [null]), { code: '23502' });
  }
  migrate();
  assert.deepEqual((await readMigrationHistory()).rows, migrationHistory);

  await t.test('fresh db:push schema enters migration tracking without changing data', async () => {
    await client.query('DROP SCHEMA public CASCADE; CREATE SCHEMA public; DROP SCHEMA drizzle CASCADE');
    execFileSync(process.execPath, ['node_modules/drizzle-kit/bin.cjs', 'push', '--force'], {
      env: { ...process.env, DATABASE_URL: connectionString.href },
      stdio: 'pipe',
    });
    await client.query(`
      INSERT INTO route_tables VALUES ('default', 9);
      INSERT INTO route_rules (id, table_id, priority, action, dest_pattern, source_cidr, max_calls)
        VALUES ('pushed', 'default', 1, 'reject', '*', '{}', 7);
      INSERT INTO sip_users (username, realm, ha1, max_calls)
        VALUES ('bob', 'example.test', 'existing-ha1', 3);
    `);
    const readData = async () => ({
      rules: (await client.query('SELECT * FROM route_rules')).rows,
      users: (await client.query('SELECT * FROM sip_users')).rows,
      versions: await readVersions(),
    });
    const before = await readData();

    // Extra columns and malformed cap definitions must still fail without recording history.
    await client.query('ALTER TABLE route_rules ALTER COLUMN max_calls DROP NOT NULL');
    assert.throws(migrate, (error) => /columns differ/.test(error.stderr.toString()));
    await client.query('ALTER TABLE route_rules ALTER COLUMN max_calls SET NOT NULL');
    await client.query('ALTER TABLE sip_users ALTER COLUMN max_calls SET DEFAULT 1');
    assert.throws(migrate, (error) => /sip_users max_calls differs/.test(error.stderr.toString()));
    await client.query('ALTER TABLE sip_users ALTER COLUMN max_calls SET DEFAULT 0');
    await client.query('ALTER TABLE route_rules ADD COLUMN unexpected text');
    assert.throws(migrate, (error) => /columns differ/.test(error.stderr.toString()));
    await client.query('ALTER TABLE route_rules DROP COLUMN unexpected');
    assert.equal((await client.query("SELECT to_regclass('drizzle.__drizzle_migrations') AS history")).rows[0].history, null);

    migrate();
    const history = (await readMigrationHistory()).rows;
    assert.deepEqual(history, migrationHistory);
    assert.deepEqual(await readData(), before);
    migrate();
    assert.deepEqual((await readMigrationHistory()).rows, history);
    assert.deepEqual(await readData(), before);
    assert.equal((await client.query("SELECT to_regclass('public.route_rules_legacy') AS archive")).rows[0].archive, null);

    // The original, untracked v2 layout must still receive the cap migration normally.
    await client.query(`
      DROP SCHEMA drizzle CASCADE;
      ALTER TABLE route_rules DROP COLUMN max_calls;
      ALTER TABLE sip_users DROP COLUMN max_calls;
    `);
    migrate();
    assert.deepEqual((await readMigrationHistory()).rows, history);
    assert.equal((await client.query('SELECT max_calls FROM route_rules')).rows[0].max_calls, 0);
    assert.equal((await client.query('SELECT max_calls FROM sip_users')).rows[0].max_calls, 0);
  });

});
