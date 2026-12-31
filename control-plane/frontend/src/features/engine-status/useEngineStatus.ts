import { useEffect, useState } from "react";
import { ENGINE_STATUS_POLL_INTERVAL_MS, useGetEngineStatusQuery } from "./api";

export function useEngineStatus() {
  const {
    data,
    isError: queryIsError,
    error: queryError,
    isFetching,
    fulfilledTimeStamp,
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
  const live =
    !isError && !!data?.engines.some((engine) => engine.status === "online");
  const [tick, setTick] = useState({
    snapshot: data,
    receivedAt: fulfilledTimeStamp,
    elapsed: 0,
  });

  useEffect(() => {
    const startedAt = performance.now();
    setTick({ snapshot: data, receivedAt: fulfilledTimeStamp, elapsed: 0 });
    if (!live) return;
    const timer = window.setInterval(() => {
      setTick({
        snapshot: data,
        receivedAt: fulfilledTimeStamp,
        elapsed: Math.floor((performance.now() - startedAt) / 1000),
      });
    }, 1000);
    return () => window.clearInterval(timer);
  }, [data, fulfilledTimeStamp, live]);

  const engines = [...(data?.engines ?? [])]
    .sort((a, b) =>
      a.engine_status.engine_id < b.engine_status.engine_id
        ? -1
        : a.engine_status.engine_id > b.engine_status.engine_id
          ? 1
          : 0,
    )
    .map((engine) => {
      const status = engine.engine_status;
      const online = !isError && engine.status === "online";
      // A new collection or boot identity cannot inherit elapsed time from the previous snapshot.
      const seconds =
        status.uptime_seconds +
        (online &&
        tick.snapshot === data &&
        tick.receivedAt === fulfilledTimeStamp
          ? tick.elapsed
          : 0);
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
  return { engines, isError, error, isLoading: !data && !isError };
}
