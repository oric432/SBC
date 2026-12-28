const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const { randomUUID } = require('node:crypto');
const { Client, Pool } = require('pg');

async function createTestDatabase(t, { pushSchema = true, pooled = false } = {}) {
  assert.ok(process.env.SBC_TEST_DATABASE_URL, 'Set SBC_TEST_DATABASE_URL to a Postgres URL with CREATEDB access');
  const url = new URL(process.env.SBC_TEST_DATABASE_URL);
  const admin = new Client({ connectionString: url.href });
  const database = `sbc_test_${randomUUID().replaceAll('-', '')}`;
  let created = false;
  let connection;
  // Register before setup so a failed connection or schema push is cleaned up too.
  t.after(async () => {
    try {
      await connection?.end();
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
  const push = () => execFileSync(process.execPath, ['node_modules/drizzle-kit/bin.cjs', 'push', '--force'], {
    env: { ...process.env, DATABASE_URL: connectionString },
    stdio: 'pipe',
  });
  if (pushSchema) push();
  connection = pooled ? new Pool({ connectionString }) : new Client({ connectionString });
  if (!pooled) await connection.connect();
  return { connection, connectionString, pushSchema: push };
}

module.exports = { createTestDatabase };
