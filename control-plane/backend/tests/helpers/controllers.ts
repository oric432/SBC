import assert from 'node:assert/strict';
import { Module } from 'node:module';
import type { Request, Response } from 'express';

export type Controller = (req: Request, res: Response) => Promise<unknown>;

// Controllers must be loaded after these CommonJS dependencies are replaced.
export function mockModule(filename: string, exports: unknown): void {
  const module = new Module(filename);
  module.filename = filename;
  module.loaded = true;
  module.exports = exports;
  require.cache[filename] = module;
}

export async function invokeController<T = unknown>(handler: Controller, body?: unknown, id?: string | number) {
  const res = {
    code: 200,
    body: undefined as unknown as { success: boolean; data: T },
    status(code: number) {
      this.code = code;
      return this;
    },
    json(value: { success: boolean; data: T }) {
      this.body = value;
      return this;
    },
  };
  await handler({ body, params: { id: String(id) } } as unknown as Request, res as unknown as Response);
  assert.equal(res.body.success, true);
  return res;
}
