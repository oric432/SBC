import {
  AlertTriangle,
  ArrowDown,
  ArrowUp,
  MoreHorizontal,
  Pencil,
  Route,
  Trash2,
} from "lucide-react";
import { memo, useMemo, useState } from "react";

import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import {
  DropdownMenu,
  DropdownMenuContent,
  DropdownMenuItem,
  DropdownMenuTrigger,
} from "@/components/ui/dropdown-menu";
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import {
  Tooltip,
  TooltipContent,
  TooltipProvider,
  TooltipTrigger,
} from "@/components/ui/tooltip";
import type { RouteRule } from "@/features/routes/types";

type SortDirection = "asc" | "desc";

interface RouteTableProps {
  routes: RouteRule[];
  shadowedRuleIds?: ReadonlySet<string>;
  onEdit: (route: RouteRule) => void;
  onDelete: (route: RouteRule) => void;
}

function RouteDetails({
  match,
  rewrite,
}: Pick<RouteRule, "match" | "rewrite">) {
  const details = [
    { label: "Source user", value: match.source_user },
    { label: "Source CIDRs", value: match.source_cidr.join(", ") },
    { label: "Strip prefix", value: rewrite.strip_prefix },
    { label: "Add prefix", value: rewrite.add_prefix },
  ].filter(({ value }) => value);

  if (details.length === 0) return null;

  return (
    <div className="mt-1 flex flex-wrap gap-1">
      {details.map(({ label, value }) => (
        <Badge
          key={label}
          variant="outline"
          className="inline-block min-w-0 max-w-full break-words font-sans font-normal"
        >
          {label}: <span className="font-mono">{value}</span>
        </Badge>
      ))}
    </div>
  );
}

export const RouteTable = memo(function RouteTable({
  routes,
  shadowedRuleIds,
  onEdit,
  onDelete,
}: RouteTableProps) {
  const [sortDirection, setSortDirection] = useState<SortDirection>("asc");

  const sortedRoutes = useMemo(
    () =>
      routes.toSorted((a, b) =>
        sortDirection === "asc"
          ? a.priority - b.priority
          : b.priority - a.priority,
      ),
    [routes, sortDirection],
  );

  const toggleSort = () =>
    setSortDirection((prev) => (prev === "asc" ? "desc" : "asc"));

  if (routes.length === 0) {
    return (
      <div className="flex h-40 flex-col items-center justify-center gap-2 rounded-md border border-dashed text-muted-foreground">
        <Route className="h-6 w-6" />
        <p className="text-sm">No routes yet. Add one to get started.</p>
      </div>
    );
  }

  const SortIcon = sortDirection === "asc" ? ArrowUp : ArrowDown;

  return (
    <TooltipProvider delayDuration={300}>
      <div className="overflow-hidden rounded-md border">
        <Table>
          <TableHeader>
            <TableRow className="hover:bg-transparent">
              <TableHead>
                <Button
                  variant="ghost"
                  size="sm"
                  className="-ml-3 h-8 px-3"
                  onClick={toggleSort}
                  aria-label={`Sort by priority ${sortDirection === "asc" ? "descending" : "ascending"}`}
                >
                  Priority
                  <SortIcon className="ml-2 h-4 w-4" />
                </Button>
              </TableHead>
              <TableHead>Rule ID</TableHead>
              <TableHead>Destination pattern</TableHead>
              <TableHead>Action</TableHead>
              <TableHead>Targets</TableHead>
              <TableHead>Max calls</TableHead>
              <TableHead className="w-10" />
            </TableRow>
          </TableHeader>
          <TableBody>
            {sortedRoutes.map((route) => (
              <TableRow key={route.id} className="group">
                <TableCell className="font-mono tabular-nums font-medium">
                  {route.priority}
                </TableCell>
                <TableCell>
                  <div className="flex flex-wrap items-center gap-2">
                    <span className="font-mono text-sm">{route.id}</span>
                    {shadowedRuleIds?.has(route.id) && (
                      <Badge
                        variant="outline"
                        className="gap-1 border-amber-500/50 text-amber-700 dark:text-amber-400"
                        title="This rule never wins for any matching number and source."
                      >
                        <AlertTriangle aria-hidden="true" className="h-3 w-3" />
                        Shadowed
                      </Badge>
                    )}
                  </div>
                </TableCell>
                <TableCell className="max-w-[220px] font-mono text-sm">
                  <Tooltip>
                    <TooltipTrigger asChild>
                      <span className="block truncate">
                        {route.match.dest_pattern}
                      </span>
                    </TooltipTrigger>
                    <TooltipContent className="font-mono">
                      {route.match.dest_pattern}
                    </TooltipContent>
                  </Tooltip>
                  <RouteDetails match={route.match} rewrite={route.rewrite} />
                </TableCell>
                <TableCell>
                  <Badge variant="secondary">{route.action}</Badge>
                </TableCell>
                <TableCell className="font-mono text-sm">
                  {route.targets.length === 0 ? (
                    "—"
                  ) : (
                    <ol className="space-y-1">
                      {route.targets.map((target, index) => (
                        <li key={index}>
                          {target.kind} {target.address}
                          {target.kind === "sip" && `:${target.port}`}
                          {target.codec && ` · ${target.codec}`}
                        </li>
                      ))}
                    </ol>
                  )}
                </TableCell>
                <TableCell className="tabular-nums">
                  {route.max_calls || "Unlimited"}
                </TableCell>
                <TableCell>
                  <DropdownMenu>
                    <DropdownMenuTrigger asChild>
                      <Button
                        variant="ghost"
                        size="icon"
                        className="h-8 w-8 opacity-0 transition-opacity focus-visible:opacity-100 group-hover:opacity-100 data-[state=open]:opacity-100"
                      >
                        <MoreHorizontal className="h-4 w-4" />
                        <span className="sr-only">Open menu</span>
                      </Button>
                    </DropdownMenuTrigger>
                    <DropdownMenuContent align="end">
                      <DropdownMenuItem onClick={() => onEdit(route)}>
                        <Pencil className="mr-2 h-4 w-4" />
                        Edit
                      </DropdownMenuItem>
                      <DropdownMenuItem
                        className="text-destructive focus:text-destructive"
                        onClick={() => onDelete(route)}
                      >
                        <Trash2 className="mr-2 h-4 w-4" />
                        Delete
                      </DropdownMenuItem>
                    </DropdownMenuContent>
                  </DropdownMenu>
                </TableCell>
              </TableRow>
            ))}
          </TableBody>
        </Table>
      </div>
    </TooltipProvider>
  );
});
