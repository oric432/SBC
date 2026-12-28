import type { TestContext } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { resolve } from 'node:path';
import { config } from 'dotenv';
import { Client, Pool } from 'pg';

config({ path: resolve('tests/.env'), quiet: true });

interface DatabaseOptions {
  pushSchema?: boolean;
  pooled?: boolean;
}

export async function createTestDatabase(t: TestContext, { pushSchema = true, pooled = false }: DatabaseOptions = {}) {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const url = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: url.href });
  const database = `sbc_test_${randomUUID().replaceAll('-', '')}`;
  let created = false;
  const resources: { connection?: Client | Pool } = {};
  // Register before setup so a failed connection or schema push is cleaned up too.
  t.after(async () => {
    try {
      await resources.connection?.end();
    } finally {
      try {
        if (created) await admin.query(`DROP DATABASE "${database}"`);
      } finally {
        await admin.end();
      }
    }
  });
  await admin.connect();
  await admin.query(`CREATE DATABASE "${database}" TEMPLATE template0`);
  created = true;
  url.pathname = `/${database}`;
  // Query parameters can override the database in the URL path.
  url.searchParams.delete('dbname');
  url.searchParams.delete('database');
  const connectionString = url.href;
  const push = () =>
    execFileSync(process.execPath, ['node_modules/drizzle-kit/bin.cjs', 'push', '--force'], {
      env: { ...process.env, DATABASE_URL: connectionString },
      stdio: 'pipe',
    });
  if (pushSchema) push();
  const connection = (resources.connection = pooled
    ? new Pool({ connectionString })
    : new Client({ connectionString }));
  if (connection instanceof Client) await connection.connect();
  return { connection, connectionString, pushSchema: push };
}
