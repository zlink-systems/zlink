const assert = require('node:assert/strict');
const test = require('node:test');
const {
  ZLinkHostServiceRelocationRuntime
} = require('../../packages/framework/dist/runtime/host/service-relocation-host-runtime');
const { ZLinkFrameworkRuntimeHost } = require('../../packages/framework/dist/runtime/host');
const {
  ZLinkFrameworkRelocationMode,
  ZLinkFrameworkRelocationOutcome,
  ZLinkFrameworkRelocationReason
} = require('../../packages/framework/dist/contracts');

function createRuntime(phase, ownerMatches = true) {
  const relocation = phase === undefined ? undefined : { relocationId: 'prior-relocation', phase };
  const owner = { ownerId: 'owner-a', leaseGeneration: 3n };
  const snapshot = {
    ownerId: ownerMatches ? owner.ownerId : 'owner-b',
    ownerLeaseGeneration: ownerMatches ? owner.leaseGeneration : 4n,
    relocation
  };
  const calls = [];
  const runtime = new ZLinkHostServiceRelocationRuntime({
    locationStore: () => ({
      listAuthorities: async (prefix, cursor, limit, signal) => {
        calls.push({ prefix, cursor, limit, signal });
        return { kind: 'page', items: [{ snapshot }], nextCursor: undefined };
      }
    }),
    currentOwner: () => owner
  });
  return { runtime, calls };
}

test('host Relocate guard recognizes committed and later relocation phases for current owner', async () => {
  for (const phase of ['committed', 'activating', 'cleaning', 'completed']) {
    const { runtime } = createRuntime(phase);
    assert.equal(await runtime.hasUnfinishedRelocation(), true, phase);
  }
});

test('host Relocate guard ignores pre-commit, aborted, and other-owner relocation records', async () => {
  for (const phase of ['preparing', 'captured', 'prepared', 'aborted']) {
    const { runtime } = createRuntime(phase);
    assert.equal(await runtime.hasUnfinishedRelocation(), false, phase);
  }
  const { runtime, calls } = createRuntime('cleaning', false);
  assert.equal(await runtime.hasUnfinishedRelocation(), false);
  assert.equal(calls.length, 1);
});

test('host Relocate blocks before starting units and proceeds after publication is cleared', async () => {
  const createdHost = () => {
    const host = Object.create(ZLinkFrameworkRuntimeHost.prototype);
    host.executionState = { abortController: new AbortController() };
    host.shutdownRequested = new AbortController();
    return host;
  };

  const blockedHost = createdHost();
  let unitsStarted = 0;
  blockedHost.serviceRelocation = createRuntime('cleaning').runtime;
  blockedHost.resetBlockedRelocation = (result) => result;
  blockedHost.spotNodeRuntime = { waitForRuntimeWeightPublication: async () => unitsStarted++ };
  const blocked = await blockedHost.runRelocation(
    ZLinkFrameworkRelocationMode.PlannedMaintenance,
    1n,
    1000,
    new AbortController().signal
  );
  assert.equal(blocked.outcome, ZLinkFrameworkRelocationOutcome.Blocked);
  assert.equal(blocked.reason, ZLinkFrameworkRelocationReason.OperationInProgress);
  assert.equal(unitsStarted, 0);

  const clearHost = createdHost();
  let prepareCalls = 0;
  let relocateCalls = 0;
  clearHost.serviceRelocation = createRuntime(undefined).runtime;
  clearHost.spotNodeRuntime = { waitForRuntimeWeightPublication: async () => {} };
  clearHost.preflightAutomaticPeerReadiness = async () => undefined;
  clearHost.routeMeshCoordinator = {
    prepareHostRetire: async () => {
      prepareCalls += 1;
      return 'prepared';
    },
    relocateHost: async () => {
      relocateCalls += 1;
      return { kind: 'drained' };
    }
  };
  clearHost.setRuntimeState = () => {};
  clearHost.publishHostRelocated = async () => {};
  clearHost.completeRelocation = (result) => result;
  const relocated = await clearHost.runRelocation(
    ZLinkFrameworkRelocationMode.PlannedMaintenance,
    1n,
    1000,
    new AbortController().signal
  );
  assert.equal(relocated.outcome, ZLinkFrameworkRelocationOutcome.Relocated);
  assert.equal(prepareCalls, 1);
  assert.equal(relocateCalls, 1);
});
