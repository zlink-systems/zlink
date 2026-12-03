// SPDX-License-Identifier: MPL-2.0

const assert = require('node:assert/strict');
const test = require('node:test');
const { CatchUpTracker } = require('../../../dist-tools/perf/multi/perf_multi_pubsub_measurement');
const { forwardMultiPhase } = require('../../../dist-tools/perf/multi/perf_multi_orchestrator');

test('PUBSUB catch-up accepts a stable receiver rate over the full window', () => {
  const tracker = new CatchUpTracker(100);
  assert.equal(tracker.observe(0n, [0, 0], 0), false);
  assert.equal(tracker.observe(500_000_000n, [50, 50], 50), true);
});

test('PUBSUB catch-up resets its window while the backlog grows', () => {
  const tracker = new CatchUpTracker(100);
  assert.equal(tracker.observe(0n, [0, 0], 10), false);
  assert.equal(tracker.observe(500_000_000n, [0, 0], 70), false);
  assert.equal(tracker.observe(1_000_000_000n, [50, 50], 120), true);
});

test('runner forwards client drain and catch-up signals to the PUBSUB server', () => {
  const sent = [];
  const client = { stdin: { write: (line) => sent.push(['client', line]) } };
  const server = { stdin: { write: (line) => sent.push(['server', line]) } };
  const args = { pattern: 'PUBSUB', msgSize: 64 };

  assert.equal(forwardMultiPhase('PHASE_DRAINED,64,12', 'client', args, server, client), true);
  assert.equal(forwardMultiPhase('PHASE_CATCHUP,64', 'client', args, server, client), true);
  assert.equal(forwardMultiPhase('PHASE_DONE,64,1', 'server', args, server, client), true);
  assert.deepEqual(sent, [
    ['server', 'PHASE_PACED,64,12\n'],
    ['server', 'PHASE_CATCHUP,64\n'],
    ['client', 'PHASE_DONE,64,1\n']
  ]);
  assert.equal(forwardMultiPhase('PHASE_DRAINED,65,12', 'client', args, server, client), false);
  assert.equal(forwardMultiPhase('PHASE_DONE,64,1', 'client', args, server, client), false);
  assert.equal(forwardMultiPhase('PHASE_DONE,64,2', 'server', args, server, client), false);
});

test('runner keeps invalid PUBSUB latency and aggregates valid throughput', () => {
  const {
    medianMetrics,
    primaryMetricsFromResultLines
  } = require('../../../dist-tools/perf/common/perf_metrics');
  const {
    multiResultDataLines
  } = require('../../../dist-tools/perf/common/perf_c_emitter');
  const measured = (throughput, latency) => primaryMetricsFromResultLines(
    'PUBSUB', 64,
    [['throughput', throughput], ['bandwidth', 1], ['latency', latency],
      ['latency_p95', latency], ['latency_p99', latency]]
      .map(([metric, value]) => `RESULT,current,PUBSUB,tcp,64,${metric},${value}`)
  );
  const late = 'invalid:receiver_not_caught_up_by_deadline';
  const runs = [measured(100, 0.1), measured(200, late), measured(300, 'invalid:no_samples')];
  const metrics = medianMetrics(runs);
  assert.deepEqual(
    multiResultDataLines([{ pattern: 'PUBSUB', transport: 'tcp', size: 64, ...metrics }]),
    [
      'RESULT,current,PUBSUB,tcp,64,bandwidth,1.000',
      `RESULT,current,PUBSUB,tcp,64,latency,${late}`,
      `RESULT,current,PUBSUB,tcp,64,latency_p95,${late}`,
      `RESULT,current,PUBSUB,tcp,64,latency_p99,${late}`,
      'RESULT,current,PUBSUB,tcp,64,throughput,200.000'
    ]
  );
  assert.equal(medianMetrics([measured(100, 0.1), measured(200, 0.3)]).latency, 0.2);
});
