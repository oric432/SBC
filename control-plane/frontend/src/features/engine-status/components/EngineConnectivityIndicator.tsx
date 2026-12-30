import { useEngineStatus } from "../useEngineStatus";
import { getApiErrorMessage } from "@/lib/api";

export function EngineConnectivityIndicator() {
    const { label, appearance, uptime, uptimeLabel, isError, error } = useEngineStatus();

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
