import { and, count, eq, sql } from 'drizzle-orm';

import { ConflictError, NotFoundError } from '../errors';
import { SipRouteRule } from '../types/sipRoutes';
import { db } from './client';
import { routeRules, routeTables, routeTargets } from './schema';

export const DEFAULT_TABLE_ID = 'default';
export type RouteTransaction = Parameters<Parameters<typeof db.transaction>[0]>[0];

const defaultTable = eq(routeTables.tableId, DEFAULT_TABLE_ID);

export const ruleById = (id: string) => and(eq(routeRules.tableId, DEFAULT_TABLE_ID), eq(routeRules.id, id));

export const ruleValues = (rule: SipRouteRule) => ({
  priority: rule.priority,
  maxCalls: rule.max_calls ?? 0,
  action: rule.action,
  destPattern: rule.match.dest_pattern,
  sourceCidr: rule.match.source_cidr,
  sourceUser: rule.match.source_user ?? null,
  stripPrefix: rule.rewrite.strip_prefix ?? null,
  addPrefix: rule.rewrite.add_prefix ?? null,
  fromRewrite: null,
  toRewrite: null,
});

export const insertTargets = async (tx: RouteTransaction, rule: SipRouteRule) => {
  if (rule.targets.length > 0) {
    await tx.insert(routeTargets).values(
      rule.targets.map(({ kind, address, port, codec, timeout_ms }, targetIndex) => ({
        ruleId: rule.id,
        targetIndex,
        kind,
        address,
        port,
        codec,
        timeoutMs: timeout_ms,
      })),
    );
  }
};

export const insertRoute = async (tx: RouteTransaction, rule: SipRouteRule, seed = false) => {
  const insert = tx.insert(routeRules).values({ id: rule.id, tableId: DEFAULT_TABLE_ID, ...ruleValues(rule) });
  const [created] = await (seed ? insert.onConflictDoNothing() : insert).returning({ id: routeRules.id });
  if (!created) {
    return false;
  }

  // The engine rejects the entire snapshot above this limit.
  const [{ total }] = await tx
    .select({ total: count() })
    .from(routeRules)
    .where(eq(routeRules.tableId, DEFAULT_TABLE_ID));
  if (total > 512) {
    throw new ConflictError('The route table supports at most 512 rules');
  }

  await insertTargets(tx, rule);
  return true;
};

export const bumpRouteVersion = async (tx: RouteTransaction) => {
  await tx
    .update(routeTables)
    .set({ version: sql`${routeTables.version} + 1` })
    .where(defaultTable);
};

export const lockRouteTable = async (tx: RouteTransaction) => {
  // Serialize writers before resolving any rule IDs or reading priorities for a swap.
  const [table] = await tx.select().from(routeTables).where(defaultTable).for('update');
  if (!table) {
    throw new NotFoundError(`Route table '${DEFAULT_TABLE_ID}' not found`);
  }
};

export const mutateRoutes = async <T>(mutate: (tx: RouteTransaction) => Promise<T>): Promise<T> =>
  db.transaction(async (tx) => {
    await lockRouteTable(tx);
    const result = await mutate(tx);
    await bumpRouteVersion(tx);
    return result;
  });
