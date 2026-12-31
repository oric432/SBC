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
// No network connections are needed to model an open socket.
const socket = (): WebSocket => {
  const owner: WebSocket = Object.create(WebSocket.prototype);
  Object.defineProperty(owner, 'readyState', { value: WebSocket.OPEN, configurable: true });
  return owner;
};

test('status is initially absent and has no socket owner', () => {
  const store = new EngineStatusStore();
  assert.equal(store.get(payload.engine_id), undefined);
  const snapshot = store.snapshot(payload.engine_id);
  assert.equal(snapshot.status, 'unknown');
  if (snapshot.status === 'unknown') {
    const missing: null = snapshot.engine_status;
    assert.equal(missing, null);
  }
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
  assert.deepEqual(store.connectivity(payload.engine_id), { status: 'unknown', last_seen_at: null });
  store.connect(first);
  store.disconnect(first);
  assert.equal(store.connectivity(payload.engine_id).status, 'unknown');
  store.connect(first);
  store.set(payload, first);
  const online = store.connectivity(payload.engine_id);
  assert.equal(online.status, 'online');
  elapsed = 9_999;
  wall = new Date('2020-01-01T00:00:00Z');
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  assert.throws(() => store.set({ ...payload, state: 'invalid' }, first));
  assert.deepEqual(store.connectivity(payload.engine_id), online);
  elapsed = 10_000;
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  store.set(payload, first);
  store.disconnect(first);
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  store.connect(next);
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  store.set(payload, next);
  const reconnected = store.connectivity(payload.engine_id);
  assert.equal(reconnected.status, 'online');
  store.disconnect(first);
  store.set({ ...payload, uptime_seconds: 999 }, first);
  assert.deepEqual(store.connectivity(payload.engine_id), reconnected);
  assert.equal(store.get(payload.engine_id)?.status.uptime_seconds, payload.uptime_seconds);
  assert.deepEqual(new EngineStatusStore().connectivity(payload.engine_id), { status: 'unknown', last_seen_at: null });
});

test('REST snapshot retains copied heartbeat details across offline and invalid arrivals', () => {
  const store = new EngineStatusStore();
  const owner = socket();
  Object.defineProperty(owner, 'readyState', { value: WebSocket.OPEN });
  assert.deepEqual(store.snapshot(payload.engine_id), { status: 'unknown', last_seen_at: null, engine_status: null });
  store.connect(owner);
  store.set(payload, owner);
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, payload);
  const snapshot = store.snapshot(payload.engine_id);
  snapshot.engine_status!.state = 'starting';
  assert.equal(store.snapshot(payload.engine_id).engine_status!.state, 'ready');
  store.disconnect(owner);
  assert.equal(store.snapshot(payload.engine_id).status, 'offline');
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, payload);
  const next = socket();
  Object.defineProperty(next, 'readyState', { value: WebSocket.OPEN });
  store.connect(next);
  assert.equal(store.snapshot(payload.engine_id).status, 'offline');
  assert.throws(() => store.set({ ...payload, state: 'invalid' }, next));
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, payload);
  store.set({ ...payload, state: 'starting', uptime_seconds: 0 }, next);
  assert.equal(store.snapshot(payload.engine_id).status, 'online');
  assert.equal(store.snapshot(payload.engine_id).engine_status!.state, 'starting');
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
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, expected);
  input.metrics.calls_active = 0;
  const record = store.get(payload.engine_id)!;
  record.status.metrics!.calls_peak = 0;
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, expected);
  const snapshot = store.snapshot(payload.engine_id);
  snapshot.engine_status!.metrics!.calls_total = 0;
  snapshot.engine_status!.metrics!.registered_users = 0;
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, expected);
});

test('engines have independent heartbeat ages, expiry, disconnect and retained offline records', () => {
  let elapsed = 0;
  let wall = new Date('2026-12-29T10:00:00Z');
  const store = new EngineStatusStore(
    () => wall,
    () => elapsed,
  );
  const first = socket();
  const second = socket();
  const other = { ...payload, engine_id: 'engine-02' };
  store.connect(first);
  store.set(payload, first);
  const original = store.get(payload.engine_id);
  elapsed = 5000;
  wall = new Date('2026-12-29T10:00:05Z');
  store.connect(second);
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  assert.equal(store.connectivity(other.engine_id).status, 'unknown');
  store.set(other, second);
  const otherRecord = store.get(other.engine_id);
  assert.deepEqual(store.snapshot(other.engine_id), {
    status: 'online',
    last_seen_at: wall.toISOString(),
    engine_status: other,
  });
  elapsed = 9999;
  wall = new Date('2020-01-01T00:00:00Z');
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  assert.equal(store.connectivity(other.engine_id).status, 'online');
  elapsed = 10000;
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  assert.equal(store.connectivity(other.engine_id).status, 'online');
  assert.deepEqual(store.get(payload.engine_id), original);
  store.set(payload, first);
  store.disconnect(second);
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  assert.equal(store.connectivity(other.engine_id).status, 'offline');
  assert.deepEqual(store.get(other.engine_id), otherRecord);
  assert.deepEqual(store.snapshot(other.engine_id).engine_status, other);
  store.set(other, second);
  assert.equal(store.connectivity(other.engine_id).status, 'offline');
  assert.deepEqual(store.get(other.engine_id), otherRecord);
  store.disconnect(first);
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  assert.deepEqual(new EngineStatusStore().snapshot(other.engine_id), {
    status: 'unknown',
    last_seen_at: null,
    engine_status: null,
  });
});

test('same-ID replacement ignores stale messages and closure without affecting another engine', () => {
  let elapsed = 0;
  let clockCalls = 0;
  const store = new EngineStatusStore(
    () => {
      clockCalls++;
      return new Date('2026-12-29T10:00:00Z');
    },
    () => elapsed,
  );
  const old = socket();
  const replacement = socket();
  const otherSocket = socket();
  const other = { ...payload, engine_id: 'engine-02' };
  store.connect(old);
  store.set(payload, old);
  store.connect(otherSocket);
  store.set(other, otherSocket);
  const otherSnapshot = store.snapshot(other.engine_id);
  store.connect(replacement);
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  const restarted = { ...payload, boot_id: 'boot-02', uptime_seconds: 0 };
  elapsed = 5000;
  store.set(restarted, replacement);
  const current = store.snapshot(payload.engine_id);
  assert.equal(store.isOwnedBy(payload.engine_id, replacement), true);
  assert.equal(store.isOwnedBy(payload.engine_id, old), false);
  store.set({ ...payload, uptime_seconds: 9999 }, old);
  store.set(other, old);
  store.set({ ...payload, engine_id: 'engine-03' }, old);
  assert.equal(store.get('engine-03'), undefined);
  assert.deepEqual(store.snapshot(payload.engine_id), current);
  assert.deepEqual(store.snapshot(other.engine_id), otherSnapshot);
  store.disconnect(old);
  assert.deepEqual(store.snapshot(payload.engine_id), current);
  elapsed = 10000;
  assert.equal(store.connectivity(payload.engine_id).status, 'online');
  assert.equal(store.connectivity(other.engine_id).status, 'offline');
  store.disconnect(replacement);
  store.set(payload, old);
  assert.equal(store.connectivity(payload.engine_id).status, 'offline');
  assert.deepEqual(store.get(payload.engine_id)?.status, restarted);
  assert.equal(clockCalls, 3);
});

test('first valid status binds identity and rejected statuses cannot change ownership or freshness', () => {
  let clockCalls = 0;
  let monotonicCalls = 0;
  const store = new EngineStatusStore(
    () => {
      clockCalls++;
      return new Date('2026-12-29T10:00:00Z');
    },
    () => {
      monotonicCalls++;
      return 0;
    },
  );
  const owner = socket();
  const otherSocket = socket();
  const other = { ...payload, engine_id: 'engine-02' };
  store.connect(owner);
  assert.throws(() => store.set({ ...other, state: 'invalid' }, owner));
  assert.equal(store.get(other.engine_id), undefined);
  store.set(payload, owner);
  store.set(other, otherSocket);
  const original = store.snapshot(payload.engine_id);
  const otherOriginal = store.snapshot(other.engine_id);
  const beforeRejected = monotonicCalls;
  for (const invalid of [null, {}, { ...payload, metrics: null }, { ...payload, uptime_seconds: -1 }]) {
    assert.throws(() => store.set(invalid, owner));
  }
  store.set(other, owner);
  store.set({ ...payload, engine_id: 'engine-03' }, owner);
  assert.equal(store.get('engine-03'), undefined);
  assert.equal(monotonicCalls, beforeRejected);
  assert.deepEqual(store.snapshot(payload.engine_id), original);
  assert.deepEqual(store.snapshot(other.engine_id), otherOriginal);
  assert.equal(store.isOwnedBy(other.engine_id, otherSocket), true);
  assert.equal(clockCalls, 2);
});

test('per-engine snapshots own nested metrics and report transport closure without removing records', () => {
  const store = new EngineStatusStore();
  const first = socket();
  const second = socket();
  const metrics = { calls_active: 1, calls_peak: 2, calls_total: 3, registered_users: 4 };
  const input = { ...payload, metrics };
  store.set(input, first);
  store.set({ ...input, engine_id: 'engine-02' }, second);
  const expected = { ...payload, metrics: { ...metrics } };
  input.metrics.calls_total = 100;
  const read = store.snapshot(payload.engine_id);
  read.engine_status!.metrics!.calls_peak = 100;
  read.engine_status!.engine_id = 'changed';
  read.last_seen_at = 'changed';
  assert.deepEqual(store.snapshot(payload.engine_id).engine_status, expected);
  assert.equal(store.snapshot('engine-02').engine_status!.metrics!.calls_peak, 2);
  Object.defineProperty(first, 'readyState', { value: WebSocket.CLOSED });
  assert.equal(store.snapshot(payload.engine_id).status, 'offline');
  assert.equal(store.snapshot('engine-02').status, 'online');
  assert.deepEqual(store.get(payload.engine_id)?.status, expected);
});

test('collection snapshots are sorted, retain offline engines and own all returned state', () => {
  const store = new EngineStatusStore();
  assert.deepEqual(store.snapshots(), []);
  const first = socket();
  const second = socket();
  const metrics = { calls_active: 1, calls_peak: 2, calls_total: 3, registered_users: 4 };
  store.set({ ...payload, engine_id: 'engine-02', metrics }, second);
  store.set({ ...payload, metrics }, first);
  store.disconnect(second);
  const expected = store.snapshots();
  for (const snapshot of expected) {
    const engineId: string = snapshot.engine_status.engine_id;
    const receivedAt: string = snapshot.last_seen_at;
    assert.ok(engineId);
    assert.equal(receivedAt, store.get(engineId)!.received_at);
  }
  assert.deepEqual(
    expected.map((record) => record.engine_status.engine_id),
    ['engine-01', 'engine-02'],
  );
  assert.deepEqual(
    expected.map((record) => record.status),
    ['online', 'offline'],
  );
  const read = store.snapshots();
  read[0].engine_status.metrics!.calls_total = 999;
  read[0].engine_status.engine_id = 'changed';
  read[1].last_seen_at = 'changed';
  read.reverse();
  read.pop();
  assert.deepEqual(store.snapshots(), expected);
});
