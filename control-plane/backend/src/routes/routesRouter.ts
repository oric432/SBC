import { Router } from 'express';
import { createRoute, deleteRoute, getRoutes, swapRoute, updateRoute } from '../controllers/routesController';
import { validateBody, validateParams } from '../middlewares/validation';
import { ruleIdParamSchema, routeRuleSchema, swapRouteBodySchema } from '../schemas/routesSchemas';

const router = Router();

router.get('/', getRoutes);
router.post('/', validateBody(routeRuleSchema), createRoute);
router.put('/:id', validateParams(ruleIdParamSchema), validateBody(routeRuleSchema), updateRoute);
router.patch('/:id/swap', validateParams(ruleIdParamSchema), validateBody(swapRouteBodySchema), swapRoute);
router.delete('/:id', validateParams(ruleIdParamSchema), deleteRoute);

export default router;
