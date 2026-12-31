import { Counter, Gauge, Registry } from '@prometheus-io/client';
import type { RequestHandler } from 'express';
import { engineStatusStore } from '../ws/engineStatusStore';

export const exposeMetrics: RequestHandler = async (_req, res) => {
  const snapshots = engineStatusStore.snapshots();
  const registry = new Registry();
  const gauges = new Map<string, Gauge<string>>();
  let callsTotal: Counter<'engine_id'> | undefined;
  const gauge = (name: string, help: string, value: number, labels: Record<string, string>) => {
    let metric = gauges.get(name);
    if (!metric) {
      metric = new Gauge({ name, help, labelNames: Object.keys(labels), registers: [registry] });
      gauges.set(name, metric);
    }
    metric.set(labels, value);
  };
  for (const snapshot of snapshots) {
    const status = snapshot.engine_status;
    if (!status) continue;
    const labels = { engine_id: status.engine_id };
    gauge(
      'sbc_engine_connected',
      'Whether the engine connection has a fresh heartbeat.',
      Number(snapshot.status === 'online'),
      labels,
    );
    if (snapshot.last_seen_at !== null) {
      gauge(
        'sbc_engine_last_received_timestamp_seconds',
        'Backend receive time of the latest valid heartbeat in Unix seconds.',
        Date.parse(snapshot.last_seen_at) / 1000,
        labels,
      );
    }
    if (snapshot.status === 'online') {
      gauge('sbc_engine_uptime_seconds', 'Latest reported process uptime in seconds.', status.uptime_seconds, labels);
      gauge('sbc_engine_info', 'Engine version information.', 1, { ...labels, version: status.version });
      if (status.route_snapshot_version !== undefined) {
        gauge(
          'sbc_engine_route_snapshot_version',
          'Latest applied route snapshot version.',
          status.route_snapshot_version,
          labels,
        );
      }
      if (status.metrics) {
        gauge('sbc_engine_calls_active', 'Latest live logical call count.', status.metrics.calls_active, labels);
        gauge(
          'sbc_engine_calls_peak',
          'Process lifetime peak live logical call count.',
          status.metrics.calls_peak,
          labels,
        );
        gauge(
          'sbc_engine_registered_users',
          'Latest live registered AOR count.',
          status.metrics.registered_users,
          labels,
        );
        // A request-local counter exposes the absolute total, including process resets.
        callsTotal ??= new Counter({
          name: 'sbc_engine_calls_total',
          help: 'Process lifetime logical calls created.',
          labelNames: ['engine_id'],
          registers: [registry],
        });
        callsTotal.inc(labels, status.metrics.calls_total);
      }
    }
  }
  res.type(registry.contentType).send(await registry.metrics());
};
