import express from 'express';
import { once } from 'node:events';
import { createServer } from 'node:http';
import type { TestContext } from 'node:test';
import { WebSocket } from 'ws';
import { createRequire } from 'node:module';
import { EngineStatusStore } from '../../src/ws/engineStatusStore';
import type { EngineStatus } from '../../src/types/controlPlaneWs';

export const status: EngineStatus = {
  engine_id: 'channel-engine',
  boot_id: 'boot-01',
  version: '2',
  uptime_seconds: 10,
  state: 'ready',
};

// Replace database boundaries before loading the channel; no Postgres or env config is needed.
export const loadChannel = () => {
  const requireModule = createRequire(__filename);
  const applied: string[] = [];
  const errors: string[] = [];
  let time = new Date('2026-12-29T10:00:00Z');
  let apply: (type: string) => Promise<void> = async () => {};
  let monotonic = 0;
  const store = new EngineStatusStore(
    () => time,
    () => monotonic,
  );
  const handler = (type: string) => async () => {
    applied.push(type);
    await apply(type);
  };
  const stubs: Record<string, unknown> = {
    '../../src/controllers/callsController': {
      applyCallStarted: handler('call_started'),
      applyCallUpdated: handler('call_updated'),
      applyCallTerminated: handler('call_terminated'),
    },
    '../../src/controllers/registrationsController': { applyRegistrationEvent: handler('registration') },
    '../../src/controllers/routesController': { getRouteSnapshot: async () => ({ routes: [] }) },
    '../../src/controllers/sipUsersController': { getUsersSnapshot: async () => ({ users: [] }) },
    '../../src/utils/logger': { logger: { info: () => {}, error: (message: string) => errors.push(message) } },
    '../../src/ws/engineStatusStore': { EngineStatusStore, engineStatusStore: store },
  };
  for (const [path, exports] of Object.entries(stubs)) {
    const id = requireModule.resolve(path);
    requireModule.cache[id] = { id, filename: id, loaded: true, exports } as NodeModule;
  }
  delete requireModule.cache[requireModule.resolve('../../src/ws/engineChannel')];
  delete requireModule.cache[requireModule.resolve('../../src/routes/engineRouter')];
  delete requireModule.cache[requireModule.resolve('../../src/controllers/metricsController')];
  const channel = requireModule('../../src/ws/engineChannel') as typeof import('../../src/ws/engineChannel');
  return {
    channel,
    store,
    applied,
    errors,
    advance: (milliseconds: number) => {
      monotonic += milliseconds;
    },
    setTime: (value: string) => {
      time = new Date(value);
    },
    setApply: (value: typeof apply) => {
      apply = value;
    },
  };
};

// Explicit deadlines turn missing frames or shutdown events into bounded test failures.
export const waitForFrame = (socket: WebSocket, event: 'message' | 'pong' | 'open' | 'close') =>
  once(socket, event, { signal: AbortSignal.timeout(2000) });

export const connectFakeEngine = async (t: TestContext, channel: ReturnType<typeof loadChannel>['channel']) => {
  const app = express();
  const router = (require('../../src/routes/engineRouter') as typeof import('../../src/routes/engineRouter')).default;
  app.use('/api/engine', router);
  app.get(
    '/metrics',
    (require('../../src/controllers/metricsController') as typeof import('../../src/controllers/metricsController'))
      .exposeMetrics,
  );
  const server = createServer(app);
  const connection: { engine?: WebSocket } = {};
  t.after(async () => {
    const { engine } = connection;
    try {
      if (engine && engine.readyState !== WebSocket.CLOSED) {
        const closed = waitForFrame(engine, 'close');
        if (engine.readyState === WebSocket.CONNECTING) engine.terminate();
        else engine.close();
        try {
          await closed;
        } catch (error) {
          engine.terminate();
          throw error;
        }
      }
    } finally {
      if (server.listening) {
        await new Promise<void>((resolve, reject) => server.close((error) => (error ? reject(error) : resolve())));
      }
    }
  });
  channel.attachEngineChannel(server);
  server.listen(0, '127.0.0.1');
  await once(server, 'listening', { signal: AbortSignal.timeout(2000) });
  const address = server.address();
  if (!address || typeof address === 'string') throw new Error('Expected a TCP test server');
  const socket = new WebSocket(`ws://127.0.0.1:${address.port}${channel.ENGINE_WS_PATH}`);
  connection.engine = socket;
  const messages: Record<string, unknown>[] = [];
  socket.on('message', (raw) => messages.push(JSON.parse(raw.toString())));
  const initialSnapshot = waitForFrame(socket, 'message');
  await waitForFrame(socket, 'open');
  await initialSnapshot;
  return {
    engine: socket,
    endpoint: async () => (await fetch(`http://127.0.0.1:${address.port}/api/engine/status`)).json(),
    scrape: async () => {
      const response = await fetch(`http://127.0.0.1:${address.port}/metrics`);
      if (!response.ok) throw new Error(`Metrics scrape failed: ${response.status}`);
      assertContentType(response.headers.get('content-type'));
      return response.text();
    },
    messages,
    // Pong is a wire-order barrier, not a delay: preceding inbound frames have been dispatched.
    flush: async () => {
      const pong = waitForFrame(socket, 'pong');
      socket.ping();
      await pong;
    },
  };
};

const assertContentType = (value: string | null) => {
  if (!value?.startsWith('text/plain;') || !value.includes('version=0.0.4'))
    throw new Error(`Invalid metrics content type: ${value}`);
};
