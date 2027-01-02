ALTER TABLE "route_rules" ADD COLUMN "max_calls" integer DEFAULT 0 NOT NULL;--> statement-breakpoint
ALTER TABLE "sip_users" ADD COLUMN "max_calls" integer DEFAULT 0 NOT NULL;
