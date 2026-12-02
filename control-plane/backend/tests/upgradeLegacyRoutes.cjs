const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const { test } = require('node:test');
const { Client } = require('pg');

const connectionString = process.env.SBC_TEST_DATABASE_URL;

test(
  'legacy routing migration preflights, backfills, and safely reruns',
  {
    skip: !connectionString && 'Set SBC_TEST_DATABASE_URL to an empty disposable Postgres database',
  },
  async () => {
    const client = new Client({ connectionString });
    await client.connect();
    const migrate = () =>
      execFileSync(process.execPath, ['dist/db/migrate.js'], {
        env: { ...process.env, DATABASE_URL: connectionString },
        stdio: 'pipe',
      });

    try {
      await client.query(`
      CREATE TABLE route_tables (table_id text PRIMARY KEY, version integer NOT NULL DEFAULT 1);
      CREATE TABLE route_rules (
        id serial PRIMARY KEY,
        table_id text NOT NULL REFERENCES route_tables (table_id) ON DELETE CASCADE,
        priority integer NOT NULL,
        uri text NOT NULL,
        sip_address text NOT NULL,
        port integer NOT NULL,
        codec text,
        UNIQUE (table_id, priority)
      );
      INSERT INTO route_tables VALUES ('default', 7), ('other', 12);
      INSERT INTO route_rules (table_id, priority, uri, sip_address, port, codec) VALUES
        ('default', 1, '*', 'fallback.example.test', 5060, NULL),
        ('default', 10, 'SIPS:Alice@[2001:db8::1]:5061;transport=tcp', 'trunk.example.test', 5080, 'PCMA'),
        ('other', 10, 'sip:Alice@other.example.test', 'other.example.test', 5070, 'PCMU'),
        ('default', 20, 'sip:_9XX@example.test', 'bad.example.test', 5060, NULL),
        ('default', 30, 'sip:Alice@example.test', 'alias.example.test', 5060, NULL),
        ('default', 40, 'sip:%5F9XX@example.test', 'escaped.example.test', 5060, NULL);
    `);

      assert.throws(migrate, (error) => {
        const message = error.stderr.toString();
        assert.match(message, /no extractable SIP user: \{6\}/);
        assert.match(message, /SIP user starts with _: \{4\}/);
        assert.match(message, /distinct same-table URIs share a SIP user: \{2,5\}/);
        return true;
      });
      const {
        rows: [state],
      } = await client.query(`
      SELECT (SELECT count(*)::int FROM route_rules WHERE uri IS NOT NULL) AS legacy_rows,
             to_regclass('public.route_rules_legacy') AS archive,
             to_regclass('public.route_targets') AS targets
    `);
      assert.deepEqual(state, { legacy_rows: 6, archive: null, targets: null });

      await client.query("UPDATE route_rules SET uri = 'sips:*@example.test' WHERE id = 4");
      await client.query('UPDATE route_rules SET uri = (SELECT uri FROM route_rules WHERE id = 2) WHERE id = 5');
      await client.query("UPDATE route_rules SET uri = 'sip:Escaped@example.test' WHERE id = 6");
      migrate();
      migrate();

      const { rows } = await client.query(`
      SELECT id, table_id, priority, dest_pattern, action, source_cidr,
             target_index, kind, address, port, codec
      FROM route_rules JOIN route_targets ON rule_id = id
      ORDER BY id
    `);
      assert.deepEqual(
        rows,
        [
          ['legacy-1', 'default', 1, '_.', 'fallback.example.test', 5060, null],
          ['legacy-2', 'default', 10, 'Alice', 'trunk.example.test', 5080, 'PCMA'],
          ['legacy-3', 'other', 10, 'Alice', 'other.example.test', 5070, 'PCMU'],
          ['legacy-4', 'default', 20, '*', 'bad.example.test', 5060, null],
          ['legacy-5', 'default', 30, 'Alice', 'alias.example.test', 5060, null],
          ['legacy-6', 'default', 40, 'Escaped', 'escaped.example.test', 5060, null],
        ].map(([id, table_id, priority, dest_pattern, address, port, codec]) => ({
          id,
          table_id,
          priority,
          dest_pattern,
          address,
          port,
          codec,
          action: 'route',
          source_cidr: [],
          target_index: 0,
          kind: 'sip',
        })),
      );
      assert.deepEqual((await client.query('SELECT version FROM route_tables ORDER BY table_id')).rows, [
        { version: 7 },
        { version: 12 },
      ]);
      assert.equal((await client.query('SELECT count(*)::int AS count FROM route_rules_legacy')).rows[0].count, 6);
    } finally {
      await client.end();
    }
  },
);
