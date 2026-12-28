const assert = require('node:assert/strict');
const { randomUUID } = require('node:crypto');
const { execFileSync } = require('node:child_process');
const { once } = require('node:events');
const { createServer } = require('node:http');
const { test } = require('node:test');
const { Client, Pool } = require('pg');
const { drizzle } = require('drizzle-orm/node-postgres');
const { WebSocket } = require('ws');

test('engine websocket delivers persisted call caps on connect, mutations and reconnect', { timeout: 30000 }, async (t) => {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const url = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: url.href });
  const database = `sbc_ws_test_${randomUUID().replaceAll('-', '')}`;
  const server = createServer();
  const sockets = new Set();
  let pool;
  let created = false;
  t.after(async () => {
    for (const socket of sockets) socket.terminate();
    if (server.listening) await new Promise((resolve) => server.close(resolve));
    await pool?.end();
    try {
      if (created) await admin.query(`DROP DATABASE "${database}"`);
    } finally {
      await admin.end();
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
  pool = new Pool({ connectionString: url.href });
  await pool.query("INSERT INTO route_tables (table_id, version) VALUES ('default', 1)");
  const dbPath = require.resolve('../dist/db/client');
  require.cache[dbPath] = { id: dbPath, filename: dbPath, loaded: true, exports: { db: drizzle(pool) } };
  // Keep the actual engine channel and controller broadcasts: only redirect the database.
  const { attachEngineChannel } = require('../dist/ws/engineChannel');
  const { createRoute, updateRoute, swapRoute, deleteRoute } = require('../dist/controllers/routesController');
  const { createSipUser, updateSipUser, deleteSipUser } = require('../dist/controllers/sipUsersController');
  const { sipUserBodySchema, sipUserUpdateBodySchema } = require('../dist/schemas/sipUsersSchemas');
  const invoke = async (handler, body, id) => {
    const res = { status() { return this; }, json(value) { this.body = value; } };
    await handler({ body, params: { id } }, res);
    assert.equal(res.body.success, true);
    return res.body.data;
  };
  const rule = (id, priority, cap) => ({
    id, priority, match: { dest_pattern: id, source_cidr: [] }, action: 'route', rewrite: {},
    targets: [{ kind: 'sip', address: 'primary.test', port: 5060 },
      { kind: 'sip', address: 'backup.test', port: 5060 }],
    ...(cap === undefined ? {} : { max_calls: cap }),
  });
  await invoke(createRoute, rule('capped', 10, 5));
  await invoke(createRoute, rule('unlimited', 20));
  await invoke(createRoute, rule('zero', 30, 0));
  const user = await invoke(createSipUser, sipUserBodySchema.parse({
    username: 'alice', realm: 'example.test', password: 'secret', max_calls: 3,
  }));
  for (const [username, cap] of [['legacy', undefined], ['zero', 0]]) {
    await invoke(createSipUser, sipUserBodySchema.parse({
      username, realm: 'example.test', password: 'secret', max_calls: cap,
    }));
  }
  // Defensive compatibility with older nullable storage as well as default-zero rows.
  await pool.query('ALTER TABLE route_rules ALTER COLUMN max_calls DROP NOT NULL');
  await pool.query("UPDATE route_rules SET max_calls = NULL WHERE id = 'unlimited'");
  await pool.query('ALTER TABLE sip_users ALTER COLUMN max_calls DROP NOT NULL');
  await pool.query("UPDATE sip_users SET max_calls = NULL WHERE username = 'legacy'");

  attachEngineChannel(server);
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const connect = () => {
    const socket = new WebSocket(`ws://127.0.0.1:${server.address().port}/ws/engine`);
    sockets.add(socket);
    return socket;
  };
  let socket = connect();
  let seq = 0;
  let version = 4;
  const check = (message, routeCaps, userCaps) => {
    const envelope = JSON.parse(message.toString());
    assert.deepEqual(Object.keys(envelope).sort(), ['routes_snapshot', 'seq', 'type', 'users_snapshot']);
    assert.equal(envelope.type, 'snapshot');
    assert.equal(envelope.seq, seq + 1);
    seq = envelope.seq;
    const routes = envelope.routes_snapshot;
    assert.equal(routes.schema_version, 2);
    assert.equal(routes.table_id, 'default');
    assert.equal(routes.version, version);
    const checkCaps = (records, key, caps) => {
      assert.equal(records.length, Object.keys(caps).length);
      for (const record of records) {
        assert.ok(Object.hasOwn(caps, record[key]));
        const cap = caps[record[key]];
        assert.equal(Object.hasOwn(record, 'max_calls'), cap !== undefined);
        assert.equal(record.max_calls, cap);
      }
    };
    checkCaps(routes.routes, 'id', routeCaps);
    checkCaps(envelope.users_snapshot.users, 'username', userCaps);
    for (const record of routes.routes) {
      assert.deepEqual(record.targets.map(({ address }) => address), ['primary.test', 'backup.test']);
    }
    assert.deepEqual(routes.routes.map(({ priority }) => priority),
      routes.routes.map(({ priority }) => priority).sort((a, b) => a - b));
    return envelope;
  };
  let routeCaps = { capped: 5, unlimited: undefined, zero: undefined };
  let userCaps = { alice: 3, legacy: undefined, zero: undefined };
  check((await once(socket, 'message'))[0], routeCaps, userCaps);
  const mutate = async (handler, body, id, routeWrite = false) => {
    const delivered = once(socket, 'message');
    const result = await invoke(handler, body, id);
    if (routeWrite) version++;
    check((await delivered)[0], routeCaps, userCaps);
    return result;
  };
  routeCaps.capped = 9;
  await mutate(updateRoute, rule('capped', 10, 9), 'capped', true);
  userCaps.alice = 7;
  await mutate(updateSipUser, { max_calls: 7 }, user.id);
  // An unrelated partial update rebuilds both snapshots without losing either cap.
  await mutate(updateSipUser, sipUserUpdateBodySchema.parse({ enabled: false }), user.id);
  routeCaps.capped = undefined;
  await mutate(updateRoute, rule('capped', 10), 'capped', true);
  userCaps.alice = undefined;
  await mutate(updateSipUser, { max_calls: 0 }, user.id);
  routeCaps.capped = 4;
  await mutate(swapRoute, { target_id: 'zero', rule: rule('capped', 10, 4) }, 'capped', true);
  routeCaps.capped = undefined;
  await mutate(swapRoute, { target_id: 'zero', rule: rule('capped', 30) }, 'capped', true);
  routeCaps.capped = 2;
  await mutate(updateRoute, rule('capped', 10, 2), 'capped', true);
  userCaps.alice = 6;
  await mutate(updateSipUser, { max_calls: 6 }, user.id);

  // Reconnect reads persisted state through the same full-snapshot mechanism.
  const closed = once(socket, 'close');
  socket.close();
  await closed;
  socket = connect();
  check((await once(socket, 'message'))[0], routeCaps, userCaps);
  delete routeCaps.capped;
  await mutate(deleteRoute, undefined, 'capped', true);
  delete userCaps.alice;
  await mutate(deleteSipUser, undefined, user.id);
});
