import { drizzle, type NodePgDatabase } from 'drizzle-orm/node-postgres';
import { Client } from 'pg';
import express from 'express';
import { once } from 'node:events';
import { createServer } from 'node:http';
import type { TestContext } from 'node:test';
import { WebSocket } from 'ws';
import { createRequire } from 'node:module';
import { EngineStatusStore } from '../../src/ws/engineStatusStore';
import type { EngineStatus } from '../../src/types/controlPlaneWs';
import type { SipRouteSnapshot } from '../../src/types/sipRoutes';
import type { SipUserSnapshot } from '../../src/types/sipRegistrar';

export const status: EngineStatus = {
  engine_id: 'channel-engine',
  boot_id: 'boot-01',
  version: '2',
  uptime_seconds: 10,
  state: 'ready',
};

// Default to stubbed handlers; an injected database exercises the real persistence controllers.
export const loadChannel = (database?: NodePgDatabase) => {
  const requireModule = createRequire(__filename);
  let routesSnapshot: unknown = { routes: [] };
  let usersSnapshot: unknown = { users: [] };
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
    '../../src/controllers/routesController': { getRouteSnapshot: async () => routesSnapshot },
    '../../src/controllers/sipUsersController': { getUsersSnapshot: async () => usersSnapshot },
    '../../src/utils/logger': { logger: { info: () => {}, error: (message: string) => errors.push(message) } },
    '../../src/ws/engineStatusStore': { EngineStatusStore, engineStatusStore: store },
  };
  for (const [path, exports] of Object.entries(stubs)) {
    const id = requireModule.resolve(path);
    requireModule.cache[id] = { id, filename: id, loaded: true, exports } as NodeModule;
  }
  if (database) {
    const id = requireModule.resolve('../../src/db/client');
    requireModule.cache[id] = { id, filename: id, loaded: true, exports: { db: database } } as NodeModule;
    for (const path of ['../../src/controllers/callsController', '../../src/controllers/registrationsController']) {
      delete requireModule.cache[requireModule.resolve(path)];
    }
  }
  delete requireModule.cache[requireModule.resolve('../../src/ws/engineChannel')];
  delete requireModule.cache[requireModule.resolve('../../src/routes/engineRouter')];
  delete requireModule.cache[requireModule.resolve('../../src/controllers/metricsController')];
  const channel = requireModule('../../src/ws/engineChannel') as typeof import('../../src/ws/engineChannel');
  return {
    channel,
    store,
    setSnapshots: (routes: SipRouteSnapshot, users: SipUserSnapshot) => {
      routesSnapshot = routes;
      usersSnapshot = users;
    },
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
  const requireModule = createRequire(__filename);
  const app = express();
  const router = (requireModule('../../src/routes/engineRouter') as typeof import('../../src/routes/engineRouter'))
    .default;
  app.use('/api/engine', router);
  app.get(
    '/metrics',
    (
      requireModule(
        '../../src/controllers/metricsController',
      ) as typeof import('../../src/controllers/metricsController')
    ).exposeMetrics,
  );
  const server = createServer(app);
  const connection: { engine?: WebSocket } = {};
  const peers: Awaited<ReturnType<typeof connectFakePeer>>[] = [];
  t.after(async () => {
    for (const peer of peers) await peer.close();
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
    connectPeer: async () => {
      const peer = await connectFakePeer(socket.url);
      peers.push(peer);
      return peer;
    },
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

export const connectFakePeer = async (url: string) => {
  const engine = new WebSocket(url);
  const messages: Record<string, unknown>[] = [];
  engine.on('message', (raw) => messages.push(JSON.parse(raw.toString())));
  const initial = waitForFrame(engine, 'message');
  await waitForFrame(engine, 'open');
  await initial;
  return {
    engine,
    messages,
    flush: async () => {
      const pong = waitForFrame(engine, 'pong');
      engine.ping();
      await pong;
    },
    close: async () => {
      if (engine.readyState === WebSocket.CLOSED) return;
      const closed = waitForFrame(engine, 'close');
      engine.close();
      await closed;
    },
  };
};

export const loadPersistentChannel = async (connectionString: string) => {
  const client = new Client({ connectionString, connectionTimeoutMillis: 2000 });
  await client.connect();
  try {
    await client.query(`
      CREATE TEMP TABLE calls (
        id serial PRIMARY KEY, sip_call_id text NOT NULL UNIQUE,
        caller text NOT NULL, callee text NOT NULL, route text, codec text,
        media_peer_call_id text, status text, started_at timestamptz NOT NULL,
        answered_at timestamptz, ended_at timestamptz, duration_seconds integer, failure_reason text
      );
      CREATE TEMP TABLE sip_registrations (
        id serial PRIMARY KEY, aor text NOT NULL, contact_uri text NOT NULL,
        source_address text NOT NULL, source_port integer NOT NULL, transport text NOT NULL,
        user_agent text, expires_at timestamptz NOT NULL, updated_at timestamptz NOT NULL DEFAULT now(),
        UNIQUE (aor, contact_uri)
      );
    `);
    return { ...loadChannel(drizzle(client)), client };
  } catch (error) {
    await client.end();
    throw error;
  }
};
