import { AlertTriangle, Plus, Waypoints } from "lucide-react";
import { useCallback, useMemo, useState } from "react";

import { Button } from "@/components/ui/button";
import { Skeleton } from "@/components/ui/skeleton";
import {
  useGetRoutesQuery,
  useGetRouteWarningsQuery,
} from "@/features/routes/api";
import { DeleteRouteAlert } from "@/features/routes/components/DeleteRouteAlert";
import { RouteFormDialog } from "@/features/routes/components/RouteFormDialog";
import { RouteTable } from "@/features/routes/components/RouteTable";
import { RouteTestDialog } from "@/features/routes/components/RouteTestDialog";
import type { RouteRule } from "@/features/routes/types";
import { getApiErrorMessage } from "@/lib/api";

const emptyRoutes: RouteRule[] = [];

export function RoutesPage() {
  const { data, isLoading, isError, error } = useGetRoutesQuery();

  const [formOpen, setFormOpen] = useState(false);
  const [editingRoute, setEditingRoute] = useState<RouteRule | undefined>(
    undefined,
  );
  const [deletingRoute, setDeletingRoute] = useState<RouteRule | undefined>(
    undefined,
  );

  const routes = data?.routes ?? emptyRoutes;
  const warnings = useGetRouteWarningsQuery(data?.version ?? 0, {
    skip: !import.meta.env.DEV || isError || routes.length === 0,
    refetchOnMountOrArgChange: true,
  });
  const shadowedRuleIds = useMemo(() => {
    if (!warnings.isError && warnings.currentData?.version === data?.version) {
      return new Set(warnings.currentData?.shadowed_rule_ids);
    }
  }, [data?.version, warnings.currentData, warnings.isError]);

  const openCreateDialog = useCallback(() => {
    setEditingRoute(undefined);
    setFormOpen(true);
  }, []);

  const openEditDialog = useCallback((route: RouteRule) => {
    setEditingRoute(route);
    setFormOpen(true);
  }, []);

  const closeDeleteAlert = useCallback((open: boolean) => {
    if (!open) setDeletingRoute(undefined);
  }, []);

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-start justify-between gap-4">
        <div className="flex items-center gap-3">
          <div className="flex h-10 w-10 shrink-0 items-center justify-center rounded-lg bg-primary/10 text-primary">
            <Waypoints className="h-5 w-5" />
          </div>
          <div>
            <h1 className="text-2xl font-semibold tracking-tight">Routes</h1>
            <p className="text-sm text-muted-foreground">
              B2BUA route table used to send INVITEs to their destination.
            </p>
          </div>
        </div>
        <div className="flex flex-wrap gap-2">
          {import.meta.env.DEV && <RouteTestDialog />}
          <Button onClick={openCreateDialog}>
            <Plus className="mr-2 h-4 w-4" />
            Add route
          </Button>
        </div>
      </div>

      {!isLoading && !isError && (
        <div className="flex items-center gap-2 text-sm text-muted-foreground">
          <span className="font-mono tabular-nums text-foreground">
            {routes.length}
          </span>
          {routes.length === 1 ? "route configured" : "routes configured"}
        </div>
      )}

      {import.meta.env.DEV &&
        !isError &&
        routes.length > 0 &&
        !warnings.isFetching &&
        !shadowedRuleIds && (
          <div className="flex flex-wrap items-center gap-2 text-sm text-muted-foreground">
            <p role="status">
              {warnings.isError
                ? `Shadow warnings unavailable. ${getApiErrorMessage(warnings.error)}`
                : "Shadow warnings unavailable. The simulator returned a different route table version."}
            </p>
            <Button
              variant="outline"
              size="sm"
              onClick={() => warnings.refetch()}
            >
              Retry
            </Button>
          </div>
        )}

      {isLoading ? (
        <div className="space-y-2 rounded-md border p-2">
          <Skeleton className="h-8 w-full" />
          <Skeleton className="h-10 w-full" />
          <Skeleton className="h-10 w-full" />
          <Skeleton className="h-10 w-full" />
        </div>
      ) : isError ? (
        <div className="flex h-32 flex-col items-center justify-center gap-2 rounded-md border border-dashed text-sm text-destructive">
          <AlertTriangle className="h-5 w-5" />
          {getApiErrorMessage(error)}
        </div>
      ) : (
        <RouteTable
          routes={routes}
          shadowedRuleIds={shadowedRuleIds}
          onEdit={openEditDialog}
          onDelete={setDeletingRoute}
        />
      )}

      {formOpen && (
        <RouteFormDialog
          onOpenChange={setFormOpen}
          route={editingRoute}
          routes={routes}
        />
      )}
      <DeleteRouteAlert route={deletingRoute} onOpenChange={closeDeleteAlert} />
    </div>
  );
}
