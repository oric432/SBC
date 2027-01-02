import { useRef, useState } from "react";
import { Filter } from "lucide-react";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";

export function EngineIdFilter({
  value,
  onChange,
}: {
  value: string;
  onChange: (value: string) => void;
}) {
  const [open, setOpen] = useState(false);
  const button = useRef<HTMLButtonElement>(null);
  const active = value.trim().length > 0;

  return (
    <>
      <Button
        ref={button}
        variant={active ? "secondary" : "ghost"}
        size="icon"
        className="shrink-0"
        aria-label="Filter by engine ID"
        aria-expanded={open}
        aria-controls="engine-id-filter-panel"
        title={
          active ? `Engine ID filter: ${value.trim()}` : "Filter by engine ID"
        }
        onClick={() => setOpen((current) => !current)}
      >
        <Filter
          aria-hidden="true"
          className={active ? "text-primary" : undefined}
        />
      </Button>
      {open && (
        <div
          id="engine-id-filter-panel"
          className="col-span-3 flex items-center gap-2"
        >
          <Input
            id="engine-id-filter"
            aria-label="Filter by engine ID"
            autoFocus
            type="search"
            placeholder="Search engine ID…"
            value={value}
            onChange={(event) => onChange(event.target.value)}
            onKeyDown={(event) => {
              if (event.key === "Escape") {
                setOpen(false);
                button.current?.focus();
              }
            }}
            className="max-w-sm"
          />
          {value && (
            <Button variant="outline" onClick={() => onChange("")}>
              Clear filter
            </Button>
          )}
        </div>
      )}
    </>
  );
}
