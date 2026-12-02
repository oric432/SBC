import { Router } from 'express';
import { createRoute, deleteRoute, getRoutes, swapRoute, updateRoute } from '../controllers/routesController';
import { validateBody, validateParams } from '../middlewares/validation';
import { ruleIdParamSchema, routeRuleV2Schema, swapRouteBodySchema } from '../schemas/routesSchemas';

const router = Router();

router.get('/', getRoutes);
router.post('/', validateBody(routeRuleV2Schema), createRoute);
router.put('/:id', validateParams(ruleIdParamSchema), validateBody(routeRuleV2Schema), updateRoute);
router.patch('/:id/swap', validateParams(ruleIdParamSchema), validateBody(swapRouteBodySchema), swapRoute);
router.delete('/:id', validateParams(ruleIdParamSchema), deleteRoute);

export default router;
