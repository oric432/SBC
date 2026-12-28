const assert = require('node:assert/strict');
const { test } = require('node:test');
const { routeRuleSchema, swapRouteBodySchema } = require('../dist/schemas/routesSchemas');
const { sipUserBodySchema, sipUserUpdateBodySchema } = require('../dist/schemas/sipUsersSchemas');

const rule = {
  id: 'office',
  priority: 10,
  match: { dest_pattern: '100', source_cidr: [] },
  rewrite: {},
};
const cases = [
  ['route rule', routeRuleSchema, { ...rule, action: 'route', targets: [{ kind: 'sip', address: 'pbx', port: 5060 }] }],
  ['reject rule', routeRuleSchema, { ...rule, action: 'reject', targets: [] }],
  ['SIP user creation', sipUserBodySchema, { username: 'alice', realm: 'example.test', password: 'secret' }],
  ['SIP user partial update', sipUserUpdateBodySchema, {}],
];
for (const action of ['route', 'reject']) {
  const { id, priority, ...swapRule } = rule;
  cases.push([
    `${action} swap`,
    swapRouteBodySchema,
    { target_id: 'backup', rule: { ...swapRule, action, targets: action === 'route' ? [{ kind: 'sip', address: 'pbx', port: 5060 }] : [] } },
  ]);
}

for (const [name, schema, body] of cases) {
  const withCap = (value) => body.rule
    ? { ...body, rule: { ...body.rule, max_calls: value } }
    : { ...body, max_calls: value };
  const capFields = (parsed) => parsed.rule ?? parsed;

  test(`${name}: omission preserves absence of max_calls`, () => {
    assert.equal(Object.hasOwn(capFields(schema.parse(body)), 'max_calls'), false);
  });

  for (const value of [0, 1, 2147483647]) {
    test(`${name}: accepts max_calls ${value}`, () => {
      assert.equal(capFields(schema.parse(withCap(value))).max_calls, value);
    });
  }

  for (const value of [-1, 1.5, '1', '2147483647', 2147483648, -2147483649]) {
    test(`${name}: rejects max_calls ${JSON.stringify(value)}`, () => {
      const result = schema.safeParse(withCap(value));
      assert.equal(result.success, false);
      assert.ok(result.error.issues.some((issue) => issue.path.at(-1) === 'max_calls'));
    });
  }

  test(`${name}: rejects null`, () => {
    assert.equal(schema.safeParse(withCap(null)).success, false);
  });
}
