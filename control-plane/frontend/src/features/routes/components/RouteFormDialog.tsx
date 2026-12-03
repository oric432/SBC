import { zodResolver } from "@hookform/resolvers/zod";
import { useForm } from "react-hook-form";
import { toast } from "sonner";
import { v4 as uuid } from "uuid";
import { z } from "zod";

import { Button } from "@/components/ui/button";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
} from "@/components/ui/dialog";
import {
  Form,
  FormControl,
  FormDescription,
  FormField,
  FormItem,
  FormLabel,
  FormMessage,
} from "@/components/ui/form";
import { Input } from "@/components/ui/input";
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import {
  useCreateRouteMutation,
  useSwapRouteMutation,
  useUpdateRouteMutation,
} from "@/features/routes/api";
import { describeDialPattern } from "@/features/routes/dialPattern";
import { SUPPORTED_CODECS } from "@/features/routes/types";
import type { RouteRule } from "@/features/routes/types";
import { getApiErrorMessage } from "@/lib/api";

const minInt32 = -2147483648;
const maxInt32 = 2147483647;
const noCodec = "none";
const noSwap = "";

const routeFormSchema = z
  .object({
    priority: z
      .string()
      .regex(/^-?\d+$/, "Enter an integer")
      .refine(
        (value) => Number(value) >= minInt32 && Number(value) <= maxInt32,
        "Priority must fit in a signed 32-bit integer",
      ),
    destPattern: z.string().superRefine((value, ctx) => {
      const feedback = describeDialPattern(value);
      if ("error" in feedback) {
        ctx.addIssue({ code: "custom", message: feedback.error });
      }
    }),
    action: z.enum(["route", "reject"]),
    kind: z.enum(["sip", "registered"]),
    address: z.string(),
    port: z.string(),
    codec: z.enum([noCodec, ...SUPPORTED_CODECS]),
    swapId: z.string(),
  })
  .superRefine((values, ctx) => {
    if (values.action === "reject") return;
    if (!values.address) {
      ctx.addIssue({
        code: "custom",
        path: ["address"],
        message: "Target address is required",
      });
    }
    if (
      values.kind === "sip" &&
      (!/^\d+$/.test(values.port) ||
        Number(values.port) < 1 ||
        Number(values.port) > 65535)
    ) {
      ctx.addIssue({
        code: "custom",
        path: ["port"],
        message: "Enter a port from 1 to 65535",
      });
    }
  });

type RouteFormValues = z.infer<typeof routeFormSchema>;

interface RouteFormDialogProps {
  onOpenChange: (open: boolean) => void;
  route?: RouteRule;
  routes: RouteRule[];
}

export function RouteFormDialog({
  onOpenChange,
  route,
  routes,
}: RouteFormDialogProps) {
  const [createRoute] = useCreateRouteMutation();
  const [updateRoute] = useUpdateRouteMutation();
  const [swapRoute] = useSwapRouteMutation();
  const firstTarget = route?.targets[0];
  const nextPriority = routes.length
    ? Math.min(maxInt32, Math.max(...routes.map((rule) => rule.priority)) + 1)
    : 1;

  const form = useForm<RouteFormValues>({
    resolver: zodResolver(routeFormSchema),
    defaultValues: {
      priority: String(route?.priority ?? nextPriority),
      destPattern: route?.match.dest_pattern ?? "",
      action: route?.action ?? "route",
      kind: firstTarget?.kind ?? "sip",
      address: firstTarget?.address ?? "",
      port: String(firstTarget?.port ?? 5060),
      codec: firstTarget?.codec ?? noCodec,
      swapId: noSwap,
    },
  });
  const { isSubmitting } = form.formState;
  const [action, kind, priority, swapId] = form.watch([
    "action",
    "kind",
    "priority",
    "swapId",
  ]);
  const swapCandidates =
    route && Number(priority) !== route.priority
      ? routes.filter(
          (candidate) =>
            candidate.id !== route.id &&
            candidate.priority === Number(priority),
        )
      : [];

  const onSubmit = async (values: RouteFormValues) => {
    const targets: RouteRule["targets"] =
      values.action === "reject"
        ? []
        : [
            {
              ...firstTarget,
              kind: values.kind,
              address: values.address,
              port:
                values.kind === "sip"
                  ? Number(values.port)
                  : (firstTarget?.port ?? 0),
              ...(values.codec !== (firstTarget?.codec ?? noCodec)
                ? { codec: values.codec === noCodec ? null : values.codec }
                : {}),
            },
            ...(route?.targets.slice(1) ?? []),
          ];
    const rule: RouteRule = {
      id: route?.id ?? uuid(),
      priority: Number(values.priority),
      match: {
        source_cidr: [],
        ...route?.match,
        dest_pattern: values.destPattern,
      },
      action: values.action,
      targets,
      rewrite: route?.rewrite ?? {},
    };

    try {
      if (route && values.swapId !== noSwap) {
        if (
          !swapCandidates.some((candidate) => candidate.id === values.swapId)
        ) {
          form.setValue("swapId", noSwap);
          toast.error(
            "Selected swap rule no longer has this priority. Choose again or save.",
          );
          return;
        }
        const { id, match, action, targets, rewrite } = rule;
        await swapRoute({
          id,
          target_id: values.swapId,
          rule: { match, action, targets, rewrite },
        }).unwrap();
        toast.success("Priorities swapped");
      } else if (route) {
        await updateRoute(rule).unwrap();
        toast.success("Route updated");
      } else {
        await createRoute(rule).unwrap();
        toast.success("Route created");
      }
      onOpenChange(false);
    } catch (error) {
      toast.error(getApiErrorMessage(error));
    }
  };

  const textField = (name: "priority" | "address" | "port", label: string) => (
    <FormField
      control={form.control}
      name={name}
      render={({ field }) => (
        <FormItem>
          <FormLabel>{label}</FormLabel>
          <FormControl>
            <Input
              {...field}
              className="font-mono"
              onChange={(event) => {
                field.onChange(event);
                if (name === "priority") form.setValue("swapId", noSwap);
              }}
            />
          </FormControl>
          <FormMessage />
        </FormItem>
      )}
    />
  );

  return (
    <Dialog
      open
      onOpenChange={(open) => {
        if (!isSubmitting) onOpenChange(open);
      }}
    >
      <DialogContent className="max-h-[90vh] overflow-y-auto">
        <DialogHeader>
          <DialogTitle>{route ? "Edit route" : "Add route"}</DialogTitle>
          <DialogDescription>
            {route ? (
              <>
                Rule <span className="font-mono">{route.id}</span> ·{" "}
                {route.action}
              </>
            ) : (
              "Set the destination pattern and action."
            )}
          </DialogDescription>
        </DialogHeader>
        <Form {...form}>
          <form onSubmit={form.handleSubmit(onSubmit)} className="space-y-4">
            {textField("priority", "Priority")}
            <FormField
              control={form.control}
              name="destPattern"
              render={({ field }) => {
                const feedback = describeDialPattern(field.value);
                return (
                  <FormItem>
                    <FormLabel>Destination pattern</FormLabel>
                    <FormControl>
                      <Input
                        {...field}
                        className="font-mono"
                        onChange={(event) =>
                          form.setValue("destPattern", event.target.value, {
                            shouldDirty: true,
                            shouldValidate: true,
                          })
                        }
                      />
                    </FormControl>
                    <div aria-live="polite">
                      <FormDescription>
                        {"description" in feedback && feedback.description}
                      </FormDescription>
                      <FormMessage />
                    </div>
                  </FormItem>
                );
              }}
            />
            {!route && (
              <FormField
                control={form.control}
                name="action"
                render={({ field }) => (
                  <FormItem>
                    <FormLabel>Action</FormLabel>
                    <Select value={field.value} onValueChange={field.onChange}>
                      <FormControl>
                        <SelectTrigger>
                          <SelectValue />
                        </SelectTrigger>
                      </FormControl>
                      <SelectContent>
                        <SelectItem value="route">Route</SelectItem>
                        <SelectItem value="reject">Reject</SelectItem>
                      </SelectContent>
                    </Select>
                  </FormItem>
                )}
              />
            )}
            {action === "route" && (
              <fieldset className="space-y-4">
                <legend className="text-sm font-medium">First target</legend>
                {!route && (
                  <FormField
                    control={form.control}
                    name="kind"
                    render={({ field }) => (
                      <FormItem>
                        <FormLabel>Target kind</FormLabel>
                        <Select
                          value={field.value}
                          onValueChange={field.onChange}
                        >
                          <FormControl>
                            <SelectTrigger>
                              <SelectValue />
                            </SelectTrigger>
                          </FormControl>
                          <SelectContent>
                            <SelectItem value="sip">SIP</SelectItem>
                            <SelectItem value="registered">
                              Registered
                            </SelectItem>
                          </SelectContent>
                        </Select>
                      </FormItem>
                    )}
                  />
                )}
                {textField(
                  "address",
                  kind === "sip" ? "SIP address" : "Registered address",
                )}
                {kind === "sip" && textField("port", "SIP port")}
                <FormField
                  control={form.control}
                  name="codec"
                  render={({ field }) => (
                    <FormItem>
                      <FormLabel>Codec</FormLabel>
                      <Select
                        value={field.value}
                        onValueChange={field.onChange}
                      >
                        <FormControl>
                          <SelectTrigger>
                            <SelectValue />
                          </SelectTrigger>
                        </FormControl>
                        <SelectContent>
                          <SelectItem value={noCodec}>
                            No requirement
                          </SelectItem>
                          {SUPPORTED_CODECS.map((codec) => (
                            <SelectItem key={codec} value={codec}>
                              {codec}
                            </SelectItem>
                          ))}
                        </SelectContent>
                      </Select>
                    </FormItem>
                  )}
                />
              </fieldset>
            )}
            {swapCandidates.length > 0 && (
              <FormField
                control={form.control}
                name="swapId"
                render={({ field }) => (
                  <FormItem>
                    <FormLabel>Rules at this priority</FormLabel>
                    <FormControl>
                      <select
                        {...field}
                        className="flex h-10 w-full rounded-md border border-input bg-background px-3 text-sm"
                      >
                        <option value={noSwap}>Share this priority</option>
                        {swapCandidates.map((candidate) => (
                          <option key={candidate.id} value={candidate.id}>
                            Swap with {candidate.id} (
                            {candidate.match.dest_pattern})
                          </option>
                        ))}
                      </select>
                    </FormControl>
                  </FormItem>
                )}
              />
            )}
            <DialogFooter>
              <Button
                type="button"
                variant="outline"
                onClick={() => onOpenChange(false)}
                disabled={isSubmitting}
              >
                Cancel
              </Button>
              <Button type="submit" disabled={isSubmitting}>
                {swapId
                  ? "Swap priorities and save"
                  : route
                    ? "Save changes"
                    : "Create route"}
              </Button>
            </DialogFooter>
          </form>
        </Form>
      </DialogContent>
    </Dialog>
  );
}
