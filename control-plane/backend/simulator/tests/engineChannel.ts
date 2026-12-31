import assert from 'node:assert/strict';
import { test } from 'node:test';
import { connectFakeEngine, loadChannel, status, waitForFrame } from '../../tests/helpers/engineChannel';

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
      assert.deepEqual(store.snapshot().engine_status, extended);
      assert.equal(store.snapshot().last_seen_at, original!.received_at);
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
    assert.deepEqual(store.snapshot().engine_status, current);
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
