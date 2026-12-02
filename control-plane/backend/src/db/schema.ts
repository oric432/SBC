import { boolean, index, integer, pgTable, primaryKey, serial, text, timestamp, unique } from 'drizzle-orm/pg-core';

export const routeTables = pgTable('route_tables', {
  tableId: text('table_id').primaryKey(),
  version: integer('version').notNull().default(1),
});

export const routeRules = pgTable(
  'route_rules',
  {
    id: serial('id').primaryKey(),
    tableId: text('table_id')
      .notNull()
      .references(() => routeTables.tableId, { onDelete: 'cascade' }),
    priority: integer('priority').notNull(),
    uri: text('uri').notNull(),
    sipAddress: text('sip_address').notNull(),
    port: integer('port').notNull(),
    codec: text('codec'),
  },
  (table) => [unique().on(table.tableId, table.priority)],
);

export const routeRulesV2 = pgTable(
  'route_rules_v2',
  {
    id: text('id').primaryKey(),
    tableId: text('table_id')
      .notNull()
      .references(() => routeTables.tableId, { onDelete: 'cascade' }),
    priority: integer('priority').notNull(),
    action: text('action', { enum: ['route', 'reject'] }).notNull(),
    destPattern: text('dest_pattern').notNull(),
    sourceCidr: text('source_cidr').array().notNull(),
    sourceUser: text('source_user'),
    stripPrefix: text('strip_prefix'),
    addPrefix: text('add_prefix'),
    fromRewrite: text('from_rewrite'),
    toRewrite: text('to_rewrite'),
  },
  (table) => [index('route_rules_v2_table_id_idx').on(table.tableId)],
);

export const routeTargetsV2 = pgTable(
  'route_targets_v2',
  {
    ruleId: text('rule_id')
      .notNull()
      .references(() => routeRulesV2.id, { onDelete: 'cascade' }),
    // Zero-based position in the rule's failover order. Read targets ordered by this column.
    targetIndex: integer('target_index').notNull(),
    kind: text('kind', { enum: ['sip', 'registered'] }).notNull(),
    address: text('address').notNull(),
    port: integer('port').notNull(),
    codec: text('codec', { enum: ['G722', 'PCMU', 'PCMA'] }),
    timeoutMs: integer('timeout_ms'),
  },
  (table) => [primaryKey({ columns: [table.ruleId, table.targetIndex] })],
);

// ha1 = MD5(username:realm:password) -- the plaintext password is never
// stored (see sipUsersController.computeHa1). username+realm together are
// this row's identity; there's no update path that changes either, since
// doing so without the plaintext password would leave a stale, unusable ha1.
export const sipUsers = pgTable(
  'sip_users',
  {
    id: serial('id').primaryKey(),
    username: text('username').notNull(),
    realm: text('realm').notNull(),
    ha1: text('ha1').notNull(),
    enabled: boolean('enabled').notNull().default(true),
  },
  (table) => [unique().on(table.username, table.realm)],
);

// Best-effort mirror of the engine's in-memory BindingStore, driven entirely
// by "registration" websocket events from the engine (ws/engineChannel.ts) --
// nothing in the HTTP API writes to this table. expiresAt makes a missed
// event self-describing (a stale-but-labelled row) rather than a phantom
// registration; see registrationsController.applyRegistrationEvent.
export const sipRegistrations = pgTable(
  'sip_registrations',
  {
    id: serial('id').primaryKey(),
    aor: text('aor').notNull(),
    contactUri: text('contact_uri').notNull(),
    sourceAddress: text('source_address').notNull(),
    sourcePort: integer('source_port').notNull(),
    transport: text('transport').notNull(),
    userAgent: text('user_agent'),
    expiresAt: timestamp('expires_at', { withTimezone: true }).notNull(),
    updatedAt: timestamp('updated_at', { withTimezone: true }).notNull().defaultNow(),
  },
  (table) => [unique().on(table.aor, table.contactUri)],
);

// One row per call, driven entirely by "call_started"/"call_updated"/
// "call_terminated" websocket events from the engine (ws/engineChannel.ts) --
// nothing in the HTTP API writes to this table. ended_at IS NULL is what
// makes a call "active"; every timestamp is the engine's own clock reading,
// never derived from when the event arrived here.
export const calls = pgTable(
  'calls',
  {
    id: serial('id').primaryKey(),
    sipCallId: text('sip_call_id').notNull().unique(),
    caller: text('caller').notNull(),
    callee: text('callee').notNull(),
    route: text('route'),
    codec: text('codec'),
    status: text('status'),
    startedAt: timestamp('started_at', { withTimezone: true }).notNull(),
    answeredAt: timestamp('answered_at', { withTimezone: true }),
    endedAt: timestamp('ended_at', { withTimezone: true }),
    durationSeconds: integer('duration_seconds'),
    failureReason: text('failure_reason'),
  },
  // Scanned by the retention cleanup job (jobs/callHistoryCleanup.ts) on every tick.
  (table) => [index('calls_ended_at_idx').on(table.endedAt)],
);
