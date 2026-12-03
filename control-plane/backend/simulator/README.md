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
