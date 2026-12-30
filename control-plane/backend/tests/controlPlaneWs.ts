import assert from 'node:assert/strict';
import { test } from 'node:test';
import { engineStatusEnvelopeSchema, engineStatusSchema } from '../src/types/controlPlaneWs';
import type { EngineStatus } from '../src/types/controlPlaneWs';

const payload = {
  engine_id: 'engine-01',
  boot_id: 'process-01',
  version: '2',
  uptime_seconds: 1234,
  state: 'ready',
  route_snapshot_version: 42,
} satisfies EngineStatus;
const valid = (engine_status: unknown): boolean =>
  engineStatusEnvelopeSchema.safeParse({ type: 'engine_status', engine_status }).success;

test('engine status accepts startup states, version 2, and numeric route version', () => {
  for (const state of ['starting', 'ready']) {
    for (const route_snapshot_version of [-1, 0, 42]) {
      const status = { ...payload, state, route_snapshot_version };
      assert.ok(valid(status));
      assert.deepEqual(
        engineStatusEnvelopeSchema.parse({ type: 'engine_status', engine_status: status }).engine_status,
        status,
      );
    }
  }
});

test('engine status accepts an omitted or undefined route version', () => {
  const status: EngineStatus = { ...payload };
  delete status.route_snapshot_version;
  assert.ok(valid(status));
  assert.deepEqual(
    engineStatusEnvelopeSchema.parse({ type: 'engine_status', engine_status: status }).engine_status,
    status,
  );
  assert.ok(valid({ ...status, route_snapshot_version: undefined }));
});

test('engine status rejects invalid and missing required fields', () => {
  for (const [key, values] of Object.entries({
    engine_id: ['', null, 1, true, [], {}],
    boot_id: ['', null, 1, true, [], {}],
    version: [2, '1', '', null, true],
    uptime_seconds: [-1, 1.5, null, '1234', true, NaN, Infinity, -Infinity],
    state: ['stopping', '', null, 1, true],
    route_snapshot_version: [null, 1.5, '42', true, NaN, Infinity, -Infinity],
  })) {
    for (const value of values) assert.equal(valid({ ...payload, [key]: value }), false, key);
  }
  for (const key of Object.keys(payload).filter((key) => key !== 'route_snapshot_version')) {
    const status: Record<string, unknown> = { ...payload };
    delete status[key];
    assert.equal(valid(status), false, key);
  }
  assert.equal(engineStatusEnvelopeSchema.safeParse({ type: 'engine_status' }).success, false);
  assert.equal(engineStatusEnvelopeSchema.safeParse({ type: 'registration', engine_status: payload }).success, false);
  assert.equal(
    engineStatusEnvelopeSchema.safeParse({ type: 'engine_status', engine_status: payload, call_started: {} }).success,
    false,
  );
});

test('engine status accepts zero uptime without coercing or trimming IDs', () => {
  const status = { ...payload, engine_id: ' engine-01 ', uptime_seconds: 0 };
  assert.deepEqual(engineStatusSchema.parse(status), status);
});

test('engine status rejects malformed payloads and envelopes', () => {
  for (const value of [undefined, null, true, 42, 'status', [], {}]) {
    assert.equal(engineStatusSchema.safeParse(value).success, false);
    assert.equal(engineStatusEnvelopeSchema.safeParse(value).success, false);
    assert.equal(valid(value), false);
  }
  assert.equal(valid({ ...payload, extra: true }), false);
  assert.equal(engineStatusEnvelopeSchema.safeParse({ engine_status: payload }).success, false);
});

test('engine status accepts omitted, populated, and zero business metrics', () => {
  assert.ok(valid(payload));
  for (const metrics of [
    { calls_active: 3, calls_peak: 7, calls_total: 12, registered_users: 5 },
    { calls_active: 0, calls_peak: 0, calls_total: 0, registered_users: 0 },
  ]) {
    const status = { ...payload, metrics };
    assert.deepEqual(engineStatusSchema.parse(status), status);
    assert.ok(valid(status));
  }
});

test('engine status rejects incomplete, invalid, and unknown business metrics', () => {
  const metrics = { calls_active: 3, calls_peak: 7, calls_total: 12, registered_users: 5 };
  for (const key of Object.keys(metrics)) {
    const incomplete: Record<string, unknown> = { ...metrics };
    delete incomplete[key];
    assert.equal(valid({ ...payload, metrics: incomplete }), false, key);
    for (const value of [undefined, null, -1, 1.5, '3', true, [], {}, NaN, Infinity, -Infinity]) {
      assert.equal(valid({ ...payload, metrics: { ...metrics, [key]: value } }), false, key);
    }
  }
  for (const value of [null, true, 1, 'metrics', [], {}, { ...metrics, extra: 0 }, { ...metrics, calls_peak: 2 }]) {
    assert.equal(valid({ ...payload, metrics: value }), false);
  }
});
