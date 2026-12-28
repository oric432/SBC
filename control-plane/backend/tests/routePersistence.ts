import { mockModule, invokeController, type Controller } from './helpers/controllers';
import { createTestDatabase } from './helpers/database';
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { drizzle } from 'drizzle-orm/node-postgres';

test('rule caps round trip through creation, replacement, swaps and snapshots', async (t) => {
  const { connection: client } = await createTestDatabase(t);
  await client.query(`
      INSERT INTO route_tables (table_id, version) VALUES ('default', 1)
    `);

  // Exercise the real Drizzle queries and controllers against an isolated database.
  const dbPath = require.resolve('../src/db/client');
  mockModule(dbPath, { db: drizzle(client) });
  let broadcasts = 0;
  const channelPath = require.resolve('../src/ws/engineChannel');
  mockModule(channelPath, { broadcastSnapshot: () => broadcasts++ });
  const { createRoute, updateRoute, swapRoute, getRouteSnapshot } =
    await import('../src/controllers/routesController.js');
  const targets = ['z-primary', 'a-backup'].map((address) => ({
    kind: 'sip',
    address,
    port: 5060,
    codec: null,
  }));
  const capped = {
    id: 'capped',
    priority: 10,
    action: 'route',
    max_calls: 5,
    match: { dest_pattern: '100', source_cidr: [] },
    rewrite: {},
    targets,
  };
  const unlimited = { ...capped, id: 'unlimited', priority: 20, max_calls: undefined };
  let mutations = 0;
  const mutate = async (handler: Controller, body: unknown, id?: string) => {
    const res = await invokeController(handler, body, id);
    mutations++;
    assert.equal(broadcasts, mutations);
    return res.body.data;
  };
  const snapshot = async (caps: Record<string, number>) => {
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
  assert.deepEqual(
    swapped.routes.map(({ id, priority }) => [id, priority]),
    [
      ['unlimited', 10],
      ['capped', 20],
    ],
  );
  await mutate(swapRoute, { target_id: unlimited.id, rule: { ...unlimited, id: capped.id } }, capped.id);
  await snapshot({ capped: 0, unlimited: 7 });

  // Defensive serialization for nullable rows from older storage.
  await client.query('ALTER TABLE route_rules ALTER COLUMN max_calls DROP NOT NULL');
  await client.query(`
      UPDATE route_rules SET max_calls = NULL WHERE id = 'capped'
    `);
  const nullable = await getRouteSnapshot();
  assert.equal(
    Object.hasOwn(
      nullable.routes.find(({ id }) => id === 'capped')!,
      'max_calls',
    ),
    false,
  );
  assert.ok(nullable.routes.every((rule) => rule.max_calls !== null));
});
