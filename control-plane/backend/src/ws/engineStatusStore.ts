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
  #records = new Map<string, { record: EngineStatusRecord; receivedMonotonic: number; socket: WebSocket }>();
  #identities = new WeakMap<WebSocket, string>();
  #disconnected = new WeakSet<WebSocket>();
  #latestEngineId: string | undefined;

  constructor(
    private readonly now: () => Date = () => new Date(),
    private readonly monotonicNow: () => number = () => performance.now(),
  ) {}

  connect(socket: WebSocket): void {
    // Identity is unknown until the first valid heartbeat.
    this.#disconnected.delete(socket);
  }

  snapshot(engineId = this.#latestEngineId): {
    status: 'unknown' | 'online' | 'offline';
    last_seen_at: string | null;
    engine_status: EngineStatus | null;
  } {
    const entry = engineId === undefined ? undefined : this.#records.get(engineId);
    return { ...this.connectivity(engineId), engine_status: entry ? copyStatus(entry.record.status) : null };
  }

  snapshots() {
    return [...this.#records.keys()].sort().map((engineId) => this.snapshot(engineId));
  }

  disconnect(socket: WebSocket): void {
    this.#disconnected.add(socket);
  }

  connectivity(engineId = this.#latestEngineId): {
    status: 'unknown' | 'online' | 'offline';
    last_seen_at: string | null;
  } {
    const entry = engineId === undefined ? undefined : this.#records.get(engineId);
    if (!entry) return { status: 'unknown', last_seen_at: null };
    const online =
      !this.#disconnected.has(entry.socket) &&
      entry.socket.readyState === WebSocket.OPEN &&
      this.monotonicNow() - entry.receivedMonotonic < 10_000;
    return { status: online ? 'online' : 'offline', last_seen_at: entry.record.received_at };
  }

  set(payload: unknown, socket: WebSocket): void {
    const status = engineStatusSchema.parse(payload);
    if (this.#disconnected.has(socket)) return;
    const identity = this.#identities.get(socket);
    if (identity !== undefined && (identity !== status.engine_id || !this.isOwnedBy(identity, socket))) return;
    const record = { status: copyStatus(status), received_at: this.now().toISOString() };
    const receivedMonotonic = this.monotonicNow();
    this.#identities.set(socket, status.engine_id);
    this.#records.set(status.engine_id, { record, receivedMonotonic, socket });
    this.#latestEngineId = status.engine_id;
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
