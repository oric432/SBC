import { WebSocket } from 'ws';
import { engineStatusSchema } from '../types/controlPlaneWs';
import type { EngineStatus } from '../types/controlPlaneWs';

export interface EngineStatusRecord {
  status: EngineStatus;
  received_at: string;
}

const copyStatus = (status: EngineStatus): EngineStatus => ({
  ...status,
  ...(status.metrics === undefined ? {} : { metrics: { ...status.metrics } }),
});

// Process-local state for a single backend instance. Socket references never leave the store.
export class EngineStatusStore {
  #records = new Map<string, { record: EngineStatusRecord; socket: WebSocket }>();

  #connectionManaged = false;
  #currentSocket: WebSocket | undefined;
  #heartbeatSocket: WebSocket | undefined;
  #lastSeenAt: string | null = null;
  #lastSeenMonotonic = 0;
  #latestStatus: EngineStatus | null = null;

  constructor(
    private readonly now: () => Date = () => new Date(),
    private readonly monotonicNow: () => number = () => performance.now(),
  ) {}

  connect(socket: WebSocket): void {
    this.#connectionManaged = true;
    this.#currentSocket = socket;
  }

  snapshot(): {
    status: 'unknown' | 'online' | 'offline';
    last_seen_at: string | null;
    engine_status: EngineStatus | null;
  } {
    return { ...this.connectivity(), engine_status: this.#latestStatus ? copyStatus(this.#latestStatus) : null };
  }

  isCurrent(socket: WebSocket): boolean {
    return this.#currentSocket === socket;
  }

  disconnect(socket: WebSocket): void {
    if (this.isCurrent(socket)) this.#currentSocket = undefined;
  }

  connectivity(): { status: 'unknown' | 'online' | 'offline'; last_seen_at: string | null } {
    if (this.#lastSeenAt === null) return { status: 'unknown', last_seen_at: null };
    const online =
      this.#currentSocket !== undefined &&
      this.#currentSocket === this.#heartbeatSocket &&
      this.#currentSocket.readyState === WebSocket.OPEN &&
      this.monotonicNow() - this.#lastSeenMonotonic < 10_000;
    return { status: online ? 'online' : 'offline', last_seen_at: this.#lastSeenAt };
  }

  // Arrival order defines latest, including reconnects and engine restarts with lower uptime.
  // Validate before touching the record or sampling the backend clock.
  set(payload: unknown, socket: WebSocket): void {
    if (this.#connectionManaged && !this.isCurrent(socket)) return;
    const status = engineStatusSchema.parse(payload);
    const record = { status: copyStatus(status), received_at: this.now().toISOString() };
    this.#records.set(status.engine_id, { record, socket });
    if (this.isCurrent(socket)) {
      this.#latestStatus = copyStatus(status);
      this.#heartbeatSocket = socket;
      this.#lastSeenAt = record.received_at;
      this.#lastSeenMonotonic = this.monotonicNow();
    }
  }

  get(engineId: string): EngineStatusRecord | undefined {
    const entry = this.#records.get(engineId);
    return entry ? { status: copyStatus(entry.record.status), received_at: entry.record.received_at } : undefined;
  }

  isOwnedBy(engineId: string, socket: WebSocket): boolean {
    return this.#records.get(engineId)?.socket === socket;
  }
}

export const engineStatusStore = new EngineStatusStore();
