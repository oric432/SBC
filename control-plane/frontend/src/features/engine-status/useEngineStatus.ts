import { useEffect, useState } from "react";
import { ENGINE_STATUS_POLL_INTERVAL_MS, useGetEngineStatusQuery } from "./api";
import type { EngineConnectivity, EnginePresentation } from "./types";

interface EngineUptimeBaseline {
  readonly bootId: string;
  readonly lastSeenAt: string;
  readonly online: boolean;
  readonly seconds: number;
  readonly startedAt: number;
}

export function updateEngineBaselines(
  previousBaselines: ReadonlyMap<string, EngineUptimeBaseline>,
  engines: readonly EngineConnectivity[],
  now: number,
): Map<string, EngineUptimeBaseline> {
  const baselines = new Map<string, EngineUptimeBaseline>();
  for (const engine of engines) {
    const status = engine.engine_status;
    const previous = previousBaselines.get(status.engine_id);
    const online = engine.status === "online";
    if (
      previous?.bootId === status.boot_id &&
      previous.lastSeenAt === engine.last_seen_at &&
      previous.online === online
    ) {
      baselines.set(status.engine_id, previous);
      continue;
    }
    const elapsed = previous?.online ? (now - previous.startedAt) / 1000 : 0;
    baselines.set(status.engine_id, {
      bootId: status.boot_id,
      lastSeenAt: engine.last_seen_at,
      online,
      seconds:
        online && previous?.bootId === status.boot_id
          ? Math.max(status.uptime_seconds, previous.seconds + elapsed)
          : status.uptime_seconds,
      startedAt: now,
    });
  }
  return baselines;
}

export function useEngineStatus() {
  const {
    data,
    isError: queryIsError,
    error: queryError,
    isFetching,
  } = useGetEngineStatusQuery(undefined, {
    pollingInterval: ENGINE_STATUS_POLL_INTERVAL_MS,
    refetchOnMountOrArgChange: true,
  });
  const [lastResult, setLastResult] = useState({
    isError: queryIsError,
    error: queryError,
  });

  useEffect(() => {
    if (!isFetching) {
      setLastResult({ isError: queryIsError, error: queryError });
    }
  }, [isFetching, queryIsError, queryError]);

  // Retries clear query errors before they finish, but cached data may still be online.
  const isError = isFetching ? lastResult.isError : queryIsError;
  const error = isFetching ? lastResult.error : queryError;
  return { data, isError, error, isLoading: !data && !isError };
}

export function useEngineStatusPresentation() {
  const { data, isError, error, isLoading } = useEngineStatus();
  const live =
    !isError && !!data?.engines.some((engine) => engine.status === "online");
  const [baselines, setBaselines] = useState({
    snapshot: undefined as typeof data,
    engines: new Map<string, EngineUptimeBaseline>(),
  });
  const [, setTick] = useState(0);
  const now = performance.now();

  if (baselines.snapshot !== data) {
    setBaselines({
      snapshot: data,
      engines: updateEngineBaselines(
        baselines.engines,
        data?.engines ?? [],
        now,
      ),
    });
  }

  useEffect(() => {
    if (!live) return;
    const timer = window.setInterval(() => setTick((tick) => tick + 1), 1000);
    return () => window.clearInterval(timer);
  }, [live]);

  const engines: EnginePresentation[] = [...(data?.engines ?? [])]
    .sort((a, b) =>
      a.engine_status.engine_id < b.engine_status.engine_id
        ? -1
        : a.engine_status.engine_id > b.engine_status.engine_id
          ? 1
          : 0,
    )
    .map((engine): EnginePresentation => {
      const status = engine.engine_status;
      const online = !isError && engine.status === "online";
      const baseline = baselines.engines.get(status.engine_id);
      const seconds =
        online && baseline
          ? Math.floor(baseline.seconds + (now - baseline.startedAt) / 1000)
          : status.uptime_seconds;
      const uptime = [
        [Math.floor(seconds / 86400), "d"],
        [Math.floor((seconds % 86400) / 3600), "h"],
        [Math.floor((seconds % 3600) / 60), "m"],
        [seconds % 60, "s"],
      ]
        .map(([value, unit]) => `${value}${unit}`)
        .join(" ");
      return {
        status,
        stale: !online,
        label: isError
          ? "Status unavailable"
          : engine.status === "online"
            ? "Online"
            : "Offline",
        appearance: online
          ? {
              dot: "bg-emerald-500",
              text: "text-emerald-700 dark:text-emerald-400",
            }
          : { dot: "bg-red-500", text: "text-red-700 dark:text-red-400" },
        uptime,
        uptimeLabel: online ? "Uptime" : "Last uptime",
      };
    });
  return { engines, isError, error, isLoading };
}
