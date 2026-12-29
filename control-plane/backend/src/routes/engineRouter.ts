import { Router } from 'express';
import { sendSuccess } from '../utils/apiResponse';
import { engineStatusStore } from '../ws/engineStatusStore';

const engineRouter = Router();
engineRouter.get('/status', (_req, res) => {
  sendSuccess(res, engineStatusStore.connectivity());
});

export default engineRouter;
