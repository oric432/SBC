import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';

import type { SipRouteRule } from '../src/types/sipRoutes';

interface RouteMatchVectors {
  rules: SipRouteRule[];
  cases: {
    name: string;
    dialed_number: string;
    source: { address?: string; user?: string };
    expected: { action: SipRouteRule['action']; rule_id: string | null };
  }[];
}

export function loadRouteMatchVectors(): RouteMatchVectors {
  const path = resolve(__dirname, '../../../../../schemas/b2bua/rule_match_vectors.json');
  return JSON.parse(readFileSync(path, 'utf8')) as RouteMatchVectors;
}
