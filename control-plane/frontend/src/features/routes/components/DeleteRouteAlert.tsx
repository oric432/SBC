import { AlertTriangle } from "lucide-react";
import { toast } from "sonner";

import {
  AlertDialog,
  AlertDialogAction,
  AlertDialogCancel,
  AlertDialogContent,
  AlertDialogDescription,
  AlertDialogFooter,
  AlertDialogHeader,
  AlertDialogTitle,
} from "@/components/ui/alert-dialog";
import { useDeleteRouteMutation } from "@/features/routes/api";
import type { RouteRule } from "@/features/routes/types";
import { getApiErrorMessage } from "@/lib/api";

interface DeleteRouteAlertProps {
  onOpenChange: (open: boolean) => void;
  route?: RouteRule;
}

export function DeleteRouteAlert({
  route,
  onOpenChange,
}: DeleteRouteAlertProps) {
  const [deleteRoute, { isLoading }] = useDeleteRouteMutation();

  const handleDelete = async (event: React.MouseEvent) => {
    event.preventDefault();
    if (!route) return;
    try {
      await deleteRoute(route.id).unwrap();
      toast.success(`Route ${route.id} deleted`);
      onOpenChange(false);
    } catch (error) {
      toast.error(getApiErrorMessage(error));
    }
  };

  return (
    <AlertDialog open={Boolean(route)} onOpenChange={onOpenChange}>
      <AlertDialogContent>
        <AlertDialogHeader>
          <div className="flex h-10 w-10 items-center justify-center rounded-full bg-destructive/10 text-destructive">
            <AlertTriangle className="h-5 w-5" />
          </div>
          <AlertDialogTitle>
            Delete route <span className="font-mono">{route?.id}</span>?
          </AlertDialogTitle>
          <AlertDialogDescription>
            This will permanently remove this route from the table. This action
            cannot be undone.
          </AlertDialogDescription>
        </AlertDialogHeader>
        <AlertDialogFooter>
          <AlertDialogCancel>Cancel</AlertDialogCancel>
          <AlertDialogAction onClick={handleDelete} disabled={isLoading}>
            Delete
          </AlertDialogAction>
        </AlertDialogFooter>
      </AlertDialogContent>
    </AlertDialog>
  );
}
