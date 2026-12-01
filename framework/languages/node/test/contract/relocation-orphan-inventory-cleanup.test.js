const assert = require('node:assert/strict');
const { randomUUID } = require('node:crypto');
const { setImmediate: nextTurn } = require('node:timers/promises');
const test = require('node:test');
const deferred = require('./helpers/deferred.cjs');
const { connectTestRedis, testRedisUrl } = require('./helpers/test-redis');
const framework = require('../../packages/framework/dist');
const {
  ZLinkHostServiceRelocationRuntime,
  ZLinkInMemoryProviderLocationStore,
  ZLinkLocationStoreRepository,
  ZLinkLocationWriteIntent,
  ZLinkLocationWriteStatus
} = require('../../packages/framework/dist/internal');
const {
  ZLinkInMemoryLocationStore
} = require('../../packages/framework/dist/runtime/locations/in-memory-location-store');
const {
  encodeAuthorityKey
} = require('../../packages/framework/dist/runtime/locations/authority-key-codec');
const {
  ZLinkSpotActivation
} = require('../../packages/framework/dist/runtime/spots/spot-activation-state');
const {
  ZLinkSpotSerialTurnExecutor
} = require('../../packages/framework/dist/runtime/spots/spot-serial-turn-executor');
const {
  aggregateDescriptor,
  aggregateRequest,
  createReadyUserSpot
} = require('./helpers/location-aggregate-fixture');

const inventoryPrefix = 'zlink:v11:aggregate-inventory:';
const spotId = 'room-abort';
const key = encodeAuthorityKey('user_spot', spotId);

async function registerNode(store, nodeRid) {
  const lease = await store.claimOwnerLease(nodeRid, 60_000);
  assert.equal(lease.kind, 'claimed');
  const target = {
    meshName: 'mesh',
    nodeRid,
    nodeLifecycleGeneration: 1n,
    owner: lease.token
  };
  const registration = await store.updateMeshNode(
    aggregateDescriptor(target, 2),
    ZLinkLocationWriteIntent.NewClaim
  );
  assert.equal(registration.status, ZLinkLocationWriteStatus.Stored);
  return target;
}

async function inventoryKeys(provider) {
  const page = await provider.scan({ prefix: inventoryPrefix, limit: 64 });
  assert.equal(page.kind, 'page');
  assert.equal(page.value.nextCursor, undefined);
  return page.value.items.map(({ key }) => key.value);
}

function fixture(backend) {
  const store =
    backend === 'InMemory'
      ? new ZLinkInMemoryLocationStore()
      : new ZLinkLocationStoreRepository(new ZLinkInMemoryProviderLocationStore());
  return { store, provider: store.aggregateInventory.provider };
}

function trackDeletes(t, provider, beforeDelete = async () => {}) {
  const deletes = [];
  const write = provider.write.bind(provider);
  t.mock.method(provider, 'write', async (batch, signal) => {
    const keys = batch.mutations
      .filter(({ kind, key }) => kind === 'delete' && key.value.startsWith(inventoryPrefix))
      .map(({ key }) => key.value);
    if (keys.length !== 0) {
      deletes.push(...keys);
      await beforeDelete();
    }
    return write(batch, signal);
  });
  return deletes;
}

function assertDeleteOrder(deleted, sealed) {
  assert.deepEqual([...deleted].sort(), [...sealed].sort());
  assert.equal(deleted.at(-1).endsWith(':root'), true);
}

for (const backend of ['InMemory', 'provider repository']) {
  for (const scenario of ['orphan', 'delete failure', 'blocked clear', 'already aborted']) {
    test(`${backend}: source resumes after abort with ${scenario}`, async (t) => {
      const { store, provider } = fixture(backend);
      const source = await registerNode(store, 'source');
      await createReadyUserSpot(store, spotId, source);
      const serial = new ZLinkSpotSerialTurnExecutor(true);
      const activation = new ZLinkSpotActivation({
        meshName: source.meshName,
        spotId,
        domain: {
          kind: 'user',
          executionMode: framework.ZLinkUserSpotExecutionMode.SpotWide
        },
        spotType: class {},
        spot: {},
        serial,
        timers: { captureRelocation: () => [], abortRelocation() {} },
        actorHandlers: {},
        handlers: {}
      });

      const blockedClear = scenario === 'blocked clear' || scenario === 'already aborted';
      const clearGate = deferred();
      const deleteGate = deferred();
      const deletionFailure = new Error('inventory delete unavailable');
      const captureFailure = new Error('abort after sealing inventory');
      const diagnostics = [];
      const deletes = trackDeletes(t, provider, async () => {
        if (scenario === 'delete failure') {
          await deleteGate.promise;
          throw deletionFailure;
        }
      });
      const phases = [];
      const compareExchange = store.compareExchangeAuthority.bind(store);
      t.mock.method(store, 'compareExchangeAuthority', async (key, expected, mutation, signal) => {
        if (mutation.relocation === null && blockedClear) {
          phases.push('clear started');
          await clearGate.promise;
        }
        const result = await compareExchange(key, expected, mutation, signal);
        assert.equal(result.kind, 'stored');
        phases.push(mutation.relocation?.phase ?? 'cleared');
        return result;
      });
      const runtime = new ZLinkHostServiceRelocationRuntime({
        registration: {
          spotNodes: new Map([
            [
              source.meshName,
              { spotFactoryRegistrations: { lobby: { relocation: { kind: 'recreate' } } } }
            ]
          ])
        },
        spotManager: () => ({
          isSpotClosing: () => false,
          pendingSpotCloseDecision: () => undefined
        }),
        meshNode: () => ({
          status: () => ({ routingId: source.nodeRid, lifecycleGeneration: 1n }),
          sealSpotMessageFollowIngress: () => ({}),
          abortSpotMessageFollowIngress: () => true,
          commitSpotMessageFollowIngress: () => true
        }),
        locationStore: () => store
      });
      runtime.waitForRelocationBudgetHeadroom = async () => {};
      t.mock.method(runtime, 'diagnostic', (level, event, fields) => {
        if (event === '[zlink.runtime.relocation.inventory_cleanup_failed]') {
          diagnostics.push({ level, error: fields.error });
        }
      });

      let sealed;
      let held;
      let sourceWorkRan = false;
      runtime.captureApplication = async () => {
        sealed = await inventoryKeys(provider);
        assert.equal(sealed.length, 4);
        const current = await store.readAuthority(key);
        assert.equal(current.relocation.phase, 'preparing');
        const aggregateKey = { value: `zlink:v11:aggregate:${current.relocation.relocationId}:1` };
        assert.equal((await provider.read(aggregateKey)).kind, 'missing');
        if (scenario === 'already aborted') {
          await store.compareExchangeAuthority(key, current.storeVersion, {
            kind: 'put',
            generationTransition: 'preserve',
            payload: current.payload,
            relocation: { ...current.relocation, phase: 'aborted' }
          });
        }
        held = serial.post(() => {
          sourceWorkRan = true;
        });
        throw captureFailure;
      };
      const relocating = assert.rejects(
        runtime.relocateSpotAggregate(source.meshName, activation, 'user_spot', [], {
          rid: 'destination',
          applicationVersion: 1n
        }),
        (error) => error === captureFailure
      );
      const relocationDone = relocating.then(
        () => ({ kind: 'done' }),
        (error) => ({ kind: 'failed', error })
      );
      let beforeRelease;
      let newWork;
      try {
        await nextTurn();
        let newWorkRan = false;
        newWork = serial.post(() => {
          newWorkRan = true;
        });
        await nextTurn();
        const observed = await store.readAuthority(key);
        beforeRelease = {
          sourceWorkRan,
          newWorkRan,
          sealed: activation.executionBarrier.isSealed,
          progress: observed.relocation?.phase,
          phases: [...phases],
          deletes: [...deletes]
        };
      } finally {
        clearGate.resolve();
        deleteGate.resolve();
        const outcome = await relocationDone;
        if (outcome.kind === 'failed') throw outcome.error;
        await held;
        await newWork;
        await nextTurn();
      }

      assert.equal(beforeRelease.sourceWorkRan, true, 'source released held work');
      assert.equal(beforeRelease.newWorkRan, true, 'source ran new work while Store was gated');
      assert.equal(beforeRelease.sealed, false);
      assert.equal(phases.filter((phase) => phase === 'aborted').length, 1);
      assert.equal((await store.readAuthority(key)).relocation, undefined);
      if (blockedClear) {
        assert.equal(beforeRelease.progress, 'aborted');
        assert.deepEqual(beforeRelease.phases, ['preparing', 'aborted', 'clear started']);
        assert.deepEqual(beforeRelease.deletes, []);
      }
      if (scenario === 'delete failure') {
        assert.equal(beforeRelease.progress, undefined);
        assert.equal(beforeRelease.deletes.length, 3);
        assert.deepEqual(diagnostics, [{ level: 'warn', error: deletionFailure }]);
        assert.deepEqual(await inventoryKeys(provider), sealed);
      } else {
        assert.deepEqual(diagnostics, []);
        assertDeleteOrder(deletes, sealed);
        assert.deepEqual(await inventoryKeys(provider), []);
      }
    });
  }

  for (const state of ['committed', 'aborted']) {
    test(`${backend}: orphan cleanup preserves inventory when the aggregate is ${state}`, async (t) => {
      const { store, provider } = fixture(backend);
      const source = await registerNode(store, 'source');
      const target = await registerNode(store, 'target');
      const spot = await createReadyUserSpot(store, spotId, source);
      const request = aggregateRequest(
        { value: '00000000-0000-4000-8000-000000005354' },
        1n,
        [spot],
        target
      );
      const digest = await store.storeAggregateInventory(request);
      const sealed = await inventoryKeys(provider);
      assert.equal(sealed.length, 4);
      const prepared = await store.prepareAggregate({ ...request, sealedInventoryDigest: digest });
      assert.equal(prepared.kind, 'prepared');
      const settle = state === 'committed' ? 'commitAggregate' : 'abortAggregate';
      assert.equal((await store[settle](prepared.fence)).kind, state);

      const deletes = trackDeletes(t, provider);
      await store.deleteAggregateInventoryIfUnclaimed(prepared.fence);
      assert.deepEqual(deletes, []);
      assert.deepEqual(await inventoryKeys(provider), sealed);
      assert.equal((await store.readAggregateInventory(prepared.fence, digest)).length, 1);
      const repeated = state === 'committed' ? 'alreadyCommitted' : 'alreadyAborted';
      assert.equal((await store[settle](prepared.fence)).kind, repeated);
    });
  }

  test(`${backend}: expired inventory scan restarts without duplicate deletes`, async (t) => {
    const { store, provider } = fixture(backend);
    const source = await registerNode(store, 'source');
    const spot = await createReadyUserSpot(store, spotId, source);
    const request = aggregateRequest(
      { value: '00000000-0000-4000-8000-000000005354' },
      1n,
      [spot],
      source
    );
    await store.storeAggregateInventory(request);
    const sealed = await inventoryKeys(provider);
    assert.equal(sealed.length, 4);
    const scan = provider.scan.bind(provider);
    const cursors = [];
    let expirations = 0;
    t.mock.method(provider, 'scan', (page, signal) => {
      if (!page.prefix.startsWith(inventoryPrefix) || page.prefix === inventoryPrefix) {
        return scan(page, signal);
      }
      cursors.push(page.cursor);
      if (expirations === 0 || (expirations === 1 && page.cursor !== undefined)) {
        expirations += 1;
        return Promise.resolve({ kind: 'expired' });
      }
      return scan({ ...page, limit: 2 }, signal);
    });

    const deletes = trackDeletes(t, provider);
    await store.deleteAggregateInventoryIfUnclaimed(request);
    assert.equal(expirations, 2);
    assert.deepEqual(
      cursors.map((cursor) => cursor === undefined),
      [true, true, false, true, false]
    );
    assertDeleteOrder(deletes, sealed);
    assert.deepEqual(await inventoryKeys(provider), []);
  });
}

test('Redis-backed repository deletes only the requested orphan inventory', async (t) => {
  const client = await connectTestRedis(t);
  if (client === undefined) return;
  const { ZLinkRedisLocationStore } = require('../../packages/framework-locations-redis/dist');
  const keyPrefix = `orphan-inventory:${randomUUID()}`;
  const provider = new ZLinkRedisLocationStore({ url: testRedisUrl, keyPrefix });
  const store = new ZLinkLocationStoreRepository(provider);
  try {
    const source = await registerNode(store, 'source');
    const target = await registerNode(store, 'target');
    const spot = await createReadyUserSpot(store, spotId, source);
    const request = aggregateRequest({ value: randomUUID() }, 1n, [spot], target);
    const digest = await store.storeAggregateInventory(request);
    const prepared = await store.prepareAggregate({ ...request, sealedInventoryDigest: digest });
    assert.equal(prepared.kind, 'prepared');
    assert.equal((await store.abortAggregate(prepared.fence)).kind, 'aborted');
    const retained = await inventoryKeys(provider);
    assert.equal(retained.length, 4);

    const orphan = { ...request, aggregateGeneration: 2n };
    await store.storeAggregateInventory(orphan);
    assert.equal((await inventoryKeys(provider)).length, 8);
    await store.deleteAggregateInventoryIfUnclaimed(prepared.fence);
    await store.deleteAggregateInventoryIfUnclaimed(orphan);
    assert.deepEqual(await inventoryKeys(provider), retained);
    assert.equal((await store.readAggregateInventory(prepared.fence, digest)).length, 1);
  } finally {
    await provider.dispose();
    for await (const keys of client.scanIterator({ MATCH: `${keyPrefix}:*` })) {
      if (keys.length !== 0) await client.del(keys);
    }
    await client.quit();
  }
});
