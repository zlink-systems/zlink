const assert = require('node:assert/strict');
const test = require('node:test');
const zlink = require('@zlink-systems/zlink');
const internal = require('../dist/internal');

test('capacity reservations survive descriptor lifecycle changes and release on the shared counter', async () => {
  let lifecycleGeneration = 1n;
  const descriptor = { meshName: 'play', rid: zlink.RoutingId.from('node-a') };
  const owner = { ownerId: 'owner-a', leaseGeneration: 1n };
  const store = new internal.ZLinkInMemoryAuthorityStore({
    isOwnerLive: () => true,
    isTargetLive: (_descriptor, generation) => generation === lifecycleGeneration,
    placementCapacityAvailable: (_descriptor, requested, reserved, active) =>
      requested.actors + reserved.actors + active.actors <= 1
  });
  const request = (globalId, generation) => ({
    key: { kind: 'actor', globalId },
    intent: {
      stableType: 'Player',
      requestContentReference: `request:${globalId}`,
      requestSha256: Buffer.alloc(32),
      requestEncodedSize: 1n
    },
    target: {
      meshName: descriptor.meshName,
      nodeRid: descriptor.rid,
      nodeLifecycleGeneration: generation,
      owner
    },
    capacity: { actors: 1, spots: 0 },
    creatingPayload: Buffer.from(globalId)
  });

  const firstRequest = request('first', 1n);
  const first = await store.reserve(firstRequest);
  assert.equal(first.kind, 'reserved');

  lifecycleGeneration = 2n;
  const second = await store.reserve(request('second', 2n));
  assert.equal(second.kind, 'placementCapacityExhausted');
  assert.deepEqual(store.capacityUsage(descriptor, 'actor', ''), {
    active: 0,
    reserved: 1
  });

  const released = await store.abort({
    key: firstRequest.key,
    reservationId: first.reservationId,
    expectedStoreVersion: first.creating.storeVersion.value,
    target: firstRequest.target
  });
  assert.equal(released.kind, 'aborted');
  assert.deepEqual(store.capacityUsage(descriptor, 'actor', ''), {
    active: 0,
    reserved: 0
  });
});

test('capacity underflow leaves earlier counters and the reservation unchanged', async () => {
  const lifecycleGeneration = 1n;
  const descriptor = { meshName: 'play', rid: zlink.RoutingId.from('node-b') };
  const owner = { ownerId: 'owner-b', leaseGeneration: 1n };
  const store = new internal.ZLinkInMemoryAuthorityStore({
    isOwnerLive: () => true,
    isTargetLive: (_descriptor, generation) => generation === lifecycleGeneration
  });
  const request = {
    key: { kind: 'actor', globalId: 'underflow' },
    intent: {
      stableType: 'Player',
      requestContentReference: 'request:underflow',
      requestSha256: Buffer.alloc(32),
      requestEncodedSize: 1n
    },
    target: {
      meshName: descriptor.meshName,
      nodeRid: descriptor.rid,
      nodeLifecycleGeneration: lifecycleGeneration,
      owner
    },
    capacity: { actors: 1, spots: 1 },
    creatingPayload: Buffer.from('underflow')
  };
  const reservation = await store.reserve(request);
  assert.equal(reservation.kind, 'reserved');

  const spotKey = `${descriptor.meshName}\0${String(descriptor.rid)}\0spot\0`;
  store.pendingCapacity.delete(spotKey);
  const abort = {
    key: request.key,
    reservationId: reservation.reservationId,
    expectedStoreVersion: reservation.creating.storeVersion.value,
    target: request.target
  };
  await assert.rejects(store.abort(abort), /counter underflow/u);
  assert.deepEqual(store.capacityUsage(descriptor, 'actor', ''), { active: 0, reserved: 1 });

  store.pendingCapacity.set(spotKey, 1);
  assert.equal((await store.abort(abort)).kind, 'aborted');
  assert.deepEqual(store.capacityUsage(descriptor, 'actor', ''), { active: 0, reserved: 0 });
  assert.deepEqual(store.capacityUsage(descriptor, 'spot', ''), { active: 0, reserved: 0 });
});
