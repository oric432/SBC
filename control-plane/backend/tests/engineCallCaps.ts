import { sipUserBodySchema, sipUserUpdateBodySchema } from '../src/schemas/sipUsersSchemas';
import type { AddressInfo } from 'node:net';
import type { SipRouteRule, SipRouteSnapshot } from '../src/types/sipRoutes';
import type { SipUserPublic, SipUserSnapshot } from '../src/types/sipRegistrar';
import { mockModule, invokeController, type Controller } from './helpers/controllers';
import { createTestDatabase } from './helpers/database';
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { test } from 'node:test';
import { drizzle } from 'drizzle-orm/node-postgres';
import { WebSocket } from 'ws';

type Caps = Record<string, number | undefined>;

test(
  'engine websocket delivers persisted call caps on connect, mutations and reconnect',
  { timeout: 30000 },
  async (t) => {
    const server = createServer();
    const sockets = new Set<WebSocket>();
    // Close websocket users before the database helper closes its pool.
    t.after(async () => {
      for (const socket of sockets) socket.terminate();
      if (server.listening)
        await new Promise<void>((resolve, reject) => server.close((error) => (error ? reject(error) : resolve())));
    });
    const { connection: pool } = await createTestDatabase(t, { pooled: true });
    await pool.query(`
      INSERT INTO route_tables (table_id, version) VALUES ('default', 1)
    `);
    const dbPath = require.resolve('../src/db/client');
    mockModule(dbPath, { db: drizzle(pool) });
    // Keep the actual engine channel and controller broadcasts: only redirect the database.
    const { attachEngineChannel } = await import('../src/ws/engineChannel.js');
    const { createRoute, updateRoute, swapRoute, deleteRoute } = await import('../src/controllers/routesController.js');
    const { createSipUser, updateSipUser, deleteSipUser } = await import('../src/controllers/sipUsersController.js');
    const invoke = invokeController;
    const rule = (id: string, priority: number, cap?: number): SipRouteRule => ({
      id,
      priority,
      match: { dest_pattern: id, source_cidr: [] },
      action: 'route',
      rewrite: {},
      targets: [
        { kind: 'sip', address: 'primary.test', port: 5060 },
        { kind: 'sip', address: 'backup.test', port: 5060 },
      ],
      ...(cap === undefined ? {} : { max_calls: cap }),
    });
    await invoke(createRoute, rule('capped', 10, 5));
    await invoke(createRoute, rule('unlimited', 20));
    await invoke(createRoute, rule('zero', 30, 0));
    const {
      body: { data: user },
    } = await invoke<SipUserPublic>(
      createSipUser,
      sipUserBodySchema.parse({
        username: 'alice',
        realm: 'example.test',
        password: 'secret',
        max_calls: 3,
      }),
    );
    for (const [username, cap] of [
      ['legacy', undefined],
      ['zero', 0],
    ]) {
      await invoke(
        createSipUser,
        sipUserBodySchema.parse({
          username,
          realm: 'example.test',
          password: 'secret',
          max_calls: cap,
        }),
      );
    }
    // Defensive compatibility with older nullable storage as well as default-zero rows.
    await pool.query('ALTER TABLE route_rules ALTER COLUMN max_calls DROP NOT NULL');
    await pool.query(`
      UPDATE route_rules SET max_calls = NULL WHERE id = 'unlimited'
    `);
    await pool.query('ALTER TABLE sip_users ALTER COLUMN max_calls DROP NOT NULL');
    await pool.query(`
      UPDATE sip_users SET max_calls = NULL WHERE username = 'legacy'
    `);

    attachEngineChannel(server);
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    const connect = () => {
      const socket = new WebSocket(`ws://127.0.0.1:${(server.address() as AddressInfo).port}/ws/engine`);
      sockets.add(socket);
      return socket;
    };
    let socket = connect();
    let seq = 0;
    let version = 4;
    const check = (message: Buffer, routeCaps: Caps, userCaps: Caps) => {
      const envelope = JSON.parse(message.toString()) as {
        type: string;
        seq: number;
        routes_snapshot: SipRouteSnapshot;
        users_snapshot: SipUserSnapshot;
      };
      assert.deepEqual(Object.keys(envelope).sort(), ['routes_snapshot', 'seq', 'type', 'users_snapshot']);
      assert.equal(envelope.type, 'snapshot');
      assert.equal(envelope.seq, seq + 1);
      seq = envelope.seq;
      const routes = envelope.routes_snapshot;
      assert.equal(routes.schema_version, 2);
      assert.equal(routes.table_id, 'default');
      assert.equal(routes.version, version);
      const checkCaps = <K extends string>(
        records: (Record<K, string> & { max_calls?: number })[],
        key: K,
        caps: Caps,
      ) => {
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
        assert.deepEqual(
          record.targets.map(({ address }) => address),
          ['primary.test', 'backup.test'],
        );
      }
      assert.deepEqual(
        routes.routes.map(({ priority }) => priority),
        routes.routes.map(({ priority }) => priority).sort((a, b) => a - b),
      );
      return envelope;
    };
    const routeCaps: Caps = { capped: 5, unlimited: undefined, zero: undefined };
    const userCaps: Caps = { alice: 3, legacy: undefined, zero: undefined };
    check((await once(socket, 'message'))[0], routeCaps, userCaps);
    const mutate = async (handler: Controller, body: unknown, id?: string | number, routeWrite = false) => {
      const delivered = once(socket, 'message');
      const result = await invoke(handler, body, id);
      if (routeWrite) version++;
      check((await delivered)[0], routeCaps, userCaps);
      return result.body.data;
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
  },
);
