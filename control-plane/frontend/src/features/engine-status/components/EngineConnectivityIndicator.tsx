import { useEffect, useState } from "react";
import { ENGINE_STATUS_POLL_INTERVAL_MS, useGetEngineStatusQuery } from "../api";
import { getApiErrorMessage } from "@/lib/api";

export function EngineConnectivityIndicator() {
    const { data, isError, error, fulfilledTimeStamp } = useGetEngineStatusQuery(undefined, {
        pollingInterval: ENGINE_STATUS_POLL_INTERVAL_MS,
        refetchOnMountOrArgChange: true,
    });
    const unavailable = isError || !data || data.status === "unknown";
    const label = unavailable
        ? "Status unavailable"
        : data.status === "offline"
          ? "Engine offline"
          : data.engine_status?.state === "starting"
            ? "Engine starting"
            : data.engine_status?.state === "ready"
              ? "Engine online"
              : "Status unavailable";
    const appearance =
        label === "Engine online"
            ? { dot: "bg-emerald-500", text: "text-emerald-700 dark:text-emerald-400" }
            : label === "Engine starting"
              ? { dot: "bg-amber-500", text: "text-amber-700 dark:text-amber-400" }
              : label === "Engine offline"
                ? { dot: "bg-red-500", text: "text-red-700 dark:text-red-400" }
                : { dot: "bg-slate-400", text: "text-muted-foreground" };
    const reportedSeconds = data?.engine_status?.uptime_seconds;
    const live = !unavailable && data.status === "online" && reportedSeconds !== undefined;
    const bootId = data?.engine_status?.boot_id;
    const [tick, setTick] = useState({ snapshot: fulfilledTimeStamp, elapsed: 0 });

    useEffect(() => {
        const startedAt = performance.now();
        setTick({ snapshot: fulfilledTimeStamp, elapsed: 0 });
        if (!live) return;

        const timer = window.setInterval(() => {
            setTick({ snapshot: fulfilledTimeStamp, elapsed: Math.floor((performance.now() - startedAt) / 1000) });
        }, 1000);
        return () => window.clearInterval(timer);
    }, [fulfilledTimeStamp, live, reportedSeconds, bootId]);

    const seconds =
        reportedSeconds === undefined
            ? undefined
            : reportedSeconds + (live && tick.snapshot === fulfilledTimeStamp ? tick.elapsed : 0);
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
    const uptimeLabel = isError || data?.status !== "online" ? "Last uptime" : "Uptime";

    return (
        <section
            aria-label="Engine connectivity"
            title={isError ? getApiErrorMessage(error) : undefined}
            className="flex shrink-0 flex-col gap-0.5 rounded-lg border border-border/70 bg-muted/30 px-3 py-1.5 text-xs sm:flex-row sm:items-center sm:gap-3 sm:rounded-full"
        >
            <div role="status" className={`flex items-center gap-2 whitespace-nowrap font-medium ${appearance.text}`}>
                <span aria-hidden="true" className={`h-2 w-2 rounded-full ${appearance.dot}`} />
                {label}
            </div>
            {uptime !== null && (
                <div className="whitespace-nowrap text-muted-foreground sm:border-l sm:border-border sm:pl-3">
                    {uptimeLabel} <span className="font-medium tabular-nums text-foreground/80">{uptime}</span>
                </div>
            )}
        </section>
    );
}
