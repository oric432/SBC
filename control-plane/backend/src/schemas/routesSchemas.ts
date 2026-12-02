import { z } from 'zod';

import { SUPPORTED_CODECS } from '../types/sipRoutes';

const codecSchema = z.enum(SUPPORTED_CODECS).nullable().optional();

const maxDestinationPatternBytes = 256;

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
