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
    const unavailable = isError || !data || data.status === "unknown";
    const online = !unavailable && data.status === "online";
    const label = online ? "Online" : "Offline";
    const appearance = online
        ? {
              dot: "bg-emerald-500",
              text: "text-emerald-700 dark:text-emerald-400",
          }
        : { dot: "bg-red-500", text: "text-red-700 dark:text-red-400" };
    const reportedSeconds = data?.engine_status?.uptime_seconds;
    const live =
        !unavailable &&
        data.status === "online" &&
        reportedSeconds !== undefined;
    const bootId = data?.engine_status?.boot_id;
    const [tick, setTick] = useState({
        snapshot: fulfilledTimeStamp,
        elapsed: 0,
    });

    useEffect(() => {
        const startedAt = performance.now();
        setTick({ snapshot: fulfilledTimeStamp, elapsed: 0 });
        if (!live) return;

        const timer = window.setInterval(() => {
            setTick({
                snapshot: fulfilledTimeStamp,
                elapsed: Math.floor((performance.now() - startedAt) / 1000),
            });
        }, 1000);
        return () => window.clearInterval(timer);
    }, [fulfilledTimeStamp, live, reportedSeconds, bootId]);

    const seconds =
        reportedSeconds === undefined
            ? undefined
            : reportedSeconds +
              (live && tick.snapshot === fulfilledTimeStamp ? tick.elapsed : 0);
    const uptime =
        seconds === undefined
            ? null
            : [
                  [Math.floor(seconds / 86400), "d"],
                  [Math.floor((seconds % 86400) / 3600), "h"],
                  [Math.floor((seconds % 3600) / 60), "m"],
                  [seconds % 60, "s"],
              ]
                  .map(([value, unit]) => `${value}${unit}`)
                  .join(" ") || "0s";
    const uptimeLabel =
        isError || data?.status !== "online" ? "Last uptime" : "Uptime";

    const status = data?.engine_status;
    const stale = !!status && (unavailable || data?.status !== "online");
    return {
        status,
        stale,
        label,
        appearance,
        uptime,
        uptimeLabel,
        isError,
        error,
    };
}
