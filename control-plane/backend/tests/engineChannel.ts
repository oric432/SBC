import assert from 'node:assert/strict';
import { test } from 'node:test';
import { WebSocket } from 'ws';
import type { EngineConnectivitySnapshot } from '../src/ws/engineStatusStore';
import { connectFakeEngine, loadChannel, status, waitForFrame } from './helpers/engineChannel';

test('status preserves call and registration ACKs over WebSocket', { timeout: 10000 }, async (t) => {
  const { channel, store, applied, errors, setTime, setApply } = loadChannel();
  const storeSet = t.mock.method(store, 'set');
  const { engine, messages, flush } = await connectFakeEngine(t, channel);
  assert.deepEqual(messages, [
    { type: 'snapshot', routes_snapshot: { routes: [] }, users_snapshot: { users: [] }, seq: 1 },
  ]);
  messages.length = 0;

  engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  await flush();
  assert.deepEqual(store.get(status.engine_id), { status, received_at: '2026-12-29T10:00:00.000Z' });
  assert.deepEqual(messages, []);
  const receivingSocket = storeSet.mock.calls[0].arguments[1];
  assert.notEqual(receivingSocket, engine);
  assert.equal(store.isOwnedBy(status.engine_id, receivingSocket), true);
  const original = store.get(status.engine_id);
  setTime('2026-12-29T10:01:00Z');
  for (const invalid of [
    { type: 'engine_status' },
    { type: 'engine_status', engine_status: { ...status, uptime_seconds: -1 } },
    { type: 'engine_status', engine_status: status, extra: true },
    { type: 'engine_status', engine_status: null },
  ])
    engine.send(JSON.stringify(invalid));
  await flush();
  assert.deepEqual(store.get(status.engine_id), original);
  assert.equal(errors.length, 4);
  assert.equal(storeSet.mock.callCount(), 1);
  assert.deepEqual(messages, []);

  // A normal event still gets its own ACK after status traffic.
  const normalAck = waitForFrame(engine, 'message');
  engine.send(JSON.stringify({ type: 'call_started', call_started: {} }));
  await normalAck;
  await flush();
  assert.deepEqual(messages, [{ type: 'ack', success: true }]);
  messages.length = 0;

  for (const [index, type] of ['call_updated', 'registration'].entries()) {
    let release!: () => void;
    let completed = false;
    const pending = new Promise<void>((resolve) => {
      release = resolve;
    });
    t.after(() => release());
    setApply(async (eventType) => {
      assert.equal(eventType, type);
      await pending;
      completed = true;
    });
    engine.send(JSON.stringify({ type, [type]: {} }));
    const updated = { ...status, uptime_seconds: 20 + index };
    const receivedAt = `2026-12-29T10:02:0${index}.000Z`;
    setTime(receivedAt);
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: updated }));
    await flush();
    assert.equal(applied.at(-1), type);
    assert.equal(completed, false);
    assert.deepEqual(store.get(status.engine_id), { status: updated, received_at: receivedAt });
    assert.deepEqual(messages, []);

    const beforeInvalid = store.get(status.engine_id);
    setTime('2026-12-29T10:03:00Z');
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...updated, state: 'invalid' } }));
    await flush();
    assert.deepEqual(store.get(status.engine_id), beforeInvalid);
    assert.equal(completed, false);
    assert.deepEqual(messages, []);

    const ack = waitForFrame(engine, 'message');
    release();
    await ack;
    // Another status after completion cannot consume or generate an extra event ACK.
    engine.send(JSON.stringify({ type: 'engine_status', engine_status: updated }));
    await flush();
    assert.equal(completed, true);
    assert.deepEqual(messages, [{ type: 'ack', success: true }]);
    messages.length = 0;
  }

  // Preserve negative ACKs as well as the normal success path.
  setApply(async (type) => {
    if (type === 'call_terminated' || type === 'registration') throw new Error('DB failed');
  });
  for (const type of ['call_terminated', 'registration']) {
    const response = waitForFrame(engine, 'message');
    engine.send(JSON.stringify({ type, [type]: {} }));
    await response;
    await flush();
    assert.deepEqual(messages, [{ type: 'ack', success: false }]);
    messages.length = 0;
  }
  assert.deepEqual(applied, ['call_started', 'call_updated', 'registration', 'call_terminated', 'registration']);
});

test(
  'invalid ingestion cannot bind identity, replace ownership or refresh heartbeat age',
  { timeout: 10000 },
  async (t) => {
    const { channel, store, advance, setTime, applied, errors } = loadChannel();
    const storeSet = t.mock.method(store, 'set');
    const first = await connectFakeEngine(t, channel);
    first.messages.length = 0;
    const malformed = (value: typeof status) => [
      '{"type":"engine_status",',
      ...[
        null,
        [],
        42,
        {},
        { type: 'engine_status' },
        ...[
          null,
          {},
          { ...value, state: 'invalid' },
          { ...value, metrics: null },
          { ...value, uptime_seconds: -1 },
          { ...value, extra: true },
        ].map((engine_status) => ({ type: 'engine_status', engine_status })),
        { type: 'engine_status', engine_status: value, extra: true },
      ].map((value) => JSON.stringify(value)),
    ];
    for (const frame of malformed(status)) first.engine.send(frame);
    await first.flush();
    assert.equal(storeSet.mock.callCount(), 0);
    assert.deepEqual(store.snapshots(), []);
    assert.deepEqual(first.messages, []);

    const valid = { ...status, engine_id: 'validated-engine' };
    first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: valid }));
    await first.flush();
    const owner = storeSet.mock.calls[0].arguments[1];
    assert.equal(store.isOwnedBy(valid.engine_id, owner), true);
    assert.equal(store.get(status.engine_id), undefined);
    const original = store.get(valid.engine_id);
    const peer = await first.connectPeer();
    peer.messages.length = 0;
    advance(9999);
    setTime('2026-12-29T10:01:00Z');
    for (const frame of malformed(valid)) {
      first.engine.send(frame);
      peer.engine.send(frame);
    }
    await Promise.all([first.flush(), peer.flush()]);
    assert.equal(errors.length, malformed(status).length * 3);
    assert.equal(storeSet.mock.callCount(), 1);
    assert.equal(store.isOwnedBy(valid.engine_id, owner), true);
    assert.deepEqual(store.get(valid.engine_id), original);
    assert.equal(store.connectivity(valid.engine_id).status, 'online');
    advance(1);
    assert.equal(store.connectivity(valid.engine_id).status, 'offline');
    assert.deepEqual(first.messages, []);
    assert.deepEqual(peer.messages, []);
    assert.deepEqual(applied, []);

    const other = { ...status, engine_id: 'other-engine' };
    peer.engine.send(JSON.stringify({ type: 'engine_status', engine_status: other }));
    await peer.flush();
    assert.deepEqual(store.get(other.engine_id), { status: other, received_at: '2026-12-29T10:01:00.000Z' });
    assert.equal(store.isOwnedBy(valid.engine_id, owner), true);
    assert.deepEqual(store.get(valid.engine_id), original);
    assert.deepEqual(peer.messages, []);
  },
);

test(
  'Prometheus absolute snapshots, types, zeros, resets, timeout, closure and recovery',
  { timeout: 10000 },
  async (t) => {
    const { channel, store, advance } = loadChannel();
    const first = await connectFakeEngine(t, channel);
    assert.doesNotMatch(await first.scrape(), /sbc_engine_/);
    assert.doesNotMatch(await first.scrape(), /sbc_engine_last_received_timestamp_seconds/);
    const send = async (value: typeof status) => {
      first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: value }));
      await first.flush();
    };
    await send(status);
    assert.doesNotMatch(await first.scrape(), /sbc_engine_calls_total|sbc_engine_route_snapshot_version/);
    const current = {
      ...status,
      route_snapshot_version: 0,
      metrics: { calls_active: 0, calls_peak: 3, calls_total: 7, registered_users: 0 },
    };
    await send(current);
    const text = await first.scrape();
    assert.match(text, /sbc_engine_connected\{engine_id="channel-engine"\} 1/);
    assert.match(text, /sbc_engine_last_received_timestamp_seconds\{engine_id="channel-engine"\} 1798538400/);
    assert.match(text, /sbc_engine_info\{engine_id="channel-engine",version="2"\} 1/);
    for (const [name, value] of Object.entries({
      calls_active: 0,
      calls_peak: 3,
      calls_total: 7,
      registered_users: 0,
      route_snapshot_version: 0,
      uptime_seconds: 10,
    })) {
      assert.ok(text.includes(`# TYPE sbc_engine_${name} ${name === 'calls_total' ? 'counter' : 'gauge'}\n`));
      assert.ok(text.includes(`sbc_engine_${name}{engine_id="channel-engine"} ${value}\n`));
    }
    await send(current);
    assert.deepEqual(await Promise.all([first.scrape(), first.scrape()]), [text, text]);
    advance(9999);
    assert.equal(await first.scrape(), text);
    advance(1);
    const offlineSnapshot = store.snapshots()[0];
    const receivedAt: string = offlineSnapshot.last_seen_at;
    assert.equal(offlineSnapshot.engine_status.engine_id, status.engine_id);
    const offline = await first.scrape();
    assert.ok(
      offline.includes(
        `sbc_engine_last_received_timestamp_seconds{engine_id="${status.engine_id}"} ${Date.parse(receivedAt) / 1000}\n`,
      ),
    );
    assert.match(offline, /sbc_engine_connected\{engine_id="channel-engine"\} 0/);
    assert.match(offline, /sbc_engine_last_received_timestamp_seconds/);
    assert.doesNotMatch(
      offline,
      /sbc_engine_calls_|sbc_engine_registered_users|sbc_engine_uptime_seconds|sbc_engine_info|sbc_engine_route_snapshot_version/,
    );
    await send({
      ...status,
      boot_id: 'new-boot',
      uptime_seconds: 0,
      metrics: { calls_active: 0, calls_peak: 0, calls_total: 0, registered_users: 0 },
    });
    assert.match(await first.scrape(), /sbc_engine_calls_total\{engine_id="channel-engine"\} 0/);
    assert.doesNotMatch(await first.scrape(), /sbc_engine_route_snapshot_version/);
    await send(status);
    assert.doesNotMatch(await first.scrape(), /sbc_engine_calls_total/);
    const closed = waitForFrame(first.engine, 'close');
    first.engine.close();
    await closed;
    assert.match(await first.scrape(), /sbc_engine_connected\{engine_id="channel-engine"\} 0/);
    const next = await connectFakeEngine(t, channel);
    assert.doesNotMatch(await next.scrape(), /sbc_engine_uptime_seconds/);
    next.engine.send(JSON.stringify({ type: 'engine_status', engine_status: current }));
    await next.flush();
    assert.equal(await next.scrape(), text);
  },
);

test('concurrent engines retain snapshots, queued events and originating ACKs', { timeout: 10000 }, async (t) => {
  const { channel, applied, setApply } = loadChannel();
  const first = await connectFakeEngine(t, channel);
  let release!: () => void;
  const pending = new Promise<void>((resolve) => {
    release = resolve;
  });
  t.after(() => release());
  setApply(async () => pending);
  first.messages.length = 0;
  first.engine.send(JSON.stringify({ type: 'call_started', call_started: {} }));
  first.engine.send(JSON.stringify({ type: 'registration', registration: {} }));
  await first.flush();
  assert.deepEqual(applied, ['call_started']);

  const second = new WebSocket(first.engine.url);
  t.after(async () => {
    if (second.readyState !== WebSocket.CLOSED) {
      const closed = waitForFrame(second, 'close');
      second.close();
      await closed;
    }
  });
  const messages: Record<string, unknown>[] = [];
  second.on('message', (raw) => messages.push(JSON.parse(raw.toString())));
  const initial = waitForFrame(second, 'message');
  await waitForFrame(second, 'open');
  await initial;
  assert.deepEqual(messages, [
    { type: 'snapshot', routes_snapshot: { routes: [] }, users_snapshot: { users: [] }, seq: 2 },
  ]);
  messages.length = 0;

  const firstAck = waitForFrame(first.engine, 'message');
  release();
  await firstAck;
  await first.flush();
  assert.deepEqual(applied, ['call_started', 'registration']);
  assert.deepEqual(first.messages, [
    { type: 'ack', success: true },
    { type: 'ack', success: true },
  ]);
  assert.deepEqual(messages, []);
  first.messages.length = 0;
  setApply(async () => {});

  for (const [socket, received] of [
    [first.engine, first.messages],
    [second, messages],
  ] as const) {
    for (const type of ['call_started', 'call_updated', 'call_terminated', 'registration']) {
      const ack = waitForFrame(socket, 'message');
      socket.send(JSON.stringify({ type, [type]: {} }));
      await ack;
      assert.deepEqual(received, [{ type: 'ack', success: true }]);
      received.length = 0;
    }
  }
  assert.deepEqual(applied.slice(2), [
    'call_started',
    'call_updated',
    'call_terminated',
    'registration',
    'call_started',
    'call_updated',
    'call_terminated',
    'registration',
  ]);

  const snapshots = Promise.all([waitForFrame(first.engine, 'message'), waitForFrame(second, 'message')]);
  channel.broadcastSnapshot();
  await snapshots;
  assert.deepEqual(first.messages, messages);
  assert.deepEqual(messages, [
    { type: 'snapshot', routes_snapshot: { routes: [] }, users_snapshot: { users: [] }, seq: 3 },
  ]);
  first.messages.length = 0;

  const closed = waitForFrame(second, 'close');
  second.close();
  await closed;
  for (const type of ['call_updated', 'registration']) {
    const ack = waitForFrame(first.engine, 'message');
    first.engine.send(JSON.stringify({ type, [type]: {} }));
    await ack;
    assert.deepEqual(first.messages, [{ type: 'ack', success: true }]);
    first.messages.length = 0;
  }
  assert.deepEqual(applied.slice(-2), ['call_updated', 'registration']);
  const snapshot = waitForFrame(first.engine, 'message');
  channel.broadcastSnapshot();
  await snapshot;
  assert.deepEqual(first.messages, [
    { type: 'snapshot', routes_snapshot: { routes: [] }, users_snapshot: { users: [] }, seq: 4 },
  ]);
});

test(
  'real status endpoint returns an owned, sorted collection including offline engines',
  { timeout: 10000 },
  async (t) => {
    const { channel, store, advance } = loadChannel();
    const first = await connectFakeEngine(t, channel);
    assert.deepEqual(await first.endpoint(), { success: true, data: { engines: [] } });
    first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...status, state: 'invalid' } }));
    await first.flush();
    assert.deepEqual(await first.endpoint(), { success: true, data: { engines: [] } });
    const second = new WebSocket(first.engine.url);
    t.after(async () => {
      if (second.readyState !== WebSocket.CLOSED) {
        const closed = waitForFrame(second, 'close');
        second.close();
        await closed;
      }
    });
    const initial = waitForFrame(second, 'message');
    await waitForFrame(second, 'open');
    await initial;
    const metrics = { calls_active: 1, calls_peak: 2, calls_total: 3, registered_users: 4 };
    const later = { ...status, engine_id: 'engine-02', metrics };
    const earlier = { ...status, engine_id: 'engine-01', metrics };
    first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: later }));
    await first.flush();
    const pong = waitForFrame(second, 'pong');
    second.send(JSON.stringify({ type: 'engine_status', engine_status: earlier }));
    second.ping();
    await pong;
    const expected = {
      success: true,
      data: {
        engines: [earlier, later].map<EngineConnectivitySnapshot>((engine_status) => ({
          status: 'online',
          last_seen_at: '2026-12-29T10:00:00.000Z',
          engine_status,
        })),
      },
    };
    assert.deepEqual(await first.endpoint(), expected);
    const read = await first.endpoint();
    read.data.engines[0].engine_status.metrics.calls_total = 999;
    read.data.engines.pop();
    const snapshots = store.snapshots();
    snapshots[0].engine_status.metrics!.calls_total = 999;
    assert.deepEqual(await first.endpoint(), expected);
    const closed = waitForFrame(first.engine, 'close');
    first.engine.close();
    await closed;
    expected.data.engines[1].status = 'offline';
    assert.deepEqual(await first.endpoint(), expected);
    advance(10000);
    expected.data.engines[0].status = 'offline';
    assert.deepEqual(await first.endpoint(), expected);
    const secondClosed = waitForFrame(second, 'close');
    second.close();
    await secondClosed;
  },
);

test(
  'Prometheus keeps every engine series independent across timeout and disconnect',
  { timeout: 10000 },
  async (t) => {
    const { channel, advance, setTime } = loadChannel();
    const first = await connectFakeEngine(t, channel);
    const second = new WebSocket(first.engine.url);
    const initial = waitForFrame(second, 'message');
    await waitForFrame(second, 'open');
    await initial;
    try {
      const a = {
        ...status,
        engine_id: 'engine-01',
        route_snapshot_version: 11,
        metrics: { calls_active: 1, calls_peak: 3, calls_total: 7, registered_users: 2 },
      };
      const b = {
        ...status,
        engine_id: 'engine-02',
        route_snapshot_version: 22,
        metrics: { calls_active: 4, calls_peak: 6, calls_total: 13, registered_users: 5 },
      };
      first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: a }));
      await first.flush();
      advance(5000);
      setTime('2026-12-29T10:00:05Z');
      const pong = waitForFrame(second, 'pong');
      second.send(JSON.stringify({ type: 'engine_status', engine_status: b }));
      second.ping();
      await pong;
      const text = await first.scrape();
      for (const [value, timestamp] of [
        [a, 1798538400],
        [b, 1798538405],
      ] as const) {
        const labels = `{engine_id="${value.engine_id}"}`;
        for (const [name, count] of Object.entries({
          connected: 1,
          last_received_timestamp_seconds: timestamp,
          uptime_seconds: value.uptime_seconds,
          route_snapshot_version: value.route_snapshot_version,
          ...value.metrics,
        })) {
          assert.ok(text.includes(`sbc_engine_${name}${labels} ${count}\n`), text);
          assert.equal(text.split('\n').filter((line) => line.startsWith(`sbc_engine_${name}`)).length, 2);
          assert.equal(text.split('\n').filter((line) => line.startsWith(`# TYPE sbc_engine_${name} `)).length, 1);
        }
        assert.ok(text.includes(`sbc_engine_info{engine_id="${value.engine_id}",version="2"} 1\n`));
      }
      assert.deepEqual(await Promise.all([first.scrape(), first.scrape()]), [text, text]);
      advance(5000);
      const expired = await first.scrape();
      assert.match(expired, /sbc_engine_connected\{engine_id="engine-01"\} 0/);
      assert.match(expired, /sbc_engine_connected\{engine_id="engine-02"\} 1/);
      assert.match(expired, /sbc_engine_last_received_timestamp_seconds\{engine_id="engine-01"\} 1798538400/);
      assert.doesNotMatch(
        expired,
        /sbc_engine_(?:calls_\w+|registered_users|uptime_seconds|info|route_snapshot_version)\{engine_id="engine-01"/,
      );
      assert.match(expired, /sbc_engine_calls_total\{engine_id="engine-02"\} 13/);
      first.engine.send(JSON.stringify({ type: 'engine_status', engine_status: a }));
      await first.flush();
      const closed = waitForFrame(second, 'close');
      second.close();
      await closed;
      const disconnected = await first.scrape();
      assert.match(disconnected, /sbc_engine_connected\{engine_id="engine-01"\} 1/);
      assert.match(disconnected, /sbc_engine_connected\{engine_id="engine-02"\} 0/);
      assert.match(disconnected, /sbc_engine_calls_total\{engine_id="engine-01"\} 7/);
      assert.doesNotMatch(
        disconnected,
        /sbc_engine_(?:calls_\w+|registered_users|uptime_seconds|info|route_snapshot_version)\{engine_id="engine-02"/,
      );
      assert.match(disconnected, /sbc_engine_last_received_timestamp_seconds\{engine_id="engine-02"\} 1798538405/);
    } finally {
      if (second.readyState !== WebSocket.CLOSED) {
        const closed = waitForFrame(second, 'close');
        second.close();
        await closed;
      }
    }
  },
);
