import assert from 'node:assert/strict';
import test from 'node:test';

import type { SipRouteRule } from '../../src/types/sipRoutes';
import { loadRouteMatchVectors } from '../fixtures';
import { simulateRoute } from '../routeSimulator';

const vectors = loadRouteMatchVectors();

for (const { name, dialed_number, source, expected } of vectors.cases) {
  test(name, () => {
    const { action, winner } = simulateRoute(vectors.rules, dialed_number, source);
    assert.equal(action, expected.action);
    assert.equal(winner?.id ?? null, expected.rule_id);
  });
}

test('orders all matching candidates and reports rules shadowed throughout the table', () => {
  const result = simulateRoute(vectors.rules, '5551234', { address: '192.0.2.10', user: 'alice' });
  assert.deepEqual(result.candidates.map(({ id }) => id), ['source-user', 'source-narrow', 'source-network', 'source-any', 'default']);
  assert.deepEqual(result.shadowed_rule_ids.sort(), ['priority-high', 'same-action-z', 'tie-route'].sort());
});

const rule = (
  id: string,
  dest_pattern: string,
  source_cidr: string[] = [],
  priority = 0,
  source_user?: string,
): SipRouteRule => ({
  id, action: 'reject', priority, match: { dest_pattern, source_cidr, source_user }, targets: [], rewrite: {},
});

test('detects joint coverage across destination sets and IPv4 ranges', () => {
  const rules = [
    rule('broad', '_5X', ['192.0.2.9/24']),
    rule('low-first', '_5[0-4]', ['192.0.2.0/25']),
    rule('low-second', '_5[0-4]', ['192.0.2.128/25']),
    rule('high', '_5[5-9]', ['192.0.2.0/24']),
  ];
  assert.deepEqual(simulateRoute(rules, '53', { address: '192.0.2.129' }).shadowed_rule_ids, ['broad']);
  assert.deepEqual(simulateRoute(rules.filter(({ id }) => id !== 'low-second'), '53', {}).shadowed_rule_ids, []);
});

test('a wildcard can win on non-digit suffixes and a CIDR cannot cover an unrestricted source', () => {
  const rules = [
    rule('wildcard', '_5.'),
    rule('digits', '_5X.'),
    rule('any', '50'),
    rule('cidr', '50', ['0.0.0.0/0']),
  ];
  const result = simulateRoute(rules, '5*', { address: '::1' });
  assert.equal(result.winner?.id, 'wildcard');
  assert.deepEqual(result.shadowed_rule_ids, []);
});

test('uses the longest matching CIDR, equivalent digit sets, and UTF-8 rule ID order', () => {
  const rules = [
    rule('wide', '_Z', ['192.0.2.0/24'], 0, 'alice'),
    rule('\u{10000}', '_[1-9]', ['192.0.2.0/25', '192.0.2.0/24'], 1, 'alice'),
    rule('\uE000', '_[91-8]', ['192.0.2.0/25'], 1, 'alice'),
  ];
  const result = simulateRoute(rules, '1', { address: '192.0.2.1', user: 'alice' });
  assert.deepEqual(result.candidates.map(({ id }) => id), ['\uE000', '\u{10000}', 'wide']);
  assert.deepEqual(result.shadowed_rule_ids, ['\u{10000}']);
});
