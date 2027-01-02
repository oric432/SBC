import { isIPv4 } from 'node:net';

import { z } from 'zod';

import { SUPPORTED_CODECS } from '../types/sipRoutes';

const codecSchema = z.enum(SUPPORTED_CODECS).nullable().optional();

const maxDestinationPatternBytes = 256;
const maxSourceCidrs = 16;
const maxSourceCidrBytes = 64;
const maxSourceUserBytes = 256;

const sourceCidrSchema = z
  .string()
  .refine((value) => Buffer.byteLength(value, 'utf8') <= maxSourceCidrBytes, {
    message: 'Source CIDR must be at most 64 bytes',
    abort: true,
  })
  .refine(
    (value) => {
      const separator = value.lastIndexOf('/');
      if (separator < 0) {
        return false;
      }

      const address = value.slice(0, separator);
      const prefix = value.slice(separator + 1);
      return isIPv4(address) && prefix.length > 0 && !/[^0-9]/.test(prefix) && Number(prefix) <= 32;
    },
    { message: 'Source CIDR must be an IPv4 address with a prefix length from 0 to 32' },
  );

// An empty list leaves the source IP unrestricted. Any source_user condition still applies.
export const sourceCidrListSchema = z
  .array(sourceCidrSchema)
  .max(maxSourceCidrs, 'At most 16 source CIDRs are allowed');

// A pattern contains digit tokens, digit sets, and an optional terminal wildcard.
const destinationPatternGrammar = /^_(?=.)(?:[0-9XNZ]|\[(?:[0-9](?:-[0-9])?)+\])*\.?$/;

export const destinationPatternSchema = z
  .string()
  .min(1, 'Destination pattern is empty')
  .refine((value) => Buffer.byteLength(value, 'utf8') <= maxDestinationPatternBytes, {
    message: 'Destination pattern must be at most 256 bytes',
    abort: true,
  })
  .superRefine((value, ctx) => {
    if (!value.startsWith('_')) {
      return;
    }

    if (!destinationPatternGrammar.test(value)) {
      ctx.addIssue({ code: 'custom', message: 'Invalid destination pattern syntax' });
      return;
    }

    for (const [, first, last] of value.matchAll(/([0-9])-([0-9])/g)) {
      if (first > last) {
        ctx.addIssue({ code: 'custom', message: 'Destination pattern has a reversed digit range' });
        return;
      }
    }
  });

export const routeMatchSchema = z.strictObject({
  dest_pattern: destinationPatternSchema,
  source_cidr: sourceCidrListSchema,
  source_user: z
    .string()
    .refine((value) => Buffer.byteLength(value, 'utf8') <= maxSourceUserBytes, {
      message: 'Source user must be at most 256 bytes',
    })
    .nullable()
    .optional(),
});

const int32Schema = z.int32();

const targetFields = {
  address: z
    .string()
    .min(1, 'Target address is empty')
    .refine((value) => Buffer.byteLength(value, 'utf8') <= 256, {
      message: 'Target address must be at most 256 bytes',
    }),
  codec: codecSchema,
  // Omission and zero both delegate to the engine's 4,000 ms timeout.
  timeout_ms: int32Schema.min(0).optional(),
};

const routeTargetSchema = z.discriminatedUnion('kind', [
  z.strictObject({ ...targetFields, kind: z.literal('sip'), port: int32Schema.min(1).max(65535) }),
  // The address is the registrar lookup key. The binding supplies the signaling port.
  z.strictObject({ ...targetFields, kind: z.literal('registered'), port: int32Schema }),
]);

// Match the engine's allowlist for unescaped SIP URI user characters in rewrite prefixes.
const rewritePrefixSchema = z
  .string()
  .refine((value) => !/[^A-Za-z0-9_.!~*'()&=+$,?/-]/.test(value), {
    message: 'Prefix must contain only unescaped SIP URI user characters (for example, digits, letters, +, or *)',
  })
  .nullable()
  .optional();

const routeRewriteSchema = z.strictObject({
  strip_prefix: rewritePrefixSchema,
  add_prefix: rewritePrefixSchema,
  from_rewrite: z.null().optional(),
  to_rewrite: z.null().optional(),
});

const ruleIdSchema = z
  .string()
  .min(1)
  .refine((value) => Buffer.byteLength(value, 'utf8') <= 256, {
    message: 'Rule ID must be at most 256 bytes',
  });

const ruleFields = {
  id: ruleIdSchema,
  priority: int32Schema,
  max_calls: int32Schema.min(0).optional(),
  match: routeMatchSchema,
  rewrite: routeRewriteSchema,
};

const routeRule = z.strictObject({
  ...ruleFields,
  action: z.literal('route'),
  targets: z.array(routeTargetSchema).min(1).max(5),
});
const rejectRule = z.strictObject({
  ...ruleFields,
  action: z.literal('reject'),
  targets: z.tuple([]),
});

export const routeRuleSchema = z.discriminatedUnion('action', [routeRule, rejectRule]);

export const ruleIdParamSchema = z.strictObject({ id: ruleIdSchema });

export const swapRouteBodySchema = z.strictObject({
  target_id: ruleIdSchema,
  rule: z.discriminatedUnion('action', [
    routeRule.omit({ id: true, priority: true }),
    rejectRule.omit({ id: true, priority: true }),
  ]),
});
