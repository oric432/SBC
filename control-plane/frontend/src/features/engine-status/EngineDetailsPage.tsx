import { useRef, useState } from "react";
import { Input } from "@/components/ui/input";
import { Button } from "@/components/ui/button";
import {
  AlertTriangle,
  Activity,
  Clock3,
  GitBranch,
  Filter,
  PhoneCall,
  Radio,
  Tag,
  TrendingUp,
  Users,
} from "lucide-react";
import { getApiErrorMessage } from "@/lib/api";
import { useEngineStatusPresentation } from "./useEngineStatus";

export function EngineDetailsPage() {
  const { engines, isError, error, isLoading } = useEngineStatusPresentation();
  const [engineIdFilter, setEngineIdFilter] = useState("");
  const [filterOpen, setFilterOpen] = useState(false);
  const filterButton = useRef<HTMLButtonElement>(null);
  const query = engineIdFilter.trim().toLowerCase();
  const filteredEngines = engines.filter((engine) =>
    engine.status.engine_id.toLowerCase().includes(query),
  );
  return (
    <div className="space-y-6">
      <div className="flex items-center gap-3">
        <Activity className="h-5 w-5 text-primary" aria-hidden="true" />
        <div className="min-w-0 flex-1">
          <h1 className="text-2xl font-semibold tracking-tight">
            Engine Details
          </h1>
          <p className="text-sm text-muted-foreground">
            Metrics and process information for all known engines. Updated every
            5 seconds.
          </p>
        </div>
        {!isLoading && !isError && engines.length > 0 && (
          <Button
            ref={filterButton}
            variant={query ? "secondary" : "ghost"}
            size="icon"
            className="shrink-0"
            aria-label="Filter by engine ID"
            aria-expanded={filterOpen}
            aria-controls="engine-id-filter-panel"
            title={
              query
                ? `Engine ID filter: ${engineIdFilter.trim()}`
                : "Filter by engine ID"
            }
            onClick={() => setFilterOpen((open) => !open)}
          >
            <Filter
              aria-hidden="true"
              className={query ? "text-primary" : undefined}
            />
          </Button>
        )}
      </div>
      {isError && (
        <div
          role="alert"
          className="flex h-32 flex-col items-center justify-center gap-2 rounded-md border border-dashed text-sm text-destructive"
        >
          <AlertTriangle className="h-5 w-5" />
          {getApiErrorMessage(error)}
        </div>
      )}
      {isLoading && <p role="status">Loading engine status…</p>}
      {!isLoading && !isError && engines.length === 0 && (
        <p className="rounded-lg border border-dashed p-6 text-muted-foreground">
          No engines have reported yet.
        </p>
      )}
      {!isLoading &&
        !isError &&
        engines.length > 0 &&
        (filterOpen || filteredEngines.length === 0) && (
          <div className="space-y-2">
            {filterOpen && (
              <div
                id="engine-id-filter-panel"
                className="flex items-center gap-2"
              >
                <Input
                  id="engine-id-filter"
                  aria-label="Filter by engine ID"
                  autoFocus
                  type="search"
                  placeholder="Search engine ID…"
                  value={engineIdFilter}
                  onChange={(event) => setEngineIdFilter(event.target.value)}
                  onKeyDown={(event) => {
                    if (event.key === "Escape") {
                      setFilterOpen(false);
                      filterButton.current?.focus();
                    }
                  }}
                  className="max-w-sm"
                />
                {engineIdFilter && (
                  <Button
                    variant="outline"
                    onClick={() => setEngineIdFilter("")}
                  >
                    Clear filter
                  </Button>
                )}
              </div>
            )}
            {filteredEngines.length === 0 && (
              <p className="text-sm text-muted-foreground">
                No engines match this engine ID.
              </p>
            )}
          </div>
        )}
      {!isError &&
        filteredEngines.map((engine) => (
          <EngineSection key={engine.status.engine_id} engine={engine} />
        ))}
    </div>
  );
}

function EngineSection({
  engine,
}: {
  engine: ReturnType<typeof useEngineStatusPresentation>["engines"][number];
}) {
  const { status, stale, label, appearance, uptime, uptimeLabel } = engine;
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
    <section
      aria-label={`Engine ${status.engine_id}`}
      className="space-y-6 rounded-lg border p-6"
    >
      <h2 className="text-xl font-semibold">{status.engine_id}</h2>
      {stale && (
        <p className="rounded-lg border border-amber-500/30 bg-amber-500/10 p-4 text-sm text-amber-800 dark:text-amber-300">
          Stale — last reported values
        </p>
      )}
      <section aria-label="Engine metric details" className="space-y-6">
        <dl className="grid gap-4 sm:grid-cols-2 xl:grid-cols-4">
          {metrics.map(({ name, value, icon: Icon }) => (
            <div
              key={name}
              className="rounded-lg border bg-card p-6 text-card-foreground"
            >
              <dt className="flex items-center justify-between gap-3 text-sm text-muted-foreground">
                {name}
                <Icon aria-hidden="true" className="h-4 w-4" />
              </dt>
              <dd className="mt-3 text-3xl font-semibold tracking-tight tabular-nums">
                {value ?? "Unavailable"}
              </dd>
            </div>
          ))}
        </dl>

        <section
          aria-label="Engine overview"
          className="border-t border-border/70 pt-6"
        >
          <h3 className="text-lg font-semibold tracking-tight">
            Engine overview
          </h3>
          <dl className="mt-5 grid gap-x-6 gap-y-6 sm:grid-cols-2 xl:grid-cols-4">
            <div className="border-l-2 border-border pl-4 py-1">
              <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                <Radio aria-hidden="true" className="h-4 w-4" />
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
                <Clock3 aria-hidden="true" className="h-4 w-4" />
                {uptimeLabel}
              </dt>
              <dd className="mt-2 text-2xl font-semibold tracking-tight tabular-nums">
                {uptime ?? "Unavailable"}
              </dd>
            </div>
            <div className="border-l-2 border-border pl-4 py-1">
              <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                <Tag aria-hidden="true" className="h-4 w-4" />
                Version
              </dt>
              <dd className="mt-2 text-2xl font-semibold tracking-tight">
                {status?.version ?? "Unavailable"}
              </dd>
            </div>
            <div className="border-l-2 border-border pl-4 py-1">
              <dt className="flex items-center gap-2 text-sm font-medium text-muted-foreground">
                <GitBranch aria-hidden="true" className="h-4 w-4" />
                Applied route version
              </dt>
              <dd className="mt-2 text-2xl font-semibold tracking-tight tabular-nums">
                {status?.route_snapshot_version ?? "Unavailable"}
              </dd>
            </div>
          </dl>
        </section>
      </section>
    </section>
  );
}
