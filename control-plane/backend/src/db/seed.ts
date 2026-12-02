import { db } from './client';
import { bumpRouteVersion, DEFAULT_TABLE_ID, insertRoute, lockRouteTable } from './routes';
import { routeTables } from './schema';
import { SipRouteRuleV2 } from '../types/sipRoutes';

const sampleRoute: SipRouteRuleV2 = {
  id: 'sample-callee',
  priority: 1,
  match: { dest_pattern: 'callee', source_cidr: [] },
  action: 'route',
  targets: [{ kind: 'sip', address: '127.0.0.1', port: 5080 }],
  rewrite: {},
};

async function seed() {
  await db.transaction(async (tx) => {
    await tx.insert(routeTables).values({ tableId: DEFAULT_TABLE_ID }).onConflictDoNothing();
    await lockRouteTable(tx);
    if (await insertRoute(tx, sampleRoute, true)) {
      await bumpRouteVersion(tx);
    }
  });
  console.log('Seed complete.');
}

seed()
  .catch((err) => {
    console.error('Seed failed:', err);
    process.exitCode = 1;
  })
  .finally(() => db.$client.end());
