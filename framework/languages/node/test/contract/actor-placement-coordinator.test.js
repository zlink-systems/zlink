'use strict';

const assert = require('node:assert/strict');
const { createHash } = require('node:crypto');
const test = require('node:test');
const { ZLinkFrameworkErrorKind } = require('../../packages/framework/dist');

const {
  ZLinkActorPlacementCoordinator
} = require('../../packages/framework/dist/runtime/host/actor-placement-coordinator');
const {
  encodeLocationCreationContent
} = require('../../packages/framework/dist/runtime/host/user-spot-creation-coordinator');
const {
  decodeCreationOperationTerminalV1,
  encodeCreationOperationTerminalV1
} = require('../../packages/framework/dist/runtime/protocol/service_wire_codec.generated');

const creationTerminalCodecContext = {
  effectiveCompleteMessageBytesMinusActualEnvelopeOverhead: 1024 * 1024,
  effectiveCompleteMessageBytes: 1024 * 1024
};

test('Actor create caller returns at its deadline while Ready commit reply is delayed', async () => {
  const timeoutMs = 40;
  const COMPLETION_TOLERANCE_MS = 25; // Event loop timers need a small scheduling allowance.
  const startedAt = performance.now();
  let acceptedReady = false;
  let acceptedTerminal;
  let operation;
  const acceptedAuthority = {
    kind: 'snapshot',
    allocation: { state: 'active' }
  };
  const creating = {
    kind: 'snapshot',
    objectGeneration: 1n,
    authorityOwnerGeneration: 2n,
    ownerId: 'owner',
    ownerLeaseGeneration: 3n,
    storeVersion: { value: 'version-1' },
    pendingCreation: {
      reservationId: 'reservation-1',
      requestContentReference: Buffer.alloc(0),
      requestSha256: Buffer.alloc(32),
      requestEncodedSize: 0n
    }
  };
  const coordinator = new ZLinkActorPlacementCoordinator({
    store: {
      async readAuthority() {
        return acceptedReady ? acceptedAuthority : { kind: 'missing' };
      },
      async reserve() {
        return { kind: 'reserved', creating };
      },
      async readCreationTerminal(requestedOperation) {
        return acceptedReady &&
          requestedOperation.sourceNodeRid === operation.sourceNodeRid &&
          requestedOperation.sourceNodeGeneration === operation.sourceNodeGeneration &&
          requestedOperation.operationId.high === operation.operationId.high &&
          requestedOperation.operationId.low === operation.operationId.low
          ? acceptedTerminal
          : { kind: 'missing' };
      }
    },
    target: async () => ({
      meshName: 'play',
      nodeRid: 'target',
      nodeGeneration: 4n,
      entrySpotId: 'entry',
      owner: { ownerId: 'owner', leaseGeneration: 3n },
      isLocal: false,
      sourceNodeRid: 'source',
      sourceNodeGeneration: 1n
    }),
    leaseTracker: {
      async isOwnerTokenLive() {
        return true;
      }
    },
    remoteCreate: async (_meshName, _targetNodeRid, request) => {
      operation = {
        sourceNodeRid: request.sourceNodeRid,
        sourceNodeGeneration: request.sourceNodeGeneration,
        operationId: request.operation
      };
      acceptedReady = true;
      acceptedTerminal = {
        kind: 'found',
        terminalEnvelope: Buffer.from(
          encodeCreationOperationTerminalV1(
            {
              terminalResult: 'ok',
              failureCode: 'none',
              hasCreation: 'true',
              creation: {
                createResult: 'created',
                actor: { actorId: 'alice', objectGeneration: 1n }
              },
              hasApplicationPayload: 'false'
            },
            creationTerminalCodecContext
          )
        )
      };
      // The Store has accepted Ready and its terminal, but delays returning the CAS result.
      await new Promise((resolve) => setTimeout(resolve, timeoutMs + 30));
      return {
        terminalResult: 0,
        failureCode: 0,
        tail: {
          kind: 'actorCreate',
          createResult: 'created',
          actor: {
            actorId: 'alice',
            generation: 1n,
            nodeRid: 'target'
          }
        }
      };
    }
  });
  await assert.rejects(
    () => coordinator.create('alice', 'player', false, 'play', Buffer.from('{}'), timeoutMs),
    (error) => error.kind === ZLinkFrameworkErrorKind.DeadlineExceeded
  );
  assert.ok(performance.now() - startedAt <= timeoutMs + COMPLETION_TOLERANCE_MS);
  await new Promise((resolve) => setTimeout(resolve, 40));
  assert.equal(acceptedReady, true);
  assert.equal((await coordinator.options.store.readAuthority()).allocation.state, 'active');
  const replayedTerminal = await coordinator.options.store.readCreationTerminal(operation);
  assert.deepEqual(replayedTerminal, acceptedTerminal);
  assert.equal(
    decodeCreationOperationTerminalV1(
      replayedTerminal.terminalEnvelope,
      creationTerminalCodecContext
    ).creation.createResult,
    'created',
    'the same OperationId retains its accepted Created terminal'
  );
});

test('remote Actor factory failure aborts the exact authority capacity reservation', async t => {
  const timeoutSpy = t.mock.method(globalThis, 'setTimeout');
  const requestPayload = Buffer.from('{}');
  const snapshot = {
    kind: 'snapshot',
    objectGeneration: 1n,
    authorityOwnerGeneration: 1n,
    ownerId: 'owner-a',
    ownerLeaseGeneration: 3n,
    storeVersion: { value: 'version-1' },
    payload: Buffer.alloc(0),
    allocation: {
      state: 'reserved',
      objectKind: 'actor',
      stableType: 'Config6Actor',
      descriptor: { meshName: 'profile', rid: 'api-a' },
      descriptorLifecycleGeneration: 9n,
      capacity: { actors: 1, spots: 0 }
    },
    pendingCreation: {
      reservationId: 'reservation-1',
      requestContentReference: encodeLocationCreationContent(requestPayload),
      requestSha256: createHash('sha256').update(requestPayload).digest(),
      requestEncodedSize: BigInt(requestPayload.length)
    }
  };
  const aborts = [];
  const coordinator = new ZLinkActorPlacementCoordinator({
    store: {
      async readAuthority() { return snapshot; },
      async abort(request) { aborts.push(request); return { kind: 'aborted' }; }
    }
  });
  const record = {
    actorId: 'failed',
    stableType: 'Config6Actor',
    correlation: 4n,
    operation: { high: 1n, low: 2n },
    sourceNodeRid: 'caller',
    sourceNodeGeneration: 1n,
    deadlineUnixMs: BigInt(Date.now() + 1000),
    reservation: {
      reservationId: 'reservation-1',
      expectedStoreVersion: 'version-1',
      objectGeneration: 1n,
      authorityOwnerGeneration: 1n,
      targetNodeRid: 'api-a',
      targetNodeGeneration: 9n,
      targetOwnerId: 'owner-a',
      targetOwnerLeaseGeneration: 3n,
      pendingCapacityDelta: 1
    }
  };

  await assert.rejects(
    () => coordinator.handleRemoteCreate(
      record,
      async () => { throw new Error('factory failed'); },
      new AbortController().signal
    ),
    /factory failed/
  );
  assert.equal(timeoutSpy.mock.calls[0].arguments[1], 1000);

  assert.deepEqual(aborts, [{
    key: { kind: 'actor', globalId: 'failed' },
    reservationId: 'reservation-1',
    expectedStoreVersion: 'version-1',
    target: {
      meshName: 'profile',
      nodeRid: 'api-a',
      nodeLifecycleGeneration: 9n,
      owner: { ownerId: 'owner-a', leaseGeneration: 3n }
    }
  }]);
});
