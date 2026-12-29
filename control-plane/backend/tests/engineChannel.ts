import assert from 'node:assert/strict';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { test } from 'node:test';
import { WebSocket } from 'ws';
import { loadChannel, status } from './helpers/engineChannel';

test('status bypasses pending database events and never receives an ACK', { timeout: 5000 }, async (t) => {
  const { channel, store, applied, errors, setTime, setApply } = loadChannel();
  const storeSet = t.mock.method(store, 'set');
  const server = createServer();
  channel.attachEngineChannel(server);
  server.listen(0, '127.0.0.1');
  t.after(() => server.close());
  await once(server, 'listening');
  const address = server.address();
  assert.ok(address && typeof address !== 'string');
  const engine = new WebSocket(`ws://127.0.0.1:${address.port}${channel.ENGINE_WS_PATH}`);
  t.after(() => engine.terminate());
  const messages: unknown[] = [];
  engine.on('message', (raw) => messages.push(JSON.parse(raw.toString())));
  await once(engine, 'open');
  // Ping/pong is a wire-order barrier: all preceding inbound messages have been handled.
  const flush = async () => {
    const pong = once(engine, 'pong');
    engine.ping();
    await pong;
  };
  await flush();
  messages.length = 0;

  let release!: () => void;
  const pending = new Promise<void>((resolve) => { release = resolve; });
  t.after(() => release());
  setApply(async () => pending);
  engine.send(JSON.stringify({ type: 'call_started', call_started: {} }));
  engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  await flush();
  assert.deepEqual(applied, ['call_started']);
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

  const ack = once(engine, 'message');
  release();
  await ack;
  assert.deepEqual(messages, [{ type: 'ack', success: true }]);
  messages.length = 0;
  setApply(async (type) => { if (type === 'call_updated' || type === 'registration') throw new Error('DB failed'); });
  for (const type of ['call_updated', 'call_terminated', 'registration']) {
    const response = once(engine, 'message');
    engine.send(JSON.stringify({ type, [type]: {} }));
    await response;
  }
  assert.deepEqual(applied, ['call_started', 'call_updated', 'call_terminated', 'registration']);
  assert.deepEqual(messages, [
    { type: 'ack', success: false }, { type: 'ack', success: true }, { type: 'ack', success: false },
  ]);
  setApply(async () => {});
  const registrationAck = once(engine, 'message');
  engine.send(JSON.stringify({ type: 'registration', registration: {} }));
  await registrationAck;
  assert.deepEqual(messages.at(-1), { type: 'ack', success: true });
});
