import assert from 'node:assert/strict';
import { test } from 'node:test';
import {
  connectFakeEngine,
  loadChannel,
  loadPersistentChannel,
  status,
  waitForFrame,
} from '../../tests/helpers/engineChannel';

test('fake engine sends status over the backend channel without receiving an ACK', { timeout: 5000 }, async (t) => {
  const { channel, store, setTime } = loadChannel();
  const { engine, messages, flush } = await connectFakeEngine(t, channel);
  assert.equal(messages.length, 1);
  assert.equal(messages[0].type, 'snapshot');
  messages.length = 0;
  engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  await flush();
  assert.deepEqual(store.get(status.engine_id)?.status, status);
  assert.deepEqual(messages, []);
  for (const uptime of [15, 20, 25]) {
    const receivedAt = `2026-12-29T10:00:${uptime}.000Z`;
    setTime(receivedAt);
    const current = { ...status, uptime_seconds: uptime };
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: current }));
    await flush();
    assert.deepEqual(store.get(status.engine_id), { status: current, received_at: receivedAt });
    assert.deepEqual(messages, []);
  }
  engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...status, state: 'invalid' } }));
  await flush();
  assert.equal(store.get(status.engine_id)?.status.uptime_seconds, 25);
  assert.deepEqual(messages, []);
});

test('connectivity endpoint follows heartbeats, silence, close and reconnect', { timeout: 10000 }, async (t) => {
  const { channel, store, advance } = loadChannel();
  const first = await connectFakeEngine(t, channel);
  assert.deepEqual(await first.endpoint(), {
    success: true,
    data: { engines: [] },
  });
  first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  await first.flush();
  const online = {
    success: true,
    data: { engines: [{ status: 'online', last_seen_at: '2026-12-29T10:00:00.000Z', engine_status: status }] },
  };
  assert.deepEqual(await first.endpoint(), online);
  advance(10_000);
  first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...status, state: 'bad' } }));
  await first.flush();
  assert.deepEqual(await first.endpoint(), {
    ...online,
    data: { engines: [{ ...online.data.engines[0], status: 'offline' }] },
  });
  const second = await connectFakeEngine(t, channel);
  second.engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  await second.flush();
  assert.deepEqual(await second.endpoint(), online);
  first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...status, uptime_seconds: 999 } }));
  await first.flush();
  assert.equal(store.get(status.engine_id)?.status.uptime_seconds, status.uptime_seconds);
  const oldClosed = waitForFrame(first.engine, 'close');
  first.engine.close();
  await oldClosed;
  assert.deepEqual(await second.endpoint(), online);
  const closed = waitForFrame(second.engine, 'close');
  second.engine.close();
  await closed;
  assert.deepEqual(await second.endpoint(), {
    ...online,
    data: { engines: [{ ...online.data.engines[0], status: 'offline' }] },
  });
});

test(
  'business metrics are stored without ACK and invalid metrics preserve payload and receive time',
  { timeout: 5000 },
  async (t) => {
    const { channel, store, setTime } = loadChannel();
    const { engine, messages, flush } = await connectFakeEngine(t, channel);
    messages.length = 0;
    const metrics = { calls_active: 3, calls_peak: 7, calls_total: 12, registered_users: 5 };
    const extended = { ...status, metrics };
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: extended }));
    await flush();
    const original = store.get(status.engine_id);
    assert.deepEqual(original, { status: extended, received_at: '2026-12-29T10:00:00.000Z' });
    assert.deepEqual(messages, []);
    setTime('2026-12-29T10:00:05Z');
    for (const invalid of [
      null,
      {},
      { ...metrics, calls_peak: 2 },
      { ...metrics, registered_users: -1 },
      { ...metrics, calls_total: 1.5 },
      { ...metrics, calls_active: '3' },
      { ...metrics, extra: 0 },
    ]) {
      engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...extended, metrics: invalid } }));
      await flush();
      assert.deepEqual(store.get(status.engine_id), original);
      assert.deepEqual(store.snapshot(status.engine_id).engine_status, extended);
      assert.equal(store.snapshot(status.engine_id).last_seen_at, original!.received_at);
      assert.deepEqual(messages, []);
    }
  },
);

test('complete snapshots replace metrics independently without ACK', { timeout: 5000 }, async (t) => {
  const { channel, store } = loadChannel();
  const { engine, messages, flush, endpoint } = await connectFakeEngine(t, channel);
  messages.length = 0;
  const snapshots = [
    { calls_active: 0, calls_peak: 0, calls_total: 0, registered_users: 0 },
    { calls_active: 2, calls_peak: 2, calls_total: 2, registered_users: 0 },
    { calls_active: 2, calls_peak: 2, calls_total: 2, registered_users: 3 },
    { calls_active: 0, calls_peak: 2, calls_total: 2, registered_users: 3 },
    { calls_active: 0, calls_peak: 2, calls_total: 2, registered_users: 0 },
  ];
  for (const [index, metrics] of snapshots.entries()) {
    const current = { ...status, uptime_seconds: index * 5, route_snapshot_version: index, metrics };
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: current }));
    await flush();
    assert.deepEqual(store.get(status.engine_id)?.status, current);
    assert.deepEqual(store.snapshot(status.engine_id).engine_status, current);
    assert.deepEqual((await endpoint()).data.engines[0].engine_status, current);
    assert.deepEqual(messages, []);
  }
});

test('fake-engine snapshots produce absolute Prometheus exposition', { timeout: 5000 }, async (t) => {
  const { channel, advance } = loadChannel();
  const { engine, messages, flush, scrape } = await connectFakeEngine(t, channel);
  messages.length = 0;
  for (const calls_total of [0, 5, 5, 0]) {
    const current = { ...status, metrics: { calls_active: 0, calls_peak: 0, calls_total, registered_users: 0 } };
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: current }));
    await flush();
    const text = await scrape();
    assert.ok(text.includes(`sbc_engine_calls_total{engine_id="channel-engine"} ${calls_total}\n`));
    assert.match(text, /# TYPE sbc_engine_calls_total counter/);
    assert.equal(await scrape(), text);
    assert.deepEqual(messages, []);
  }
  advance(10000);
  assert.doesNotMatch(await scrape(), /sbc_engine_calls_total/);
  assert.match(await scrape(), /sbc_engine_connected\{engine_id="channel-engine"\} 0/);
});

for (const persistent of [false, true]) {
  test(
    `concurrent engine lifecycle with ${persistent ? 'PostgreSQL persistence' : 'handler boundaries'}`,
    {
      timeout: 15000,
      skip:
        persistent && !process.env.SBC_TEST_DATABASE_URL
          ? 'Set SBC_TEST_DATABASE_URL for PostgreSQL persistence'
          : false,
    },
    async (t) => {
      const database = persistent ? await loadPersistentChannel(process.env.SBC_TEST_DATABASE_URL!) : undefined;
      const context = database ?? loadChannel();
      const { channel, store, setTime } = context;
      const sharedRoutes = {
        schema_version: 2 as const,
        table_id: 'default',
        version: 42,
        routes: [
          {
            id: 'shared-route',
            priority: 1,
            match: { dest_pattern: 'service', source_cidr: [] },
            action: 'route' as const,
            targets: [{ kind: 'sip' as const, address: '192.0.2.50', port: 5060 }],
            rewrite: {},
          },
        ],
      };
      const sharedUsers = {
        users: [{ username: 'shared-user', realm: 'example.test', ha1: 'test-ha1', enabled: true }],
      };
      context.setSnapshots(sharedRoutes, sharedUsers);
      try {
        const first = await connectFakeEngine(t, channel);
        const second = await first.connectPeer();
        for (const peer of [first, second]) {
          assert.deepEqual(peer.messages[0].routes_snapshot, sharedRoutes);
          assert.deepEqual(peer.messages[0].users_snapshot, sharedUsers);
          peer.messages.length = 0;
        }
        const a = {
          ...status,
          engine_id: 'engine-01',
          metrics: { calls_active: 1, calls_peak: 2, calls_total: 7, registered_users: 3 },
        };
        const b = {
          ...status,
          engine_id: 'engine-02',
          metrics: { calls_active: 4, calls_peak: 5, calls_total: 13, registered_users: 6 },
        };
        const publish = async (peer: Pick<typeof first, 'engine' | 'flush' | 'messages'>, payload: typeof a) => {
          const before = [...peer.messages];
          peer.engine.send(JSON.stringify({ type: 'engine_status', engine_status: payload }));
          await peer.flush();
          assert.deepEqual(peer.messages, before);
        };
        const records = async () => (await first.endpoint()).data.engines;
        await publish(first, a);
        await publish(second, b);
        assert.deepEqual(
          await records(),
          [a, b].map((engine_status) => ({
            status: 'online',
            last_seen_at: '2026-12-29T10:00:00.000Z',
            engine_status,
          })),
        );
        const text = await first.scrape();
        for (const value of [a, b]) {
          for (const [name, count] of Object.entries({ connected: 1, ...value.metrics })) {
            assert.ok(text.includes(`sbc_engine_${name}{engine_id="${value.engine_id}"} ${count}\n`), text);
          }
        }
        assert.equal(await first.scrape(), text);
        const broadcast = async (peers: Pick<typeof first, 'engine' | 'messages' | 'flush'>[]) => {
          for (const peer of peers) peer.messages.length = 0;
          const received = Promise.all(peers.map((peer) => waitForFrame(peer.engine, 'message')));
          channel.broadcastSnapshot();
          await received;
          for (const peer of peers) await peer.flush();
          assert.deepEqual(peers[0].messages, [
            {
              type: 'snapshot',
              routes_snapshot: sharedRoutes,
              users_snapshot: sharedUsers,
              seq: peers[0].messages[0].seq,
            },
          ]);
          for (const peer of peers) assert.deepEqual(peer.messages, peers[0].messages);
          for (const peer of peers) peer.messages.length = 0;
        };
        sharedRoutes.version++;
        await broadcast([first, second]);

        const sendEvents = async (peers: Pick<typeof first, 'engine' | 'messages' | 'flush'>[], suffix: string) => {
          for (const [index, peer] of peers.entries()) {
            for (const [type, payload] of [
              [
                'call_started',
                {
                  sip_call_id: `call-${suffix}-${index}`,
                  caller: `caller-${index}`,
                  callee: 'service',
                  started_at: '2026-12-29T10:00:00Z',
                },
              ],
              [
                'registration',
                {
                  aor: `sip:user-${suffix}-${index}@example.test`,
                  contact_uri: `sip:user@192.0.2.${index + 1}:5060`,
                  source_address: `192.0.2.${index + 1}`,
                  source_port: 5060,
                  transport: 'udp',
                  expires_in_s: 60,
                  removed: false,
                },
              ],
            ] as const) {
              for (const recipient of peers) recipient.messages.length = 0;
              const ack = waitForFrame(peer.engine, 'message');
              peer.engine.send(JSON.stringify({ type, [type]: payload }));
              await ack;
              for (const recipient of peers) await recipient.flush();
              assert.deepEqual(peer.messages, [{ type: 'ack', success: true }]);
              for (const recipient of peers.filter((candidate) => candidate !== peer))
                assert.deepEqual(recipient.messages, []);
            }
          }
        };
        await sendEvents([first, second], 'initial');
        if (database) {
          assert.deepEqual(
            (await database.client.query('SELECT sip_call_id, caller FROM pg_temp.calls ORDER BY sip_call_id')).rows,
            [
              { sip_call_id: 'call-initial-0', caller: 'caller-0' },
              { sip_call_id: 'call-initial-1', caller: 'caller-1' },
            ],
          );
          assert.deepEqual(
            (await database.client.query('SELECT aor FROM pg_temp.sip_registrations ORDER BY aor')).rows,
            [{ aor: 'sip:user-initial-0@example.test' }, { aor: 'sip:user-initial-1@example.test' }],
          );
        } else assert.deepEqual(context.applied, ['call_started', 'registration', 'call_started', 'registration']);

        const closed = waitForFrame(first.engine, 'close');
        first.engine.close();
        await closed;
        assert.deepEqual(
          (await records()).map((record: { status: string }) => record.status),
          ['offline', 'online'],
        );
        const offline = await first.scrape();
        assert.match(offline, /sbc_engine_connected{engine_id="engine-01"} 0/);
        assert.match(offline, /sbc_engine_connected{engine_id="engine-02"} 1/);
        assert.doesNotMatch(offline, /sbc_engine_calls_total{engine_id="engine-01"/);
        assert.match(offline, /sbc_engine_calls_total{engine_id="engine-02"} 13/);
        await sendEvents([second], 'survivor');
        const reconnected = await first.connectPeer();
        setTime('2026-12-29T10:00:01Z');
        const restarted = { ...a, boot_id: 'boot-02', uptime_seconds: 0 };
        await publish(reconnected, restarted);
        const beforeReplacement = await records();
        assert.deepEqual(
          beforeReplacement.map((record: { status: string }) => record.status),
          ['online', 'online'],
        );
        assert.deepEqual(beforeReplacement[0].engine_status, restarted);

        // Keep an old socket open during takeover so its late frames cross the real channel.
        const replacement = await first.connectPeer();
        setTime('2026-12-29T10:00:02Z');
        const newest = {
          ...restarted,
          boot_id: 'boot-03',
          metrics: { calls_active: 0, calls_peak: 0, calls_total: 0, registered_users: 0 },
        };
        await publish(replacement, newest);
        const authoritative = await records();
        assert.equal(authoritative.length, 2);
        assert.deepEqual(authoritative[0].engine_status, newest);
        assert.deepEqual(authoritative[1], beforeReplacement[1]);
        setTime('2026-12-29T10:00:03Z');
        await publish(reconnected, { ...a, uptime_seconds: 999 });
        assert.deepEqual(await records(), authoritative);
        await reconnected.close();
        assert.deepEqual(await records(), authoritative);
        assert.deepEqual(store.get(a.engine_id)?.status, newest);
        sharedRoutes.version++;
        await broadcast([second, replacement]);
        await sendEvents([second, replacement], 'replacement');
        if (database) {
          assert.equal(
            (await database.client.query('SELECT count(*)::int AS count FROM pg_temp.calls')).rows[0].count,
            5,
          );
          assert.equal(
            (await database.client.query('SELECT count(*)::int AS count FROM pg_temp.sip_registrations')).rows[0].count,
            5,
          );
        }
        const recovered = await first.scrape();
        assert.match(recovered, /sbc_engine_connected{engine_id="engine-01"} 1/);
        assert.match(recovered, /sbc_engine_calls_total{engine_id="engine-01"} 0/);
        assert.match(recovered, /sbc_engine_calls_total{engine_id="engine-02"} 13/);
        assert.deepEqual(context.errors, []);
      } finally {
        await database?.client.end();
      }
    },
  );
}
