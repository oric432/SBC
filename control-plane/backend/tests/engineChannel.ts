import assert from 'node:assert/strict';
import { test } from 'node:test';
import { connectFakeEngine, loadChannel, status, waitForFrame } from './helpers/engineChannel';

test('status preserves call and registration ACKs over WebSocket', { timeout: 10000 }, async (t) => {
  const { channel, store, applied, errors, setTime, setApply } = loadChannel();
  const storeSet = t.mock.method(store, 'set');
  const { engine, messages, flush } = await connectFakeEngine(t, channel);
  assert.deepEqual(messages, [{ type: 'snapshot', routes_snapshot: { routes: [] }, users_snapshot: { users: [] }, seq: 1 }]);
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
  ]) engine.send(JSON.stringify(invalid));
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
    const pending = new Promise<void>((resolve) => { release = resolve; });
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
  setApply(async (type) => { if (type === 'call_terminated' || type === 'registration') throw new Error('DB failed'); });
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
