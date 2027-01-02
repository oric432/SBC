import cors from 'cors';
import { createServer } from 'http';
import { StatusCodes } from 'http-status-codes';
import { logger } from './utils/logger';
import express from 'express';
import 'express-async-errors';
import morgan from 'morgan';

import { env } from './config/env';
import { checkDbConnection } from './db/client';
import { scheduleCallHistoryCleanup } from './jobs/callHistoryCleanup';
import errorHandlerMiddleware from './middlewares/errorHandlerMiddleware';
import engineRouter from './routes/engineRouter';
import { exposeMetrics } from './controllers/metricsController';
import callsRouter from './routes/callsRouter';
import registrationsRouter from './routes/registrationsRouter';
import routesRouter from './routes/routesRouter';
import sipUsersRouter from './routes/sipUsersRouter';
import { sendError } from './utils/apiResponse';
import { attachEngineChannel } from './ws/engineChannel';

const app = express();

// Per-request logging -- routed through winston so it shares the app's
app.use(morgan('tiny', { stream: { write: (message) => logger.debug(message.trim()) } }));

// Middleware
app.use(
  cors({
    origin: env.frontendUrl,
    credentials: true,
  }),
);

app.use(express.json());
app.use(express.urlencoded({ extended: true }));

app.get('/metrics', exposeMetrics);

// API routes
app.use('/api/b2bua/routes', routesRouter);
app.use('/api/sip-users', sipUsersRouter);
app.use('/api/registrations', registrationsRouter);
app.use('/api/calls', callsRouter);
app.use('/api/engine', engineRouter);

// Error handling middleware (must be last)
app.use(errorHandlerMiddleware);

// 404 handler
app.use('*', (req, res) => {
  sendError(res, 'Route not found', StatusCodes.NOT_FOUND);
});

// A plain http.Server (rather than app.listen()'s implicit one) so the
// engine's websocket channel can share the same port as the REST API.
const server = createServer(app);
attachEngineChannel(server);

server.listen(env.port, () => {
  logger.info(`Server started on port ${env.port}`);

  checkDbConnection().then((connected) => {
    if (!connected) {
      logger.warn('Database not reachable — DB-backed endpoints will return 503 until it is available');
    } else {
      logger.info('Database connection OK');
    }
  });

  scheduleCallHistoryCleanup();
});

process.on('unhandledRejection', (reason) => {
  logger.error('Unhandled promise rejection', reason);
});

export default app;
