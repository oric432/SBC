import assert from 'node:assert/strict';
import { test } from 'node:test';
import { connectFakeEngine, loadChannel, status } from '../../tests/helpers/engineChannel';

test('fake engine sends status over the backend channel without receiving an ACK', { timeout: 5000 }, async (t) => {
  const { channel, store } = loadChannel();
  const { engine, messages, flush } = await connectFakeEngine(t, channel);
  assert.equal(messages.length, 1);
  assert.equal(messages[0].type, 'snapshot');
  messages.length = 0;
  engine.send(JSON.stringify({ type: 'engine_status', engine_status: status }));
  engine.send(JSON.stringify({ type: 'engine_status', engine_status: { ...status, state: 'invalid' } }));
  await flush();
  assert.deepEqual(store.get(status.engine_id)?.status, status);
  assert.deepEqual(messages, []);
});
