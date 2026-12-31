import {
    AlertTriangle,
    Activity,
    Clock3,
    GitBranch,
    PhoneCall,
    Radio,
    Tag,
    TrendingUp,
    Users,
} from "lucide-react";
import { getApiErrorMessage } from "@/lib/api";
import { useEngineStatus } from "./useEngineStatus";

export function EngineDetailsPage() {
    const {
        status,
        stale,
        label,
        appearance,
        uptime,
        uptimeLabel,
        isError,
        error,
    } = useEngineStatus();
    const metrics = [
        {
            name: "Active calls",
            value: status?.metrics?.calls_active,
            icon: PhoneCall,
        },
        {
            name: "Peak calls",
            value: status?.metrics?.calls_peak,
            icon: TrendingUp,
        },
        {
            name: "Total calls",
            value: status?.metrics?.calls_total,
            icon: PhoneCall,
        },
        {
            name: "Registered users",
            value: status?.metrics?.registered_users,
            icon: Users,
        },
    ];

    return (
        <div className="space-y-6">
            <div className="flex items-center gap-3">
                <div className="flex h-10 w-10 shrink-0 items-center justify-center rounded-lg bg-primary/10 text-primary">
                    <Activity className="h-5 w-5" />
                </div>
                <div>
                    <h1 className="text-2xl font-semibold tracking-tight">
                        Engine Details
                    </h1>
                    <p className="text-sm text-muted-foreground">
                        Live engine metrics and process information. Updated
                        every 5 seconds.
                    </p>
                </div>
            </div>

            {isError ? (
                <div
                    role="alert"
                    className="flex h-32 flex-col items-center justify-center gap-2 rounded-md border border-dashed text-sm text-destructive"
                >
                    <AlertTriangle className="h-5 w-5" />
                    {getApiErrorMessage(error)}
                </div>
            ) : (
                <>
                    {stale && (
                        <div
                            role="alert"
                            className="rounded-lg border border-amber-500/30 bg-amber-500/10 p-4 text-sm text-amber-800 dark:text-amber-300"
                        >
                            <p className="font-medium">
                                Stale — last reported values
                            </p>
                        </div>
                    )}

                    <section
                        aria-label="Engine metric details"
                        className="space-y-6"
                    >
                        <dl className="grid gap-4 sm:grid-cols-2 xl:grid-cols-4">
                            {metrics.map(({ name, value, icon: Icon }) => (
                                <div
                                    key={name}
                                    className="rounded-lg border bg-card p-6 text-card-foreground"
                                >
                                    <dt className="flex items-center justify-between gap-3 text-sm text-muted-foreground">
                                        {name}
                                        <Icon
                                            aria-hidden="true"
                                            className="h-4 w-4"
                                        />
                                    </dt>
                                    <dd className="mt-3 text-3xl font-semibold tracking-tight tabular-nums">
                                        {value ?? "Unavailable"}
                                    </dd>
                                </div>
                            ))}
                        </dl>

                        <section
                            aria-labelledby="engine-information"
                            className="border-t border-border/70 pt-6"
                        >
                            <h2
                                id="engine-information"
                                className="text-lg font-semibold tracking-tight"
                            >
                                Engine overview
                            </h2>
                            <dl className="mt-5 grid gap-x-6 gap-y-6 sm:grid-cols-2 xl:grid-cols-4">
                                <div className="border-l-2 border-border pl-4 py-1">
                                    <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                                        <Radio
                                            aria-hidden="true"
                                            className="h-4 w-4"
                                        />
                                        Connectivity
                                    </dt>
                                    <dd
                                        role="status"
                                        className={`mt-2 flex items-center gap-2 text-2xl font-semibold tracking-tight ${appearance.text}`}
                                    >
                                        <span
                                            aria-hidden="true"
                                            className={`h-2 w-2 rounded-full ${appearance.dot}`}
                                        />
                                        {label}
                                    </dd>
                                </div>
                                <div className="border-l-2 border-border pl-4 py-1">
                                    <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                                        <Clock3
                                            aria-hidden="true"
                                            className="h-4 w-4"
                                        />
                                        {uptimeLabel}
                                    </dt>
                                    <dd className="mt-2 text-2xl font-semibold tracking-tight tabular-nums">
                                        {uptime ?? "Unavailable"}
                                    </dd>
                                </div>
                                <div className="border-l-2 border-border pl-4 py-1">
                                    <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                                        <Tag
                                            aria-hidden="true"
                                            className="h-4 w-4"
                                        />
                                        Version
                                    </dt>
                                    <dd className="mt-2 text-2xl font-semibold tracking-tight">
                                        {status?.version ?? "Unavailable"}
                                    </dd>
                                </div>
                                <div className="border-l-2 border-border pl-4 py-1">
                                    <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                                        <GitBranch
                                            aria-hidden="true"
                                            className="h-4 w-4"
                                        />
                                        Applied route version
                                    </dt>
                                    <dd className="mt-2 text-2xl font-semibold tracking-tight tabular-nums">
                                        {status?.route_snapshot_version ??
                                            "Unavailable"}
                                    </dd>
                                </div>
                            </dl>
                        </section>
                    </section>
                </>
            )}
        </div>
    );
}
