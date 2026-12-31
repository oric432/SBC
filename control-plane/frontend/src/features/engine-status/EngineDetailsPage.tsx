import { useState } from "react";
import { AlertTriangle, Activity } from "lucide-react";
import { getApiErrorMessage } from "@/lib/api";
import { useEngineStatusPresentation } from "./useEngineStatus";
import { EngineSection } from "./components/EngineSection";
import { EngineIdFilter } from "./components/EngineIdFilter";

export function EngineDetailsPage() {
  const { engines, isError, error, isLoading } = useEngineStatusPresentation();
  const [engineIdFilter, setEngineIdFilter] = useState("");
  const query = engineIdFilter.trim().toLowerCase();
  const filteredEngines = engines.filter((engine) =>
    engine.status.engine_id.toLowerCase().includes(query),
  );
  return (
    <div className="space-y-6">
      <div className="grid grid-cols-[auto_minmax(0,1fr)_auto] items-center gap-x-3 gap-y-6">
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
          <EngineIdFilter value={engineIdFilter} onChange={setEngineIdFilter} />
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
        filteredEngines.length === 0 && (
          <p className="text-sm text-muted-foreground">
            No engines match this engine ID.
          </p>
        )}
      {!isError &&
        filteredEngines.map((engine) => (
          <EngineSection key={engine.status.engine_id} engine={engine} />
        ))}
    </div>
  );
}
