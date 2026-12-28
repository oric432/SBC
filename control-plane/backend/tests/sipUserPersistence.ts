import { sipUserBodySchema, sipUserUpdateBodySchema } from '../src/schemas/sipUsersSchemas';
import type { SipUserPublic } from '../src/types/sipRegistrar';
import { mockModule, invokeController, type Controller } from './helpers/controllers';
import { createTestDatabase } from './helpers/database';
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { test } from 'node:test';
import { drizzle } from 'drizzle-orm/node-postgres';

test('SIP user caps persist through creation, listing, partial updates and snapshots', async (t) => {
  const { connection: client } = await createTestDatabase(t);
  const dbPath = require.resolve('../src/db/client');
  mockModule(dbPath, { db: drizzle(client) });
  let broadcasts = 0;
  const channelPath = require.resolve('../src/ws/engineChannel');
  mockModule(channelPath, { broadcastSnapshot: () => broadcasts++ });
  const { createSipUser, updateSipUser, getSipUsers, getUsersSnapshot } =
    await import('../src/controllers/sipUsersController.js');
  const invoke = invokeController<SipUserPublic>;
  let mutations = 0;
  const mutate = async (handler: Controller, body: unknown, id?: string | number) => {
    const schema = handler === createSipUser ? sipUserBodySchema : sipUserUpdateBodySchema;
    const res = await invoke(handler, schema.parse(body), id);
    assert.equal(res.code, handler === createSipUser ? 201 : 200);
    assert.equal(broadcasts, ++mutations);
    assert.equal(Object.hasOwn(res.body.data, 'ha1'), false);
    assert.equal(Object.hasOwn(res.body.data, 'password'), false);
    return res.body.data;
  };
  const hash = (password: string) => createHash('md5').update(`alice:example.test:${password}`).digest('hex');
  let expectedHash = hash('secret');
  let enabled = true;
  const verify = async (user: SipUserPublic, cap: number | null) => {
    const {
      rows: [stored],
    } = await client.query('SELECT * FROM sip_users WHERE id = $1', [user.id]);
    assert.equal(stored.max_calls, cap);
    assert.equal(stored.ha1, expectedHash);
    const expected = {
      id: user.id,
      username: 'alice',
      realm: 'example.test',
      enabled,
      ...(cap === null ? {} : { max_calls: cap }),
    };
    assert.deepEqual(user, expected);
    const listed = await invokeController<SipUserPublic[]>(getSipUsers);
    assert.deepEqual(
      listed.body.data.find(({ id }) => id === user.id),
      expected,
    );
    const snapshot = await getUsersSnapshot();
    const { max_calls } = expected;
    const wire: Omit<SipUserPublic, 'id'> = {
      username: expected.username,
      realm: expected.realm,
      enabled: expected.enabled,
    };
    if (max_calls) wire.max_calls = max_calls;
    assert.deepEqual(
      snapshot.users.find(({ username }) => username === 'alice'),
      { ...wire, ha1: expectedHash },
    );
    assert.equal(broadcasts, mutations);
  };
  let user = await mutate(createSipUser, {
    username: 'alice',
    realm: 'example.test',
    password: 'secret',
    max_calls: 5,
  });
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
  const explicitZero = await mutate(createSipUser, {
    username: 'carol',
    realm: 'example.test',
    password: 'secret',
    max_calls: 0,
  });
  assert.equal(explicitZero.max_calls, 0);

  // Older storage can contain NULL: omit it from both public and engine payloads.
  await client.query('ALTER TABLE sip_users ALTER COLUMN max_calls DROP NOT NULL');
  await client.query('UPDATE sip_users SET max_calls = NULL WHERE id = $1', [user.id]);
  const listed = await invokeController<SipUserPublic[]>(getSipUsers);
  user = listed.body.data.find(({ id }) => id === user.id)!;
  await verify(user, null);
  user = await mutate(updateSipUser, { enabled }, user.id);
  await verify(user, null);
  user = await mutate(updateSipUser, { max_calls: 2 }, user.id);
  await verify(user, 2);
});
