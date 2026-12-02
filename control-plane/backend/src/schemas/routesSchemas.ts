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
    { message: 'Source CIDR must be an IPv4 address with a prefix length from 0 to 32' }
  );

// An empty list leaves the source IP unrestricted. Any source_user condition still applies.
export const sourceCidrListSchema = z.array(sourceCidrSchema).max(maxSourceCidrs, 'At most 16 source CIDRs are allowed');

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

export const routeBodySchema = z.object({
  priority: z.coerce.number().int().min(1),
  uri: z.string().min(1),
  sip_address: z.string().min(1),
  port: z.coerce.number().int().min(1).max(65535),
  codec: codecSchema,
});

export const priorityParamSchema = z.object({
  priority: z.coerce.number().int().min(1),
});

export const swapRouteBodySchema = z.object({
  targetPriority: z.coerce.number().int().min(1),
  uri: z.string().min(1),
  sip_address: z.string().min(1),
  port: z.coerce.number().int().min(1).max(65535),
  codec: codecSchema,
});
