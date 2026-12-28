// Mirrors the REST contract and schemas/b2bua/sip_route_*.json.

// Mirrors schemas/b2bua/sip_route_rule.json's codec enum (generated from the
// engine's Protocols::kSupportedCodecs, src/protocols/SupportedCodecs.hpp) —
// no codegen step, update this by hand if that schema changes.
export const SUPPORTED_CODECS = ["G722", "PCMU", "PCMA"] as const;
export type SupportedCodec = (typeof SUPPORTED_CODECS)[number];

export interface RouteMatch {
  dest_pattern: string;
  source_cidr: string[];
  source_user?: string | null;
}

export interface RouteTarget {
  kind: "sip" | "registered";
  address: string;
  port: number;
  codec?: SupportedCodec | null;
  timeout_ms?: number;
}

export interface RouteRewrite {
  strip_prefix?: string | null;
  add_prefix?: string | null;
  from_rewrite?: null;
  to_rewrite?: null;
}

export interface RouteRule {
  id: string;
  priority: number;
  max_calls?: number;
  match: RouteMatch;
  action: "route" | "reject";
  targets: RouteTarget[];
  rewrite: RouteRewrite;
}

export interface RouteSnapshot {
  schema_version: 2;
  table_id: string;
  version: number;
  routes: RouteRule[];
}

export interface SwapRoutePayload {
  id: string;
  target_id: string;
  rule: Omit<RouteRule, "id" | "priority">;
}

export interface RouteTestRequest {
  dialed_number: string;
  source: { address?: string; user?: string };
}

export interface RouteTestResult {
  version: number;
  action: RouteRule["action"];
  winner: RouteRule | null;
  candidates: RouteRule[];
  shadowed_rule_ids: string[];
}
