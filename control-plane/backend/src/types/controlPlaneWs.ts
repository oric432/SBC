import { z } from 'zod';
// Mirrors engine/src/protocols/control_plane_ws.hpp (SbcEngine::Protocols::WsEnvelope)
// and call_event.hpp — no codegen step, update this by hand if either header changes.

import { RegistrationEvent, SipUserSnapshot } from './sipRegistrar';
import { SipRouteSnapshot } from './sipRoutes';

export type WsMessageType =
  'snapshot' | 'ack' | 'registration' | 'call_started' | 'call_updated' | 'call_terminated' | 'engine_status';

export interface EngineStatus {
  engine_id: string;
  boot_id: string;
  version: '2';
  uptime_seconds: number;
  state: 'starting' | 'ready';
  route_snapshot_version?: number;
}

export const engineStatusSchema = z.strictObject({
  engine_id: z.string().min(1),
  boot_id: z.string().min(1),
  version: z.literal('2'),
  uptime_seconds: z.number().int().nonnegative(),
  state: z.enum(['starting', 'ready']),
  route_snapshot_version: z.number().int().optional(),
});

export const engineStatusEnvelopeSchema = z.strictObject({
  type: z.literal('engine_status'),
  engine_status: engineStatusSchema,
});

// Control plane -> engine result for the current inbound message. `success`
// says whether its handler completed without throwing. Engine messages are
// processed serially for calls and registrations. Status has no ACK or replay.
export interface AckDto {
  type: 'ack';
  success: boolean;
}

// Every timestamp is the engine's own clock (ISO-8601 UTC), never the time an
// event arrived here.
export interface CallStarted {
  sip_call_id: string;
  caller: string;
  callee: string;
  started_at: string;
}

export interface CallUpdated {
  sip_call_id: string;
  route?: string | null;
  codec?: string | null;
  media_peer_call_id?: string | null;
  updated_at: string;
}

export type CallTerminatedStatus = 'Success' | 'Failed' | 'No Route Available' | 'Blocked';

export interface CallTerminated {
  sip_call_id: string;
  status: CallTerminatedStatus;
  failure_reason?: string | null;
  ended_at: string;
  duration_seconds?: number | null;
}

// Tagged envelope for every message on the control-plane websocket channel.
// Exactly one payload field is populated per `type`.
export interface WsEnvelope {
  type: WsMessageType;
  routes_snapshot?: SipRouteSnapshot;
  users_snapshot?: SipUserSnapshot;
  registration?: RegistrationEvent;
  call_started?: CallStarted;
  call_updated?: CallUpdated;
  call_terminated?: CallTerminated;
  engine_status?: EngineStatus;
  // Monotonically increasing per backend process, stamped on snapshots so
  // ControlPlaneClient can drop one that arrives out of order. Acks are not
  // sequenced because the engine handles them before snapshot ordering.
  seq?: number;
}
