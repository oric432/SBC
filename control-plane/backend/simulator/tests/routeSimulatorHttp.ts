import assert from 'node:assert/strict';
import { once } from 'node:events';
import test from 'node:test';

import { createSimulatorApp } from '../app';
import { loadRouteMatchVectors } from '../fixtures';

const { cases } = loadRouteMatchVectors();

test('simulator HTTP endpoint matches the shared vectors', async (t) => {
  const logs: string[] = [];
  const app = createSimulatorApp(false, (message) => logs.push(message));
  const server = app.listen(0, '127.0.0.1');
  t.after(() => server.close());

  try {
    await once(server, 'listening');
    const address = server.address();
    assert.ok(address && typeof address !== 'string');
    const endpoint = `http://127.0.0.1:${address.port}/api/b2bua/routes/simulate`;

    for (const { name, dialed_number, source, expected } of cases) {
      await t.test(name, async (t) => {
        logs.length = 0;
        try {
          const response = await fetch(endpoint, {
            method: 'POST',
            headers: { 'content-type': 'application/json' },
            body: JSON.stringify({ dialed_number, source }),
          });
          const result = await response.json();
          assert.equal(response.status, 200, JSON.stringify(result));
          assert.equal(result.success, true);
          assert.equal(result.data.action, expected.action);
          assert.equal(result.data.winner?.id ?? null, expected.rule_id);
        } catch (error) {
          t.diagnostic(logs.join('\n') || 'The simulator emitted no request logs.');
          throw error;
        }
      });
    }
  } finally {
    server.closeAllConnections();
  }
});
