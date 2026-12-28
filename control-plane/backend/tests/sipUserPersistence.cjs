const assert = require('node:assert/strict');
const { createHash, randomUUID } = require('node:crypto');
const { execFileSync } = require('node:child_process');
const { test } = require('node:test');
const { Client } = require('pg');
const { drizzle } = require('drizzle-orm/node-postgres');

test('SIP user caps persist through creation, listing, partial updates and snapshots', async (t) => {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const url = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: url.href });
  const database = `sbc_users_test_${randomUUID().replaceAll('-', '')}`;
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

  const dbPath = require.resolve('../dist/db/client');
  require.cache[dbPath] = { id: dbPath, filename: dbPath, loaded: true, exports: { db: drizzle(client) } };
  let broadcasts = 0;
  const channelPath = require.resolve('../dist/ws/engineChannel');
  require.cache[channelPath] = {
    id: channelPath, filename: channelPath, loaded: true,
    exports: { broadcastSnapshot: () => broadcasts++ },
  };
  const { createSipUser, updateSipUser, getSipUsers, getUsersSnapshot } = require('../dist/controllers/sipUsersController');
  const { sipUserBodySchema, sipUserUpdateBodySchema } = require('../dist/schemas/sipUsersSchemas');
  const invoke = async (handler, body, id) => {
    const res = { status(code) { this.code = code; return this; }, json(value) { this.body = value; } };
    await handler({ body, params: { id } }, res);
    assert.equal(res.body.success, true);
    return res;
  };
  let mutations = 0;
  const mutate = async (handler, body, id) => {
    const schema = handler === createSipUser ? sipUserBodySchema : sipUserUpdateBodySchema;
    const res = await invoke(handler, schema.parse(body), id);
    assert.equal(res.code, handler === createSipUser ? 201 : 200);
    assert.equal(broadcasts, ++mutations);
    assert.equal(Object.hasOwn(res.body.data, 'ha1'), false);
    assert.equal(Object.hasOwn(res.body.data, 'password'), false);
    return res.body.data;
  };
  const hash = (password) => createHash('md5').update(`alice:example.test:${password}`).digest('hex');
  let expectedHash = hash('secret');
  let enabled = true;
  const verify = async (user, cap) => {
    const { rows: [stored] } = await client.query('SELECT * FROM sip_users WHERE id = $1', [user.id]);
    assert.equal(stored.max_calls, cap);
    assert.equal(stored.ha1, expectedHash);
    const expected = { id: user.id, username: 'alice', realm: 'example.test', enabled,
      ...(cap === null ? {} : { max_calls: cap }) };
    assert.deepEqual(user, expected);
    const listed = await invoke(getSipUsers);
    assert.deepEqual(listed.body.data.find(({ id }) => id === user.id), expected);
    const snapshot = await getUsersSnapshot();
    const { id, max_calls, ...wire } = expected;
    if (max_calls) wire.max_calls = max_calls;
    assert.deepEqual(snapshot.users.find(({ username }) => username === 'alice'), { ...wire, ha1: expectedHash });
    assert.equal(broadcasts, mutations);
  };
  let user = await mutate(createSipUser, { username: 'alice', realm: 'example.test', password: 'secret', max_calls: 5 });
  await verify(user, 5);
  for (const cap of [9, 0, 3]) {
    user = await mutate(updateSipUser, { max_calls: cap }, user.id);
    await verify(user, cap);
  }
  user = await mutate(updateSipUser, {}, user.id);
  await verify(user, 3);
  expectedHash = hash('replacement');
  user = await mutate(updateSipUser, { password: 'replacement' }, user.id);
  await verify(user, 3);
  enabled = false;
  user = await mutate(updateSipUser, { enabled }, user.id);
  await verify(user, 3);
  user = await mutate(updateSipUser, { max_calls: 0 }, user.id);
  await verify(user, 0);
  const unlimited = await mutate(createSipUser, { username: 'bob', realm: 'example.test', password: 'secret' });
  assert.equal(unlimited.max_calls, 0);
  const explicitZero = await mutate(createSipUser, { username: 'carol', realm: 'example.test', password: 'secret', max_calls: 0 });
  assert.equal(explicitZero.max_calls, 0);

  // Older storage can contain NULL: omit it from both public and engine payloads.
  await client.query('ALTER TABLE sip_users ALTER COLUMN max_calls DROP NOT NULL');
  await client.query('UPDATE sip_users SET max_calls = NULL WHERE id = $1', [user.id]);
  const listed = await invoke(getSipUsers);
  user = listed.body.data.find(({ id }) => id === user.id);
  await verify(user, null);
  user = await mutate(updateSipUser, { enabled }, user.id);
  await verify(user, null);
  user = await mutate(updateSipUser, { max_calls: 2 }, user.id);
  await verify(user, 2);
});
