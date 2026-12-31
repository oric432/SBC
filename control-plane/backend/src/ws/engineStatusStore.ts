import { WebSocket } from 'ws';
import { engineStatusSchema } from '../types/controlPlaneWs';
import type { EngineStatus } from '../types/controlPlaneWs';

export interface EngineStatusRecord {
  status: EngineStatus;
  received_at: string;
}

export interface EngineConnectivity {
  status: 'online' | 'offline';
  last_seen_at: string;
}

export interface UnknownEngineConnectivity {
  status: 'unknown';
  last_seen_at: null;
}

export type EngineConnectivityLookup = EngineConnectivity | UnknownEngineConnectivity;

export interface EngineConnectivitySnapshot extends EngineConnectivity {
  engine_status: EngineStatus;
}

export interface UnknownEngineSnapshot extends UnknownEngineConnectivity {
  engine_status: null;
}

export type EngineSnapshotLookup = EngineConnectivitySnapshot | UnknownEngineSnapshot;

interface EngineStatusEntry {
  record: EngineStatusRecord;
  receivedMonotonic: number;
  socket: WebSocket;
}

const copyStatus = (status: EngineStatus): EngineStatus => ({
  ...status,
  ...(status.metrics === undefined ? {} : { metrics: { ...status.metrics } }),
});

// Process-local state for a single backend instance. Socket references never leave the store.
export class EngineStatusStore {
  #records = new Map<string, EngineStatusEntry>();
  #identities = new WeakMap<WebSocket, string>();
  #disconnected = new WeakSet<WebSocket>();

  constructor(
    private readonly now: () => Date = () => new Date(),
    private readonly monotonicNow: () => number = () => performance.now(),
  ) {}

  connect(socket: WebSocket): void {
    // Identity is unknown until the first valid heartbeat.
    this.#disconnected.delete(socket);
  }

  snapshot(engineId: string): EngineSnapshotLookup {
    const entry = this.#records.get(engineId);
    return entry ? this.snapshotEntry(entry) : { status: 'unknown', last_seen_at: null, engine_status: null };
  }

  snapshots(): EngineConnectivitySnapshot[] {
    return [...this.#records.entries()]
      .sort(([left], [right]) => (left < right ? -1 : left > right ? 1 : 0))
      .map(([, entry]) => this.snapshotEntry(entry));
  }

  private snapshotEntry(entry: EngineStatusEntry): EngineConnectivitySnapshot {
    return { ...this.entryConnectivity(entry), engine_status: copyStatus(entry.record.status) };
  }

  disconnect(socket: WebSocket): void {
    this.#disconnected.add(socket);
  }

  connectivity(engineId: string): EngineConnectivityLookup {
    const entry = this.#records.get(engineId);
    return entry ? this.entryConnectivity(entry) : { status: 'unknown', last_seen_at: null };
  }

  private entryConnectivity(entry: EngineStatusEntry): EngineConnectivity {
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
