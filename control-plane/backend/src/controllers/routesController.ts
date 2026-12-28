import { Request, Response } from 'express';
import { and, eq, inArray } from 'drizzle-orm';
import { StatusCodes } from 'http-status-codes';

import { db } from '../db/client';
import {
  DEFAULT_TABLE_ID,
  insertRoute,
  insertTargets,
  mutateRoutes,
  ruleById,
  ruleValues,
  RouteTransaction,
} from '../db/routes';
import { routeRules, routeTables, routeTargets } from '../db/schema';
import { BadRequestError, ConflictError, NotFoundError } from '../errors';
import { SipRouteRule, SipRouteSnapshot, SipRouteTarget } from '../types/sipRoutes';
import { sendSuccess } from '../utils/apiResponse';
import { logger } from '../utils/logger';
import { broadcastSnapshot } from '../ws/engineChannel';

const routeNotFound = (id: string) => new NotFoundError(`Route '${id}' not found`);

export const getRouteSnapshot = async (): Promise<SipRouteSnapshot> =>
  db.transaction(
    async (tx) => {
      const [table] = await tx.select().from(routeTables).where(eq(routeTables.tableId, DEFAULT_TABLE_ID));
      if (!table) {
        throw new NotFoundError(`Route table '${DEFAULT_TABLE_ID}' not found`);
      }

      const rules = await tx
        .select()
        .from(routeRules)
        .where(eq(routeRules.tableId, table.tableId))
        .orderBy(routeRules.priority, routeRules.id);

      const targets = await tx
        .select()
        .from(routeTargets)
        .innerJoin(routeRules, eq(routeTargets.ruleId, routeRules.id))
        .where(eq(routeRules.tableId, table.tableId))
        .orderBy(routeTargets.ruleId, routeTargets.targetIndex);

      const targetsByRule = new Map<string, SipRouteTarget[]>();
      for (const { route_targets: target } of targets) {
        const ordered = targetsByRule.get(target.ruleId) ?? [];
        ordered.push({
          kind: target.kind,
          address: target.address,
          port: target.port,
          codec: target.codec,
          ...(target.timeoutMs === null ? {} : { timeout_ms: target.timeoutMs }),
        });
        targetsByRule.set(target.ruleId, ordered);
      }

      return {
        schema_version: 2,
        table_id: table.tableId,
        version: table.version,
        routes: rules.map((rule) => ({
          id: rule.id,
          priority: rule.priority,
          ...(rule.maxCalls === null ? {} : { max_calls: rule.maxCalls }),
          action: rule.action,
          match: { dest_pattern: rule.destPattern, source_cidr: rule.sourceCidr, source_user: rule.sourceUser },
          rewrite: { strip_prefix: rule.stripPrefix, add_prefix: rule.addPrefix },
          targets: targetsByRule.get(rule.id) ?? [],
        })),
      };
    },
    { isolationLevel: 'repeatable read' },
  );

export const getRoutes = async (_req: Request, res: Response) => {
  sendSuccess(res, await getRouteSnapshot());
};

export const createRoute = async (req: Request, res: Response) => {
  const rule: SipRouteRule = req.body;
  await mutateRoutes((tx) => insertRoute(tx, rule));
  logger.info(`Route created: id=${rule.id} priority=${rule.priority}`);
  broadcastSnapshot();
  sendSuccess(res, rule, StatusCodes.CREATED);
};

const replaceRoute = async (tx: RouteTransaction, rule: SipRouteRule) => {
  const [updated] = await tx.update(routeRules).set(ruleValues(rule)).where(ruleById(rule.id)).returning();
  if (!updated) {
    throw routeNotFound(rule.id);
  }
  await tx.delete(routeTargets).where(eq(routeTargets.ruleId, rule.id));
  await insertTargets(tx, rule);
};

export const updateRoute = async (req: Request, res: Response) => {
  const rule: SipRouteRule = req.body;
  if (rule.id !== req.params.id) {
    throw new BadRequestError('Rule ID must match the URL');
  }
  await mutateRoutes((tx) => replaceRoute(tx, rule));
  logger.info(`Route updated: id=${rule.id} priority=${rule.priority}`);
  broadcastSnapshot();
  sendSuccess(res, rule);
};

export const swapRoute = async (req: Request, res: Response) => {
  const id = req.params.id;
  const { target_id, rule } = req.body;
  if (id === target_id) {
    throw new BadRequestError('Choose a different rule to swap with');
  }

  const updated = await mutateRoutes(async (tx) => {
    const rows = await tx
      .select()
      .from(routeRules)
      .where(and(eq(routeRules.tableId, DEFAULT_TABLE_ID), inArray(routeRules.id, [id, target_id])));
    const source = rows.find((row) => row.id === id);
    const target = rows.find((row) => row.id === target_id);
    if (!source) {
      throw routeNotFound(id);
    }
    if (!target) {
      throw new ConflictError(`Route '${target_id}' no longer exists`);
    }

    const replacement: SipRouteRule = { ...rule, id, priority: target.priority };
    await replaceRoute(tx, replacement);
    await tx.update(routeRules).set({ priority: source.priority }).where(ruleById(target.id));
    return replacement;
  });

  logger.info(`Route priorities swapped: ids=${id},${target_id}`);
  broadcastSnapshot();
  sendSuccess(res, updated);
};

export const deleteRoute = async (req: Request, res: Response) => {
  const id = req.params.id;
  await mutateRoutes(async (tx) => {
    const [deleted] = await tx.delete(routeRules).where(ruleById(id)).returning();
    if (!deleted) {
      throw routeNotFound(id);
    }
  });
  logger.info(`Route deleted: id=${id}`);
  broadcastSnapshot();
  sendSuccess(res, undefined);
};
