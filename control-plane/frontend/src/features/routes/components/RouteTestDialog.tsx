import { zodResolver } from "@hookform/resolvers/zod";
import { FlaskConical } from "lucide-react";
import { useForm } from "react-hook-form";
import { toast } from "sonner";
import { z } from "zod";

import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
  DialogTrigger,
} from "@/components/ui/dialog";
import {
  Form,
  FormControl,
  FormField,
  FormItem,
  FormLabel,
  FormMessage,
} from "@/components/ui/form";
import { Input } from "@/components/ui/input";
import { useTestRouteMutation } from "@/features/routes/api";
import { getApiErrorMessage } from "@/lib/api";

const schema = z.object({
  dialedNumber: z.string().trim().min(1, "Enter a dialed number."),
  address: z
    .string()
    .trim()
    .pipe(z.literal("").or(z.string().ip({ version: "v4" }))),
  user: z.string().trim(),
});

function RouteTestForm() {
  const form = useForm<z.infer<typeof schema>>({
    resolver: zodResolver(schema),
    defaultValues: { dialedNumber: "", address: "", user: "" },
  });
  const [testRoute, { data, isLoading, reset }] = useTestRouteMutation();

  const onSubmit = form.handleSubmit(
    async ({ dialedNumber, address, user }) => {
      try {
        await testRoute({
          dialed_number: dialedNumber,
          source: { address: address || undefined, user: user || undefined },
        }).unwrap();
      } catch (error) {
        toast.error(getApiErrorMessage(error, "route simulator"));
      }
    },
  );

  return (
    <Form {...form}>
      <form onSubmit={onSubmit} onChange={reset} className="space-y-4">
        <fieldset disabled={isLoading} className="space-y-4">
          <FormField
            control={form.control}
            name="dialedNumber"
            render={({ field }) => (
              <FormItem>
                <FormLabel>Dialed number</FormLabel>
                <FormControl>
                  <Input {...field} autoComplete="off" />
                </FormControl>
                <FormMessage />
              </FormItem>
            )}
          />
          <div className="grid gap-4 sm:grid-cols-2">
            <FormField
              control={form.control}
              name="address"
              render={({ field }) => (
                <FormItem>
                  <FormLabel>Source IPv4 (optional)</FormLabel>
                  <FormControl>
                    <Input {...field} autoComplete="off" />
                  </FormControl>
                  <FormMessage />
                </FormItem>
              )}
            />
            <FormField
              control={form.control}
              name="user"
              render={({ field }) => (
                <FormItem>
                  <FormLabel>Source user (optional)</FormLabel>
                  <FormControl>
                    <Input {...field} autoComplete="off" />
                  </FormControl>
                  <FormMessage />
                </FormItem>
              )}
            />
          </div>
        </fieldset>
        <DialogFooter>
          <Button type="submit" disabled={isLoading}>
            {isLoading ? "Testing…" : "Run test"}
          </Button>
        </DialogFooter>
        <div aria-live="polite">
          {data && (
            <section className="space-y-3 rounded-md border p-4 text-sm">
              <p className="text-xs text-muted-foreground">
                Route table version {data.version}
              </p>
              {data.winner ? (
                <>
                  <p className="break-all font-medium">
                    Winning rule{" "}
                    <span className="font-mono">{data.winner.id}</span>{" "}
                    <Badge variant="secondary">{data.action}</Badge>
                  </p>
                  <h3 className="font-medium">Ranked alternatives</h3>
                  {data.candidates.length > 1 ? (
                    <ol start={2} className="list-decimal space-y-1 pl-6">
                      {data.candidates.slice(1).map((rule) => (
                        <li key={rule.id} className="break-all">
                          <span className="font-mono">{rule.id}</span>{" "}
                          <Badge variant="secondary">{rule.action}</Badge>
                        </li>
                      ))}
                    </ol>
                  ) : (
                    <p className="text-muted-foreground">
                      No other matching rules.
                    </p>
                  )}
                </>
              ) : (
                <p>No matching rule. The call would be rejected.</p>
              )}
            </section>
          )}
        </div>
      </form>
    </Form>
  );
}

export function RouteTestDialog() {
  return (
    <Dialog>
      <DialogTrigger asChild>
        <Button variant="outline">
          <FlaskConical className="mr-2 h-4 w-4" />
          Test a number
        </Button>
      </DialogTrigger>
      <DialogContent className="max-h-[90dvh] overflow-y-auto">
        <DialogHeader>
          <DialogTitle>Test a number</DialogTitle>
          <DialogDescription>
            Preview route selection for a dialed number and source.
          </DialogDescription>
        </DialogHeader>
        <RouteTestForm />
      </DialogContent>
    </Dialog>
  );
}
