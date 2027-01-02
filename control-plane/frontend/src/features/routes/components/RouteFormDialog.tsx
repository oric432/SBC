import { zodResolver } from "@hookform/resolvers/zod";
import type { InputHTMLAttributes } from "react";
import { useFieldArray, useForm, useWatch } from "react-hook-form";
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
import type { RouteRule, RouteTarget } from "@/features/routes/types";
import { getApiErrorMessage } from "@/lib/api";
import { MAX_CALLS, maxCallsField } from "@/lib/maxCalls";

const minInt32 = -2147483648;
const maxInt32 = 2147483647;
const noCodec = "none";
const noSwap = "";
const maxTargets = 5;
const encoder = new TextEncoder();

// Restrict rewrite prefixes to unescaped SIP URI user characters accepted by the engine.
const rewritePrefixField = z
  .string()
  .refine(
    (value) => !/[^A-Za-z0-9_.!~*'()&=+$,?/-]/.test(value),
    "Use only unescaped SIP URI user characters, such as digits, letters, +, or *",
  );

const targetFields = z.object({
  kind: z.enum(["sip", "registered"]),
  address: z.string(),
  port: z.string(),
  codec: z.enum([noCodec, ...SUPPORTED_CODECS]),
  timeout: z.string(),
});

function targetDefaults(target?: RouteTarget): z.infer<typeof targetFields> {
  return {
    kind: target?.kind ?? "sip",
    address: target?.address ?? "",
    port: String(target?.port ?? 5060),
    codec: target?.codec ?? noCodec,
    timeout: target?.timeout_ms === undefined ? "" : String(target.timeout_ms),
  };
}

function parseSourceCidrs(value: string): string[] {
  return value
    .split(",")
    .map((cidr) => cidr.trim())
    .filter(Boolean);
}

function isSourceCidr(cidr: string): boolean {
  const [address, prefix, ...extra] = cidr.split("/");
  const octets = address.split(".");
  return (
    extra.length === 0 &&
    prefix !== undefined &&
    /^\d+$/.test(prefix) &&
    Number(prefix) <= 32 &&
    octets.length === 4 &&
    octets.every(
      (octet) => /^(0|[1-9]\d{0,2})$/.test(octet) && Number(octet) <= 255,
    )
  );
}

const routeFormSchema = z
  .object({
    maxCalls: maxCallsField,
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
    sourceUser: z
      .string()
      .refine(
        (value) => encoder.encode(value).length <= 256,
        "Source SIP user must be at most 256 bytes",
      ),
    sourceCidrs: z.string().superRefine((value, ctx) => {
      const cidrs = parseSourceCidrs(value);
      if (cidrs.length > 16) {
        ctx.addIssue({
          code: "custom",
          message: "Enter at most 16 source CIDRs",
        });
      } else if (
        cidrs.some(
          (cidr) => encoder.encode(cidr).length > 64 || !isSourceCidr(cidr),
        )
      ) {
        ctx.addIssue({
          code: "custom",
          message:
            "Enter IPv4 CIDRs of at most 64 bytes with prefix lengths from 0 to 32",
        });
      }
    }),
    action: z.enum(["route", "reject"]),
    targets: z.array(targetFields),
    stripPrefix: rewritePrefixField,
    addPrefix: rewritePrefixField,
    swapId: z.string(),
  })
  .superRefine((values, ctx) => {
    if (values.action === "reject") return;
    if (values.targets.length < 1 || values.targets.length > maxTargets) {
      ctx.addIssue({
        code: "custom",
        path: ["targets", "root"],
        message: "Add 1 to 5 targets",
      });
    }
    values.targets.forEach(({ kind, address, port, timeout }, index) => {
      if (!address || encoder.encode(address).length > 256) {
        ctx.addIssue({
          code: "custom",
          path: ["targets", index, "address"],
          message: "Enter a target address of 1 to 256 bytes",
        });
      }
      const minPort = kind === "sip" ? 1 : minInt32;
      const maxPort = kind === "sip" ? 65535 : maxInt32;
      if (
        !/^-?\d+$/.test(port) ||
        Number(port) < minPort ||
        Number(port) > maxPort
      ) {
        ctx.addIssue({
          code: "custom",
          path: ["targets", index, "port"],
          message: `Enter a port from ${minPort} to ${maxPort}`,
        });
      }
      if (
        timeout !== "" &&
        (!/^\d+$/.test(timeout) || Number(timeout) > maxInt32)
      ) {
        ctx.addIssue({
          code: "custom",
          path: ["targets", index, "timeout"],
          message: `Enter a timeout from 0 to ${maxInt32} ms`,
        });
      }
    });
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
  const nextPriority = routes.length
    ? Math.min(maxInt32, Math.max(...routes.map((rule) => rule.priority)) + 1)
    : 1;

  const form = useForm<RouteFormValues>({
    resolver: zodResolver(routeFormSchema),
    defaultValues: {
      priority: String(route?.priority ?? nextPriority),
      maxCalls: String(route?.max_calls ?? 0),
      destPattern: route?.match.dest_pattern ?? "",
      sourceUser: route?.match.source_user ?? "",
      sourceCidrs: route?.match.source_cidr.join(", ") ?? "",
      action: route?.action ?? "route",
      targets: route?.targets.length
        ? route.targets.map(targetDefaults)
        : [targetDefaults()],
      stripPrefix: route?.rewrite.strip_prefix ?? "",
      addPrefix: route?.rewrite.add_prefix ?? "",
      swapId: noSwap,
    },
  });
  const { fields, append, move, remove } = useFieldArray({
    control: form.control,
    name: "targets",
  });
  const targetValues = useWatch({ control: form.control, name: "targets" });
  const { isSubmitting, errors } = form.formState;
  const [action, priority, swapId] = form.watch([
    "action",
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
        : values.targets.map(({ kind, address, port, codec, timeout }) => ({
            kind,
            address,
            port: Number(port),
            ...(codec === noCodec ? {} : { codec }),
            ...(timeout === "" ? {} : { timeout_ms: Number(timeout) }),
          }));
    const rule: RouteRule = {
      id: route?.id ?? uuid(),
      priority: Number(values.priority),
      max_calls: Number(values.maxCalls),
      match: {
        dest_pattern: values.destPattern,
        source_user: values.sourceUser || null,
        source_cidr: parseSourceCidrs(values.sourceCidrs),
      },
      action: values.action,
      targets,
      rewrite: {
        strip_prefix: values.stripPrefix || null,
        add_prefix: values.addPrefix || null,
      },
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
        const { id, match, action, targets, rewrite, max_calls } = rule;
        await swapRoute({
          id,
          target_id: values.swapId,
          rule: { match, action, targets, rewrite, max_calls },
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

  const textField = (
    name:
      | "maxCalls"
      | "priority"
      | "sourceUser"
      | "sourceCidrs"
      | "stripPrefix"
      | "addPrefix"
      | `targets.${number}.${"address" | "port" | "timeout"}`,
    label: string,
    description?: string,
    inputProps?: Pick<
      InputHTMLAttributes<HTMLInputElement>,
      "type" | "min" | "max" | "step"
    >,
  ) => (
    <FormField
      control={form.control}
      name={name}
      render={({ field }) => (
        <FormItem>
          <FormLabel>{label}</FormLabel>
          <FormControl>
            <Input
              {...field}
              type="text"
              {...inputProps}
              className="font-mono"
              onChange={(event) => {
                field.onChange(event);
                if (name === "priority") form.setValue("swapId", noSwap);
              }}
            />
          </FormControl>
          {description && <FormDescription>{description}</FormDescription>}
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
                Rule <span className="font-mono">{route.id}</span>
              </>
            ) : (
              "Set the destination pattern and action."
            )}
          </DialogDescription>
        </DialogHeader>
        <Form {...form}>
          <form onSubmit={form.handleSubmit(onSubmit)} className="space-y-4">
            {textField("priority", "Priority")}
            {textField(
              "maxCalls",
              "Maximum concurrent calls",
              "Limit concurrent calls for this rule. Leave blank or enter 0 for unlimited.",
              { type: "number", min: 0, max: MAX_CALLS, step: 1 },
            )}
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
            {textField(
              "sourceUser",
              "Source SIP user",
              "Leave blank to match any source user.",
            )}
            {textField(
              "sourceCidrs",
              "Source CIDRs",
              "Separate IPv4 CIDRs with commas. Leave blank to match any source IP.",
            )}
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
            <fieldset className="space-y-4 rounded-md border p-3">
              <legend className="px-1 text-sm font-medium">
                Dialed-number rewrite
              </legend>
              {textField(
                "stripPrefix",
                "Strip prefix",
                "Remove this literal prefix if the dialed number starts with it.",
              )}
              {textField(
                "addPrefix",
                "Add prefix",
                "Prepend this literal prefix after stripping. Leave either field blank to skip that step.",
              )}
            </fieldset>
            {action === "route" && (
              <section aria-label="Failover targets" className="space-y-4">
                <p className="text-sm text-muted-foreground">
                  Targets are tried in the order shown.
                </p>
                {fields.map((target, index) => (
                  <fieldset
                    key={target.id}
                    className="space-y-4 rounded-md border p-3"
                  >
                    <legend className="px-1 text-sm font-medium">
                      Target {index + 1}
                    </legend>
                    <div className="flex flex-wrap gap-2">
                      <Button
                        type="button"
                        variant="outline"
                        size="sm"
                        aria-label={`Move target ${index + 1} up`}
                        disabled={isSubmitting || index === 0}
                        onClick={() => move(index, index - 1)}
                      >
                        Move up
                      </Button>
                      <Button
                        type="button"
                        variant="outline"
                        size="sm"
                        aria-label={`Move target ${index + 1} down`}
                        disabled={isSubmitting || index === fields.length - 1}
                        onClick={() => move(index, index + 1)}
                      >
                        Move down
                      </Button>
                      <Button
                        type="button"
                        variant="outline"
                        size="sm"
                        aria-label={`Remove target ${index + 1}`}
                        disabled={isSubmitting || fields.length === 1}
                        onClick={() => remove(index)}
                      >
                        Remove
                      </Button>
                    </div>
                    <FormField
                      control={form.control}
                      name={`targets.${index}.kind`}
                      render={({ field }) => (
                        <FormItem>
                          <FormLabel>Target kind</FormLabel>
                          <Select
                            value={field.value}
                            onValueChange={(kind) => {
                              field.onChange(kind);
                              form.setValue(
                                `targets.${index}.port`,
                                kind === "sip" ? "5060" : "0",
                                {
                                  shouldDirty: true,
                                  shouldValidate: form.formState.isSubmitted,
                                },
                              );
                            }}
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

                    {textField(
                      `targets.${index}.address`,
                      targetValues[index]?.kind === "registered"
                        ? "Registered address"
                        : "SIP address",
                    )}
                    {textField(
                      `targets.${index}.port`,
                      "Port",
                      targetValues[index]?.kind === "registered"
                        ? "The registration binding supplies the signaling port."
                        : undefined,
                    )}
                    <FormField
                      control={form.control}
                      name={`targets.${index}.codec`}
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
                    {textField(
                      `targets.${index}.timeout`,
                      "Timeout (ms)",
                      "Leave blank or enter 0 to use the 4,000 ms default.",
                    )}
                  </fieldset>
                ))}
                {errors.targets?.root?.message && (
                  <p role="alert" className="text-sm text-destructive">
                    {errors.targets.root.message}
                  </p>
                )}
                <Button
                  type="button"
                  variant="outline"
                  disabled={isSubmitting || fields.length >= maxTargets}
                  onClick={() => append(targetDefaults())}
                >
                  Add target
                </Button>
              </section>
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
