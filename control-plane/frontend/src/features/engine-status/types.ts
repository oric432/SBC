// Mirrors backend EngineStatus and EngineStatusStore.snapshot(); no code generation.
export interface EngineStatus {
    engine_id: string;
    boot_id: string;
    version: "2";
    uptime_seconds: number;
    state: "starting" | "ready";
    route_snapshot_version?: number;
}

export interface EngineConnectivity {
    status: "unknown" | "online" | "offline";
    last_seen_at: string | null;
    engine_status: EngineStatus | null;
}
