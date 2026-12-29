import type { WebSocket } from 'ws';
import { engineStatusSchema } from '../types/controlPlaneWs';
import type { EngineStatus } from '../types/controlPlaneWs';

export interface EngineStatusRecord {
  status: EngineStatus;
  received_at: string;
}

// Process-local state for a single backend instance. Socket references never leave the store.
export class EngineStatusStore {
  #records = new Map<string, { record: EngineStatusRecord; socket: WebSocket }>();

  constructor(private readonly now: () => Date = () => new Date()) {}

  // Arrival order defines latest, including reconnects and engine restarts with lower uptime.
  // Validate before touching the record or sampling the backend clock.
  set(payload: unknown, socket: WebSocket): void {
    const status = engineStatusSchema.parse(payload);
    const record = { status, received_at: this.now().toISOString() };
    this.#records.set(status.engine_id, { record, socket });
  }

  get(engineId: string): EngineStatusRecord | undefined {
    const entry = this.#records.get(engineId);
    return entry ? { status: { ...entry.record.status }, received_at: entry.record.received_at } : undefined;
  }

  isOwnedBy(engineId: string, socket: WebSocket): boolean {
    return this.#records.get(engineId)?.socket === socket;
  }
}

export const engineStatusStore = new EngineStatusStore();
