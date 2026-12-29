import { createRequire } from 'node:module';
import { EngineStatusStore } from '../../src/ws/engineStatusStore';
import type { EngineStatus } from '../../src/types/controlPlaneWs';

export const status: EngineStatus = {
  engine_id: 'channel-engine', boot_id: 'boot-01', version: '2', uptime_seconds: 10, state: 'ready',
};

// Replace database boundaries before loading the channel; no Postgres or env config is needed.
export const loadChannel = () => {
  const requireModule = createRequire(__filename);
  const applied: string[] = [];
  const errors: string[] = [];
  let time = new Date('2026-12-29T10:00:00Z');
  let apply: (type: string) => Promise<void> = async () => {};
  const store = new EngineStatusStore(() => time);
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
  const channel = requireModule('../../src/ws/engineChannel') as typeof import('../../src/ws/engineChannel');
  return {
    channel, store, applied, errors,
    setTime: (value: string) => { time = new Date(value); },
    setApply: (value: typeof apply) => { apply = value; },
  };
};
