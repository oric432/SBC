-- Keep the legacy rows available for backfill and recovery.
ALTER TABLE public.route_rules RENAME TO route_rules_legacy;
ALTER TABLE public.route_rules_legacy RENAME CONSTRAINT route_rules_pkey TO route_rules_legacy_pkey;
--> statement-breakpoint
CREATE TABLE "route_rules" (
	"id" text PRIMARY KEY NOT NULL,
	"table_id" text NOT NULL,
	"priority" integer NOT NULL,
	"action" text NOT NULL,
	"dest_pattern" text NOT NULL,
	"source_cidr" text[] NOT NULL,
	"source_user" text,
	"strip_prefix" text,
	"add_prefix" text,
	"from_rewrite" text,
	"to_rewrite" text
);
--> statement-breakpoint
CREATE TABLE "route_targets" (
	"rule_id" text NOT NULL,
	"target_index" integer NOT NULL,
	"kind" text NOT NULL,
	"address" text NOT NULL,
	"port" integer NOT NULL,
	"codec" text,
	"timeout_ms" integer,
	CONSTRAINT "route_targets_rule_id_target_index_pk" PRIMARY KEY("rule_id","target_index")
);
--> statement-breakpoint
ALTER TABLE "route_rules" ADD CONSTRAINT "route_rules_table_id_route_tables_table_id_fk" FOREIGN KEY ("table_id") REFERENCES "public"."route_tables"("table_id") ON DELETE cascade ON UPDATE no action;--> statement-breakpoint
ALTER TABLE "route_targets" ADD CONSTRAINT "route_targets_rule_id_route_rules_id_fk" FOREIGN KEY ("rule_id") REFERENCES "public"."route_rules"("id") ON DELETE cascade ON UPDATE no action;--> statement-breakpoint
CREATE INDEX "route_rules_table_id_idx" ON "route_rules" USING btree ("table_id");
