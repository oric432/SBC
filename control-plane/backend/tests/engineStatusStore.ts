import assert from 'node:assert/strict';
import { test } from 'node:test';
import { WebSocket } from 'ws';
import type { EngineStatus } from '../src/types/controlPlaneWs';
import { EngineStatusStore } from '../src/ws/engineStatusStore';

const payload: EngineStatus = {
  engine_id: 'engine-01',
  boot_id: 'boot-01',
  version: '2',
  uptime_seconds: 1234,
  state: 'ready',
  route_snapshot_version: 42,
};
// Only socket identity is used by the store; no network connections are needed.
const socket = (): WebSocket => Object.create(WebSocket.prototype);

test('status is initially absent and has no socket owner', () => {
  const store = new EngineStatusStore();
  assert.equal(store.get(payload.engine_id), undefined);
  assert.equal(store.isOwnedBy(payload.engine_id, socket()), false);
});

test('insertion stores the payload and injected backend receive time without exposing the socket', () => {
  const store = new EngineStatusStore(() => new Date('2026-12-29T10:00:00Z'));
  const owner = socket();
  store.set(payload, owner);
  assert.deepEqual(store.get(payload.engine_id), { status: payload, received_at: '2026-12-29T10:00:00.000Z' });
  assert.equal(store.isOwnedBy(payload.engine_id, owner), true);
  assert.equal(store.isOwnedBy(payload.engine_id, socket()), false);
});

test('latest arrival replaces payload, timestamp, and socket owner even after an engine restart', () => {
  let time = new Date('2026-12-29T10:00:00Z');
  const store = new EngineStatusStore(() => time);
  const previousOwner = socket();
  const nextOwner = socket();
  store.set(payload, previousOwner);
  time = new Date('2026-12-29T10:00:05Z');
  const initial = { ...payload };
  delete initial.route_snapshot_version;
  const restarted: EngineStatus = { ...initial, boot_id: 'boot-02', uptime_seconds: 0, state: 'starting' };
  store.set(restarted, nextOwner);
  assert.deepEqual(store.get(payload.engine_id), { status: restarted, received_at: time.toISOString() });
  assert.equal(store.isOwnedBy(payload.engine_id, previousOwner), false);
  assert.equal(store.isOwnedBy(payload.engine_id, nextOwner), true);
});

test('engine identities retain independent records and owners', () => {
  const store = new EngineStatusStore();
  const first = socket();
  const second = socket();
  store.set(payload, first);
  const original = store.get(payload.engine_id);
  const other = { ...payload, engine_id: 'engine-02' };
  store.set(other, second);
  store.set({ ...other, uptime_seconds: 2000 }, second);
  assert.deepEqual(store.get(payload.engine_id), original);
  assert.equal(store.get(other.engine_id)?.status.uptime_seconds, 2000);
  assert.equal(store.isOwnedBy(payload.engine_id, first), true);
  assert.equal(store.isOwnedBy(other.engine_id, second), true);
  assert.equal(store.isOwnedBy(other.engine_id, first), false);
});

test('invalid arrivals preserve the previous record and owner without sampling the clock', () => {
  let clockCalls = 0;
  const store = new EngineStatusStore(() => {
    clockCalls++;
    return new Date('2026-12-29T10:00:00Z');
  });
  const owner = socket();
  store.set(payload, owner);
  const original = store.get(payload.engine_id);
  assert.throws(() => store.set({ ...payload, state: 'invalid' }, socket()));
  assert.deepEqual(store.get(payload.engine_id), original);
  assert.equal(store.isOwnedBy(payload.engine_id, owner), true);
  assert.equal(clockCalls, 1);
});

test('mutating input or read results cannot change the authoritative record', () => {
  const store = new EngineStatusStore();
  const input = { ...payload };
  store.set(input, socket());
  input.state = 'starting';
  const result = store.get(payload.engine_id)!;
  result.status.state = 'starting';
  result.received_at = 'changed';
  assert.deepEqual(store.get(payload.engine_id)?.status, payload);
  assert.notEqual(store.get(payload.engine_id)?.received_at, 'changed');
});

test('connectivity uses monotonic age, current socket ownership, and process-local state', () => {
  let elapsed = 0;
  let wall = new Date('2026-12-29T10:00:00Z');
  const store = new EngineStatusStore(
    () => wall,
    () => elapsed,
  );
  const first = socket();
  Object.defineProperty(first, 'readyState', { value: WebSocket.OPEN });
  const next = socket();
  Object.defineProperty(next, 'readyState', { value: WebSocket.OPEN });
  assert.deepEqual(store.connectivity(), { status: 'unknown', last_seen_at: null });
  store.connect(first);
  store.disconnect(first);
  assert.equal(store.connectivity().status, 'unknown');
  store.connect(first);
  store.set(payload, first);
  const online = store.connectivity();
  assert.equal(online.status, 'online');
  elapsed = 9_999;
  wall = new Date('2020-01-01T00:00:00Z');
  assert.equal(store.connectivity().status, 'online');
  assert.throws(() => store.set({ ...payload, state: 'invalid' }, first));
  assert.deepEqual(store.connectivity(), online);
  elapsed = 10_000;
  assert.equal(store.connectivity().status, 'offline');
  store.set(payload, first);
  store.disconnect(first);
  assert.equal(store.connectivity().status, 'offline');
  store.connect(next);
  assert.equal(store.connectivity().status, 'offline');
  store.set(payload, next);
  const reconnected = store.connectivity();
  assert.equal(reconnected.status, 'online');
  store.disconnect(first);
  store.set({ ...payload, uptime_seconds: 999 }, first);
  assert.deepEqual(store.connectivity(), reconnected);
  assert.equal(store.get(payload.engine_id)?.status.uptime_seconds, payload.uptime_seconds);
  assert.deepEqual(new EngineStatusStore().connectivity(), { status: 'unknown', last_seen_at: null });
});

test('REST snapshot retains copied heartbeat details across offline and invalid arrivals', () => {
  const store = new EngineStatusStore();
  const owner = socket();
  Object.defineProperty(owner, 'readyState', { value: WebSocket.OPEN });
  assert.deepEqual(store.snapshot(), { status: 'unknown', last_seen_at: null, engine_status: null });
  store.connect(owner);
  store.set(payload, owner);
  assert.deepEqual(store.snapshot().engine_status, payload);
  const snapshot = store.snapshot();
  snapshot.engine_status!.state = 'starting';
  assert.equal(store.snapshot().engine_status!.state, 'ready');
  store.disconnect(owner);
  assert.equal(store.snapshot().status, 'offline');
  assert.deepEqual(store.snapshot().engine_status, payload);
  const next = socket();
  Object.defineProperty(next, 'readyState', { value: WebSocket.OPEN });
  store.connect(next);
  assert.equal(store.snapshot().status, 'offline');
  assert.throws(() => store.set({ ...payload, state: 'invalid' }, next));
  assert.deepEqual(store.snapshot().engine_status, payload);
  store.set({ ...payload, state: 'starting', uptime_seconds: 0 }, next);
  assert.equal(store.snapshot().status, 'online');
  assert.equal(store.snapshot().engine_status!.state, 'starting');
});

test('business metrics are preserved with independent input, record, and REST snapshot ownership', () => {
  const store = new EngineStatusStore();
  const owner = socket();
  store.connect(owner);
  const metrics = { calls_active: 3, calls_peak: 7, calls_total: 12, registered_users: 5 };
  const expected = { ...payload, metrics: { ...metrics } };
  const input = { ...payload, metrics };
  store.set(input, owner);
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
  assert.deepEqual(store.snapshot().engine_status, expected);
  input.metrics.calls_active = 0;
  const record = store.get(payload.engine_id)!;
  record.status.metrics!.calls_peak = 0;
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
  assert.deepEqual(store.snapshot().engine_status, expected);
  const snapshot = store.snapshot();
  snapshot.engine_status!.metrics!.calls_total = 0;
  snapshot.engine_status!.metrics!.registered_users = 0;
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
  assert.deepEqual(store.snapshot().engine_status, expected);
});
