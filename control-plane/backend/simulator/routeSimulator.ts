import { isIPv4 } from 'node:net';

import { SipRouteRule } from '../src/types/sipRoutes';

interface RouteSource {
  address?: string;
  user?: string;
}

interface DialPattern {
  literal: string | null;
  tokens: string[];
  wildcard: boolean;
}

interface Network {
  start: number;
  end: number;
  prefix: number;
}

interface PreparedRule {
  rule: SipRouteRule;
  pattern: DialPattern;
  networks: Network[];
  sourceKind: number;
  id: Buffer;
}

const digits = '0123456789';

function compilePattern(value: string): DialPattern {
  if (!value.startsWith('_')) {
    return { literal: value, tokens: [...value], wildcard: false };
  }

  // Patterns in the snapshot have already passed destinationPatternSchema.
  const tokens = Array.from(value.matchAll(/\[([^\]]+)\]|[0-9XNZ]/g), ([token, set]) => {
    if (set !== undefined) {
      const members = new Set<string>();
      for (const [, first, last = first] of set.matchAll(/([0-9])(?:-([0-9]))?/g)) {
        for (let digit = Number(first); digit <= Number(last); digit++) {
          members.add(String(digit));
        }
      }
      return [...members].sort().join('');
    }
    switch (token) {
      case 'X': return digits;
      case 'N': return digits.slice(2);
      case 'Z': return digits.slice(1);
      default: return token;
    }
  });
  return { literal: null, tokens, wildcard: value.endsWith('.') };
}

const compareText = (left: string, right: string) => (left < right ? -1 : Number(left > right));

function comparePattern(left: DialPattern, right: DialPattern): number {
  if (left.literal !== null && right.literal !== null) {
    return Buffer.compare(Buffer.from(left.literal), Buffer.from(right.literal));
  }
  if (left.literal !== null || right.literal !== null) {
    return left.literal !== null ? -1 : 1;
  }

  for (let index = 0; index < Math.min(left.tokens.length, right.tokens.length); index++) {
    const a = left.tokens[index];
    const b = right.tokens[index];
    const order = a.length - b.length || compareText(a, b);
    if (order) {
      return order;
    }
  }
  if (left.tokens.length === right.tokens.length) {
    return Number(left.wildcard) - Number(right.wildcard);
  }
  if (left.tokens.length < right.tokens.length) {
    return left.wildcard ? 1 : -1;
  }
  return right.wildcard ? -1 : 1;
}

function matches(pattern: DialPattern, number: string): boolean {
  if (pattern.literal !== null) {
    return pattern.literal === number;
  }
  return (
    (pattern.wildcard ? number.length > pattern.tokens.length : number.length === pattern.tokens.length) &&
    pattern.tokens.every((token, index) => token.includes(number[index]))
  );
}

const ipv4Number = (value: string) => value.split('.').reduce((address, octet) => address * 256 + Number(octet), 0);

function compileNetwork(value: string): Network {
  const [address, length] = value.split('/');
  const prefix = Number(length);
  const size = 2 ** (32 - prefix);
  const start = Math.floor(ipv4Number(address) / size) * size;
  return { start, end: start + size, prefix };
}

function prepare(rule: SipRouteRule): PreparedRule {
  const networks = rule.match.source_cidr.map(compileNetwork);
  return {
    rule,
    pattern: compilePattern(rule.match.dest_pattern),
    networks,
    sourceKind: rule.match.source_user != null ? 2 : Number(networks.length > 0),
    id: Buffer.from(rule.id),
  };
}

function sourcePrefix(rule: PreparedRule, address: number, user?: string): number {
  if (rule.rule.match.source_user != null && rule.rule.match.source_user !== user) {
    return -1;
  }
  if (!rule.networks.length) {
    return 0;
  }
  let longest = -1;
  for (const { start, end, prefix } of rule.networks) {
    if (start <= address && address < end) {
      longest = Math.max(longest, prefix);
    }
  }
  return longest;
}

function compareRank(left: PreparedRule, right: PreparedRule, leftPrefix: number, rightPrefix: number): number {
  return (
    comparePattern(left.pattern, right.pattern) ||
    right.sourceKind - left.sourceKind ||
    rightPrefix - leftPrefix ||
    left.rule.priority - right.rule.priority ||
    Number(right.rule.action === 'reject') - Number(left.rule.action === 'reject') ||
    Buffer.compare(left.id, right.id)
  );
}

// Check language inclusion by traversing only prefixes the tested pattern accepts.
function coveredBy(pattern: DialPattern, competitors: PreparedRule[]): boolean {
  if (pattern.literal !== null) {
    const literal = pattern.literal;
    return competitors.some(({ pattern }) => matches(pattern, literal));
  }

  const coveredStates = new Set<string>();
  function covered(depth: number, active: PreparedRule[]): boolean {
    if (active.some(({ pattern }) => pattern.wildcard && depth > pattern.tokens.length)) {
      return true;
    }
    if (depth === pattern.tokens.length) {
      // A wildcard can accept a character outside every competing explicit
      // token, so its entire suffix is covered only by an active wildcard.
      return active.some(({ pattern: other }) => other.wildcard === pattern.wildcard && depth === other.tokens.length);
    }
    if (!active.length) {
      return false;
    }

    const state = JSON.stringify([depth, active.map(({ rule }) => rule.id)]);
    if (coveredStates.has(state)) {
      return true;
    }

    for (const digit of pattern.tokens[depth]) {
      const next = active.filter(({ pattern }) =>
        depth === pattern.tokens.length ? pattern.wildcard : pattern.tokens[depth]?.includes(digit),
      );
      if (!covered(depth + 1, next)) {
        return false;
      }
    }

    coveredStates.add(state);
    return true;
  }

  return covered(0, competitors);
}

function overlaps(left: DialPattern, right: DialPattern): boolean {
  if (left.literal !== null) {
    return matches(right, left.literal);
  }
  if (right.literal !== null) {
    return matches(left, right.literal);
  }

  const common = Math.min(left.tokens.length, right.tokens.length);
  for (let index = 0; index < common; index++) {
    if (![...left.tokens[index]].some((digit) => right.tokens[index].includes(digit))) {
      return false;
    }
  }
  if (left.tokens.length === right.tokens.length) {
    return left.wildcard === right.wildcard;
  }
  return left.tokens.length < right.tokens.length ? left.wildcard : right.wildcard;
}

function isShadowed(rule: PreparedRule, rules: PreparedRule[]): boolean {
  // For an unconstrained user, absence of a user gives the fewest competitors.
  const user = rule.rule.match.source_user ?? undefined;
  const competitors = rules.filter((other) => {
    const otherUser = other.rule.match.source_user;
    return other !== rule && (otherUser == null || otherUser === user) && comparePattern(other.pattern, rule.pattern) <= 0 &&
      overlaps(other.pattern, rule.pattern);
  });

  const checked = new Set<string>();
  function coveredAt(address: number, prefix: number): boolean {
    const ahead = competitors.filter((other) => {
      const otherPrefix = sourcePrefix(other, address, user);
      return otherPrefix >= 0 && compareRank(other, rule, otherPrefix, prefix) < 0;
    });
    const key = JSON.stringify(ahead.map(({ rule }) => rule.id));
    if (!checked.has(key)) {
      if (!coveredBy(rule.pattern, ahead)) {
        return false;
      }
      checked.add(key);
    }
    return true;
  }

  // With no CIDR constraint, choose a source that matches no CIDR. Adding IPv4
  // matches can only strengthen competitors while this rule's rank stays fixed.
  if (!rule.networks.length) {
    return coveredAt(-1, 0);
  }

  // Every rule's longest matching prefix stays constant between these boundaries.
  const boundaries = new Set<number>();
  for (const { networks } of [rule, ...competitors]) {
    for (const { start, end } of networks) {
      boundaries.add(start);
      boundaries.add(end);
    }
  }
  for (const address of boundaries) {
    const prefix = sourcePrefix(rule, address, user);
    if (prefix >= 0 && !coveredAt(address, prefix)) {
      return false;
    }
  }
  return true;
}

export function simulateRoute(rules: SipRouteRule[], dialedNumber: string, source: RouteSource) {
  const prepared = rules.map(prepare);
  const address = source.address !== undefined && isIPv4(source.address) ? ipv4Number(source.address) : -1;
  const candidates = prepared
    .filter(({ pattern }) => matches(pattern, dialedNumber))
    .map((rule) => ({ rule, prefix: sourcePrefix(rule, address, source.user) }))
    .filter(({ prefix }) => prefix >= 0)
    .sort((a, b) => compareRank(a.rule, b.rule, a.prefix, b.prefix))
    .map(({ rule }) => rule.rule);

  return {
    action: candidates[0]?.action ?? 'reject',
    winner: candidates[0] ?? null,
    candidates,
    shadowed_rule_ids: prepared.filter((rule) => isShadowed(rule, prepared)).map(({ rule }) => rule.id),
  };
}
