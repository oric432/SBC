// Mirrors backend EngineStatus and EngineStatusStore.snapshots(); no code generation.
export interface EngineBusinessMetrics {
  calls_active: number;
  calls_peak: number;
  calls_total: number;
  registered_users: number;
}

export interface EngineStatus {
  engine_id: string;
  boot_id: string;
  version: "2";
  uptime_seconds: number;
  state: "starting" | "ready";
  route_snapshot_version?: number;
  metrics?: EngineBusinessMetrics;
}

export interface EngineConnectivity {
  status: "online" | "offline";
  last_seen_at: string;
  engine_status: EngineStatus;
}

export interface EngineStatusCollection {
  engines: EngineConnectivity[];
}
