# Route simulator

Run these commands from `control-plane/backend`. The simulator runs independently of the backend server.
It uses the shared route fixtures when `DATABASE_URL` is unset. To simulate the saved default route
table, set `DATABASE_URL` in the shell or in the backend's `.env` file.

```sh
npx tsc -p simulator
node ./simulator/dist/simulator/app.js
```

The simulator listens on `127.0.0.1:3002`. Set `SBC_SIMULATOR_PORT` to choose another port.

```sh
curl -X POST http://127.0.0.1:3002/api/b2bua/routes/simulate \
  -H 'Content-Type: application/json' \
  -d '{"dialed_number":"5551234","source":{"address":"192.0.2.10","user":"alice"}}'
```

Both source fields are optional. The response contains the table `version`, the resolved `action`,
the `winner`, the ranked `candidates`, and the table-wide `shadowed_rule_ids`. When no rule
matches, the action is `reject` and the winner is `null`.

Run `npm run simulator:test` to start a temporary simulator server and run the HTTP, shared-vector,
and shadowing tests without PostgreSQL. Failed HTTP cases print the simulator logs for that request.
The standalone build writes to `simulator/dist`.


## Concurrent engine lifecycle verification

From `control-plane/backend`, run:

```sh
npm run build
npm run test:unit
npm run simulator:test
SBC_TEST_DATABASE_URL=postgresql://user:password@127.0.0.1:5432/test_database npm run simulator:test
```

The database-free run exercises real WebSocket, REST, and Prometheus paths with event handlers
stubbed. The database-enabled run must also pass the “concurrent engine lifecycle with PostgreSQL
persistence” case without skipping it for final acceptance. Use a test PostgreSQL database and a
role allowed to connect and create temporary tables. This scenario uses the real call and
registration controllers with one session's temporary `calls` and `sip_registrations` tables;
it does not migrate or write permanent application tables. Route/user reads use shared fixtures,
so this verifies broadcast delivery rather than route/user database mutation.

Acceptance requires all of the following in one lifecycle:

1. Connect two distinct engine IDs, publish different metrics, and verify both sorted REST records
   and independent Prometheus label sets. Status messages receive no ACK.
2. Deliver identical nonempty route/user snapshots and the same broadcast sequence to both sockets,
   including after replacement. Every connection also receives its initial shared snapshot.
3. Send call and registration events from both sockets. Each event gets exactly one successful ACK
   on its originating socket only. In the database-enabled run, verify both engines' rows in SQL.
4. Disconnect one engine: retain its offline REST record, export its connectivity as zero, omit its
   business metrics, and keep the other engine online and processing events.
5. Reconnect the same ID with a new boot ID and lower uptime. Replace it again while its prior
   connection is still open, then send a late status and close that superseded connection.
   Neither action may change the replacement payload, freshness timestamp, or connectivity.
6. Confirm broadcasts, event ACKs, persistence, and both metric series still work after recovery.

The helper owns peer socket cleanup and awaits HTTP server shutdown. Tests use bounded frame
waits and ping/pong barriers rather than arbitrary sleeps. Temporary SQL tables last only for
their database session. Keep this coverage when changing status ownership or channel dispatch.

Routing and user snapshots remain shared across engines. This work does **not** introduce per-site
routing, tenant isolation, or database record attribution to engines. Calls still use their existing
SIP call IDs; registration records still use AOR/contact identity. Distinct test IDs avoid collisions;
per-engine status ownership does not partition event processing or database keys.
