const assert = require('node:assert/strict');
const test = require('node:test');

const {
  decodeQueuedHandoffPacket,
  encodeHandoffQueuedMessages
} = require('../../packages/framework/dist/runtime/host/service-relocation-host-runtime');
const {
  encodeMultipartPayload
} = require('../../packages/framework/dist/runtime/foundation/service-wire-m6a-codec');
const {
  encodeServiceWireFrozenActorApplicationRecord
} = require('../../packages/framework/dist/runtime/foundation/service-stateful-wire-codec');
const {
  encodeStreamHeader,
  ZLinkStreamCodec,
  ZLinkStreamHeaderFlags,
  ZLinkStreamMessageKind
} = require('../../packages/framework/dist/runtime/streams/protocol');

test('restores a C++ and Java multipart Actor request with its original reply fence', () => {
  const header = Buffer.from(
    encodeStreamHeader({
      kind: ZLinkStreamMessageKind.Request,
      codec: ZLinkStreamCodec.Json,
      flags: ZLinkStreamHeaderFlags.None,
      requestSeq: 3n,
      name: 'UserSpotProbeReq',
      metadata: new Map()
    })
  );
  const body = Buffer.from('{"marker":"entry-join-probe"}');
  const source = {
    nodeRid: 'caller',
    nodeGeneration: 41n,
    ownerId: 'caller-owner',
    leaseGeneration: 43n
  };
  const target = {
    actorId: 'actor-1',
    nodeRid: 'previous-actor-node',
    objectGeneration: 7n,
    nodeGeneration: 11n,
    authorityOwnerGeneration: 13n,
    ownerLeaseGeneration: 17n
  };
  const operationId = { high: 19n, low: 23n };
  const record = encodeServiceWireFrozenActorApplicationRecord({
    source,
    target,
    operationId,
    replyRouteId: 29n,
    payload: {
      packetName: 'ZLinkFrameworkMultipart',
      contentType: 'application/x-zlink-multipart',
      bytes: encodeMultipartPayload([header, body])
    }
  });
  assert.equal(record.recordKind, 10);

  const packet = decodeQueuedHandoffPacket(
    { sequence: 2n, payload: record.canonicalBytes },
    'previous-actor-owner'
  );
  assert.equal(packet.index, 1);
  assert.equal(packet.returnResponse, true);
  assert.deepEqual(Buffer.from(packet.header, 'base64'), header);
  assert.deepEqual(Buffer.from(packet.payload, 'base64'), body);
  assert.equal(packet.source.replyRouteId, '29');
  assert.deepEqual(packet.messageFollowOrigin.originalOperation, operationId);
  assert.equal(packet.messageFollowOrigin.originalReplyRouteId, 29n);
  assert.deepEqual(packet.messageFollowOrigin.requestSource, source);
  assert.equal(packet.messageFollowContext.targetOwner.ownerId, 'previous-actor-owner');
  assert.equal(packet.messageFollowContext.targetOwner.authorityOwnerGeneration, '13');

  const [legacy] = encodeHandoffQueuedMessages([packet]);
  const legacyRecord = encodeServiceWireFrozenActorApplicationRecord({
    source,
    target,
    operationId,
    replyRouteId: 29n,
    payload: {
      packetName: '__zlink.actor.handoff.accepted',
      contentType: 'application/json',
      bytes: legacy.payload
    }
  });
  for (const saved of [legacy, { ...legacy, payload: legacyRecord.canonicalBytes }]) {
    const restored = decodeQueuedHandoffPacket(saved);
    assert.deepEqual(restored.source, packet.source);
    assert.equal(restored.header, packet.header);
    assert.equal(restored.payload, packet.payload);
    assert.deepEqual(restored.messageFollowContext, packet.messageFollowContext);
  }
});
