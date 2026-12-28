const assert = require('node:assert/strict');
const { randomUUID } = require('node:crypto');
const { execFileSync } = require('node:child_process');
const { test } = require('node:test');
const { Client } = require('pg');
const { drizzle } = require('drizzle-orm/node-postgres');

test('rule caps round trip through creation, replacement, swaps and snapshots', async (t) => {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const url = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: url.href });
  const database = `sbc_routes_test_${randomUUID().replaceAll('-', '')}`;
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
  url.pathname = `/${database}`;
  url.searchParams.delete('dbname');
  url.searchParams.delete('database');
  execFileSync(process.execPath, ['node_modules/drizzle-kit/bin.cjs', 'push', '--force'], {
    env: { ...process.env, DATABASE_URL: url.href }, stdio: 'pipe',
  });
  client = new Client({ connectionString: url.href });
  await client.connect();
  await client.query("INSERT INTO route_tables (table_id, version) VALUES ('default', 1)");

  // Exercise the real Drizzle queries and controllers against an isolated database.
  const dbPath = require.resolve('../dist/db/client');
  require.cache[dbPath] = { id: dbPath, filename: dbPath, loaded: true, exports: { db: drizzle(client) } };
  let broadcasts = 0;
  const channelPath = require.resolve('../dist/ws/engineChannel');
  require.cache[channelPath] = {
    id: channelPath, filename: channelPath, loaded: true,
    exports: { broadcastSnapshot: () => broadcasts++ },
  };
  const { createRoute, updateRoute, swapRoute, getRouteSnapshot } = require('../dist/controllers/routesController');
  const targets = ['z-primary', 'a-backup'].map((address) => ({
    kind: 'sip', address, port: 5060, codec: null,
  }));
  const capped = {
    id: 'capped', priority: 10, action: 'route', max_calls: 5,
    match: { dest_pattern: '100', source_cidr: [] }, rewrite: {}, targets,
  };
  const { max_calls, ...unlimited } = { ...capped, id: 'unlimited', priority: 20 };
  let mutations = 0;
  const mutate = async (handler, body, id) => {
    const res = { status() { return this; }, json(value) { this.body = value; } };
    await handler({ body, params: { id } }, res);
    assert.equal(res.body.success, true);
    mutations++;
    assert.equal(broadcasts, mutations);
    return res.body.data;
  };
  const snapshot = async (caps) => {
    const result = await getRouteSnapshot();
    assert.equal(result.version, 1 + mutations);
    assert.deepEqual(Object.fromEntries(result.routes.map((rule) => [rule.id, rule.max_calls ?? 0])), caps);
    for (const rule of result.routes) {
      assert.notEqual(rule.max_calls, null);
      assert.deepEqual(rule.targets, targets);
    }
    const stored = await client.query('SELECT id, max_calls FROM route_rules ORDER BY id');
    assert.deepEqual(Object.fromEntries(stored.rows.map((row) => [row.id, row.max_calls])), caps);
    return result;
  };
  await mutate(createRoute, capped);
  await mutate(createRoute, unlimited);
  await snapshot({ capped: 5, unlimited: 0 });
  await mutate(updateRoute, { ...capped, max_calls: 9 }, capped.id);
  await snapshot({ capped: 9, unlimited: 0 });
  await mutate(updateRoute, { ...unlimited, id: capped.id, priority: 10 }, capped.id);
  await snapshot({ capped: 0, unlimited: 0 });
  await mutate(updateRoute, { ...unlimited, max_calls: 7 }, unlimited.id);
  await mutate(swapRoute, { target_id: unlimited.id, rule: { ...capped, max_calls: 3 } }, capped.id);
  const swapped = await snapshot({ capped: 3, unlimited: 7 });
  assert.deepEqual(swapped.routes.map(({ id, priority }) => [id, priority]), [['unlimited', 10], ['capped', 20]]);
  await mutate(swapRoute, { target_id: unlimited.id, rule: { ...unlimited, id: capped.id } }, capped.id);
  await snapshot({ capped: 0, unlimited: 7 });

  // Defensive serialization for nullable rows from older storage.
  await client.query('ALTER TABLE route_rules ALTER COLUMN max_calls DROP NOT NULL');
  await client.query("UPDATE route_rules SET max_calls = NULL WHERE id = 'capped'");
  const nullable = await getRouteSnapshot();
  assert.equal(Object.hasOwn(nullable.routes.find(({ id }) => id === 'capped'), 'max_calls'), false);
  assert.ok(nullable.routes.every((rule) => rule.max_calls !== null));
});
