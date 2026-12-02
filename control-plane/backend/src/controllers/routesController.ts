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
import { routeRulesV2, routeTables, routeTargetsV2 } from '../db/schema';
import { BadRequestError, ConflictError, NotFoundError } from '../errors';
import { SipRouteRuleV2, SipRouteSnapshot, SipRouteTarget } from '../types/sipRoutes';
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
        .from(routeRulesV2)
        .where(eq(routeRulesV2.tableId, table.tableId))
        .orderBy(routeRulesV2.priority, routeRulesV2.id);

      const targets = await tx
        .select()
        .from(routeTargetsV2)
        .innerJoin(routeRulesV2, eq(routeTargetsV2.ruleId, routeRulesV2.id))
        .where(eq(routeRulesV2.tableId, table.tableId))
        .orderBy(routeTargetsV2.ruleId, routeTargetsV2.targetIndex);

      const targetsByRule = new Map<string, SipRouteTarget[]>();
      for (const { route_targets_v2: target } of targets) {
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
  const rule: SipRouteRuleV2 = req.body;
  await mutateRoutes((tx) => insertRoute(tx, rule));
  logger.info(`Route created: id=${rule.id} priority=${rule.priority}`);
  broadcastSnapshot();
  sendSuccess(res, rule, StatusCodes.CREATED);
};

const replaceRoute = async (tx: RouteTransaction, rule: SipRouteRuleV2) => {
  const [updated] = await tx.update(routeRulesV2).set(ruleValues(rule)).where(ruleById(rule.id)).returning();
  if (!updated) {
    throw routeNotFound(rule.id);
  }
  await tx.delete(routeTargetsV2).where(eq(routeTargetsV2.ruleId, rule.id));
  await insertTargets(tx, rule);
};

export const updateRoute = async (req: Request, res: Response) => {
  const rule: SipRouteRuleV2 = req.body;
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
      .from(routeRulesV2)
      .where(and(eq(routeRulesV2.tableId, DEFAULT_TABLE_ID), inArray(routeRulesV2.id, [id, target_id])));
    const source = rows.find((row) => row.id === id);
    const target = rows.find((row) => row.id === target_id);
    if (!source) {
      throw routeNotFound(id);
    }
    if (!target) {
      throw new ConflictError(`Route '${target_id}' no longer exists`);
    }

    const replacement: SipRouteRuleV2 = { ...rule, id, priority: target.priority };
    await replaceRoute(tx, replacement);
    await tx.update(routeRulesV2).set({ priority: source.priority }).where(ruleById(target.id));
    return replacement;
  });

  logger.info(`Route priorities swapped: ids=${id},${target_id}`);
  broadcastSnapshot();
  sendSuccess(res, updated);
};

export const deleteRoute = async (req: Request, res: Response) => {
  const id = req.params.id;
  await mutateRoutes(async (tx) => {
    const [deleted] = await tx.delete(routeRulesV2).where(ruleById(id)).returning();
    if (!deleted) {
      throw routeNotFound(id);
    }
  });
  logger.info(`Route deleted: id=${id}`);
  broadcastSnapshot();
  sendSuccess(res, undefined);
};
