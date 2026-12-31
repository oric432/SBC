import { Link } from "react-router-dom";
import { useEngineStatus } from "../useEngineStatus";
import { getApiErrorMessage } from "@/lib/api";

export function EngineConnectivityIndicator() {
  const { data, isError, error, isLoading } = useEngineStatus();
  const engines = data?.engines ?? [];
  const online = engines.filter((engine) => engine.status === "online").length;
  const offline = engines.length - online;
  const unavailable = isError || isLoading;
  const neutral = unavailable || engines.length === 0;
  const dot = neutral
    ? "bg-gray-400"
    : offline === 0
      ? "bg-emerald-500"
      : online === 0
        ? "bg-red-500"
        : "bg-amber-500";
  const green = "text-emerald-700 dark:text-emerald-400";
  const red = "text-red-700 dark:text-red-400";
  const onlineText = neutral
    ? "text-muted-foreground"
    : online > 0
      ? green
      : red;
  const offlineText = neutral
    ? "text-muted-foreground"
    : offline > 0
      ? red
      : green;

  return (
    <Link
      to="/engine-details"
      aria-label="Engine connectivity"
      title={isError ? getApiErrorMessage(error) : undefined}
      className="focus-visible:outline-none focus-visible:ring-2 focus-visible:ring-ring focus-visible:ring-offset-2 flex shrink-0 flex-col gap-0.5 rounded-lg border border-border/70 bg-muted/30 px-3 py-1.5 text-xs sm:flex-row sm:items-center sm:gap-3 sm:rounded-full"
    >
      <div
        role="status"
        className="flex items-center gap-2 whitespace-nowrap font-medium"
      >
        <span aria-hidden="true" className={`h-2 w-2 rounded-full ${dot}`} />
        {unavailable ? (
          <span className="text-muted-foreground">Status unavailable</span>
        ) : engines.length === 0 ? (
          <span className="text-muted-foreground">No engines reported</span>
        ) : (
          <span>
            <span className={onlineText}>
              {online} {online === 1 ? "engine" : "engines"} online
            </span>
            <span className="text-muted-foreground"> · </span>
            <span className={offlineText}>
              {offline} {offline === 1 ? "engine" : "engines"} offline
            </span>
          </span>
        )}
      </div>
    </Link>
  );
}
