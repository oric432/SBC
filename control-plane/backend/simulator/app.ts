import dotenv from 'dotenv';
import express, { ErrorRequestHandler, Request, Response } from 'express';
import 'express-async-errors';
import { StatusCodes } from 'http-status-codes';
import morgan from 'morgan';
import { z } from 'zod';

import { validateBody } from '../src/middlewares/validation';
import type { SipRouteSnapshot } from '../src/types/sipRoutes';
import { sendError, sendSuccess } from '../src/utils/apiResponse';
import { loadRouteMatchVectors } from './fixtures';
import { simulateRoute } from './routeSimulator';

const requestSchema = z.strictObject({
  dialed_number: z.string(),
  source: z.strictObject({
    address: z.string().optional(),
    user: z.string().optional(),
  }),
});

export function createSimulatorApp(useDatabase: boolean, log = console.log) {
  const app = express();
  let getRouteSnapshot: () => Pick<SipRouteSnapshot, 'version' | 'routes'> | Promise<SipRouteSnapshot>;
  let errorHandler: ErrorRequestHandler = (error, _req, res, next) => {
    log(error.stack ?? String(error));
    if (res.headersSent) {
      return next(error);
    }
    if (error.type === 'entity.parse.failed') {
      return sendError(res, 'Invalid JSON body', StatusCodes.BAD_REQUEST);
    }
    return sendError(res, 'Simulation request failed', StatusCodes.INTERNAL_SERVER_ERROR);
  };
  if (useDatabase) {
    // Load the backend's database configuration only in database mode.
    // eslint-disable-next-line @typescript-eslint/no-require-imports
    const routes = require('../src/controllers/routesController') as typeof import('../src/controllers/routesController');
    // eslint-disable-next-line @typescript-eslint/no-require-imports
    const errors = require('../src/middlewares/errorHandlerMiddleware') as typeof import('../src/middlewares/errorHandlerMiddleware');
    getRouteSnapshot = routes.getRouteSnapshot;
    errorHandler = errors.default;
  } else {
    const { rules } = loadRouteMatchVectors();
    getRouteSnapshot = () => ({ version: 1, routes: rules });
  }

  app.use(morgan('tiny', { stream: { write: (message) => log(message.trimEnd()) } }));
  app.use(express.json());
  app.post('/api/b2bua/routes/simulate', validateBody(requestSchema), async (req: Request, res: Response) => {
    const { dialed_number, source }: z.infer<typeof requestSchema> = req.body;
    const snapshot = await getRouteSnapshot();
    sendSuccess(res, { version: snapshot.version, ...simulateRoute(snapshot.routes, dialed_number, source) });
  });
  app.use((_req, res) => sendError(res, 'Route not found', StatusCodes.NOT_FOUND));
  app.use(errorHandler);

  return app;
}

function start() {
  dotenv.config({ quiet: true });
  const port = z.coerce.number().int().min(1).max(65535).parse(process.env.SBC_SIMULATOR_PORT ?? '3002');
  const useDatabase = Boolean(process.env.DATABASE_URL?.trim());
  const app = createSimulatorApp(useDatabase);
  app.listen(port, '127.0.0.1', () => {
    const source = useDatabase ? 'saved PostgreSQL route table' : 'shared route fixtures';
    console.log(`Route simulator listening on http://127.0.0.1:${port} using ${source}`);
  });
}

if (require.main === module) {
  start();
}
