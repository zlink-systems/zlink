// SPDX-License-Identifier: MPL-2.0
'use strict';

// `zlink-framework-<lang>` server, node row.
//
// spec section 1.3: RouteMesh ROUTER<->ROUTER with node-direct request and send
// handlers. The host is `@zlink-systems/nestjs`, which is the public
// way to stand up `packages/framework` -- the analogue of `.NET`'s
// `Zlink.Framework.AspNetCore`. `packages/framework`'s `src/internal.ts` is
// marked "not exported by package.json" and is not used: reaching into it would
// breach G4 (public API only).

const { argValue, argInt } = require('../shared/args');
const { BenchServerMetrics, startStatsServer } = require('../shared/bench-server-metrics');
const rawWire = require('../shared/raw-wire');
const { RESPONSE_ENVELOPE, ROUTING_IDS, decodeBenchPayloadBody, encodeBenchPayloadMessage } = rawWire;
const zlink = require('@zlink-systems/zlink');
const { EchoHandler, CommandHandler, BENCH_SERVER_METRICS } = require('./bench-handlers');
const argv = process.argv.slice(2);
const jsonBody = argv.includes('--json-body');
const ladderL5ToL7 = process.env.ZLINK_LADDER_L5_7_SERVER === '1';
const l0Server = process.env.ZLINK_LADDER_L0_SERVER === '1' && !ladderL5ToL7 && !jsonBody;
const lazyFramework = l0Server && process.env.ZLINK_LADDER_L0_LAZY_FRAMEWORK !== '0';
const l0rServer = l0Server && process.env.ZLINK_LADDER_L0R === '1';
const l1Permit = l0Server && process.env.ZLINK_LADDER_L1_PERMIT === '1';
const l2Envelope = l0Server && process.env.ZLINK_LADDER_L2_ENVELOPE === '1';
const l2rEnvelope = l0Server && process.env.ZLINK_LADDER_L2R_ENVELOPE === '1';
const l3ServiceWire = l0Server && process.env.ZLINK_LADDER_L3_SERVICE_WIRE === '1';
const l3rServiceWire = l0Server && process.env.ZLINK_LADDER_L3R_SERVICE_WIRE === '1';
const l4TypedPayload = l0Server && process.env.ZLINK_LADDER_L4_SERVER === '1';
const l3ServiceWireEnabled = l3ServiceWire || l4TypedPayload;
let applicationJobQueue;
let ApplicationJobQueue;
let resolveApplicationJobQueueConfiguration;
if (l0rServer || l1Permit) {
  require('@zlink-systems/framework');
  ({ ApplicationJobQueue, resolveApplicationJobQueueConfiguration } = require(
    '../../../../languages/node/packages/framework/dist/runtime/host/application-job-queue'
  ));
}
if (l1Permit) {
  applicationJobQueue = new ApplicationJobQueue(resolveApplicationJobQueueConfiguration());
}
if (l2Envelope || l2rEnvelope) rawWire.requireProductionChannelEnvelope();
if (l3ServiceWireEnabled || l3rServiceWire) rawWire.requireProductionServiceWire();
const frameworkWire = process.env.ZLINK_LADDER_L0_FRAMEWORK_CLIENT === '1'
  || process.env.ZLINK_CROSS_FRAMEWORK_WIRE === '1';
let contract;
let createBenchPayloadSerializer;
let Module;
let Injectable;
let Inject;
let NestFactory;
let ZLinkModule;
let zlinkFramework;
let ZLINK_PROTOBUF_CONTENT_TYPE;
if (!lazyFramework) {
  contract = require('../shared/framework-bench-contract');
  if (!jsonBody && !ladderL5ToL7) {
    ({ createBenchPayloadSerializer } = require('../shared/framework-protobuf'));
  }
  require('reflect-metadata');
  ({ Module, Injectable, Inject } = require('@nestjs/common'));
  ({ NestFactory } = require('@nestjs/core'));
  ({ ZLinkModule, zlinkFramework } = require('@zlink-systems/nestjs'));
  if (!jsonBody && !ladderL5ToL7) {
    ({ ZLINK_PROTOBUF_CONTENT_TYPE } = require('@zlink-systems/framework-codec-protobuf/framework'));
  }
  Injectable()(EchoHandler);
  Injectable()(CommandHandler);
  Inject(BENCH_SERVER_METRICS)(EchoHandler, undefined, 0);
  Inject(BENCH_SERVER_METRICS)(CommandHandler, undefined, 0);
}

const endpoint = argValue(argv, '--endpoint', 'tcp://127.0.0.1:5234');
const metricsUrl = argValue(argv, '--metrics-url', 'http://127.0.0.1:5235');
const batch = argInt(argv, '--recv-batch', 256);

const metrics = new BenchServerMetrics();

if (l0Server) {
  const ctx = zlink.createContext();
  const router = zlink.createRouterSocket(ctx);
  const twoRouters = process.env.ZLINK_LADDER_L0_TWO_ROUTERS !== '0';
  const commandRouter = twoRouters ? zlink.createRouterSocket(ctx) : null;
  router.setRoutingId(zlink.RoutingId.from(Buffer.from(
    frameworkWire ? 'bench-server' : ROUTING_IDS.rawRequestServer,
    'ascii'
  )));
  router.options.mandatory = true;
  if (commandRouter !== null) {
    commandRouter.setRoutingId(zlink.RoutingId.from(Buffer.from(ROUTING_IDS.rawCommandServer, 'ascii')));
    commandRouter.options.mandatory = true;
  }
  router.bind(endpoint);
  if (commandRouter !== null) commandRouter.bind(argValue(argv, '--command-endpoint', 'tcp://127.0.0.1:5236'));
  startStatsServer(metricsUrl, metrics, { implementation: 'zlink-framework-node-l0', endpoint });
  const received = new zlink.Received();
  const commandReceived = commandRouter === null ? null : new zlink.Received();
  const echoHandler = new EchoHandler(metrics);
  const commandHandler = new CommandHandler(metrics);
  const IDLE_SPIN_LIMIT = 20000;
  let idleSpins = 0;

  function decodeLadderParts(targetReceived) {
    return l3ServiceWireEnabled
      ? rawWire.decodeProductionServiceRequest(
          targetReceived.parts,
          targetReceived.replyToken !== null
        )
      : { correlation: null, parts: targetReceived.parts };
  }

  function closeLadderParts(decoded) {
    if (l3ServiceWireEnabled) {
      for (const part of decoded.parts) part.close();
    }
  }

  function ladderReplyParts(channelHeader, payload) {
    if (l4TypedPayload) {
      return rawWire.encodeProductionTypedChannelReply(channelHeader, { body: payload });
    }
    return l2Envelope || l3ServiceWireEnabled
      ? rawWire.encodeProductionProtobufChannelReply(channelHeader, payload)
      : [RESPONSE_ENVELOPE, encodeBenchPayloadMessage(payload)];
  }

  function submitLadderReply(targetReceived, decoded, payload, channelHeader) {
    const replyParts = ladderReplyParts(channelHeader, payload);
    if (l3ServiceWireEnabled) {
      const reply = rawWire.encodeProductionServiceReply(decoded.correlation, replyParts);
      replyParts[1].close?.();
      targetReceived.reply().message(reply.header).message(reply.frame).submit();
      return;
    }
    targetReceived.reply().message(replyParts[0]).message(replyParts[1]).submit();
  }

  function frameworkResponseHeader(bytes) {
    const header = JSON.parse(bytes.subarray(1).toString('utf8'));
    header.kind = 2;
    return Buffer.concat([Buffer.from([0xf2]), Buffer.from(JSON.stringify(header), 'utf8')]);
  }

  function pump(socket, targetReceived, label, permit) {
    const limit = permit === undefined ? batch : 1;
    const acceptsRequests = label === 'request';
    let handled = 0;
    while (handled < limit) {
      let hasMessage;
      try {
        hasMessage = socket.recv(targetReceived, zlink.RecvFlags.DontWait);
      } catch (error) {
        if (!(error instanceof zlink.RecvError && error.result === zlink.RecvResult.NoData)) {
          metrics.recordError();
          console.error(`ladder ${l1Permit ? 'L1' : 'L0'} ${label} recv failed: ${error.message}`);
        }
      } finally {
        if (!hasMessage) permit?.releaseUnqueued();
      }
      if (!hasMessage) break;
      handled += 1;

      let decoded;
      try {
        decoded = decodeLadderParts(targetReceived);
        const parts = decoded.parts;
        const channelHeader = l2Envelope || l3ServiceWireEnabled
          ? rawWire.decodeProductionChannelHeader(parts)
          : null;
        const header = acceptsRequests && frameworkWire ? parts[0].data() : null;
        const payload = l4TypedPayload
          ? rawWire.decodeProductionTypedPayload(parts[parts.length - 1].data(), channelHeader)
          : decodeBenchPayloadBody(parts[parts.length - 1].data());
        if (payload === null) throw new Error('invalid benchmark payload');
        const isRequest = acceptsRequests && targetReceived.replyToken !== null;
        const handler = isRequest ? echoHandler : commandHandler;
        permit?.markApplicationQueued();
        permit?.releaseBeforeHandler();
        handler.handleL0(payload);
        if (isRequest) {
          if (l3ServiceWireEnabled) submitLadderReply(targetReceived, decoded, payload, channelHeader);
          else {
            const reply = l2Envelope
              ? ladderReplyParts(channelHeader, payload)
              : [frameworkWire ? frameworkResponseHeader(header) : RESPONSE_ENVELOPE,
                encodeBenchPayloadMessage(payload)];
            targetReceived.reply().message(reply[0]).message(reply[1]).submit();
          }
        }
      } catch (error) {
        metrics.recordError();
        console.error(`ladder ${l1Permit ? 'L1' : 'L0'} ${label} handler failed: ${error.message}`);
      } finally {
        try {
          if (decoded !== undefined) closeLadderParts(decoded);
        } finally {
          if (permit !== undefined && !permit.isReleased) permit.releaseAfterInternalProcessing();
        }
      }
    }
    return handled;
  }

  async function runPermittedPump(socket, targetReceived, label, signal) {
    const { setImmediate: immediate, setTimeout: delay } = require('node:timers/promises');
    let idleSpins = 0;
    while (!signal.aborted) {
      let handled = 0;
      while (handled < batch) {
        let permit;
        try {
          permit = await applicationJobQueue.acquire(signal, 'remote');
        } catch (error) {
          if (signal.aborted && error === signal.reason) return;
          throw error;
        }
        if (signal.aborted) {
          permit.releaseUnqueued();
          return;
        }
        if (pump(socket, targetReceived, label, permit) === 0) break;
        handled += 1;
      }
      idleSpins = handled > 0 ? 0 : idleSpins + 1;
      if (idleSpins < IDLE_SPIN_LIMIT) await immediate();
      else await delay(1);
    }
  }

  function schedulePump() {
    const handled = pump(router, received, 'request')
      + (commandRouter === null ? 0 : pump(commandRouter, commandReceived, 'command'));
    if (handled > 0) {
      idleSpins = 0;
      setImmediate(schedulePump);
      return;
    }
    idleSpins += 1;
    if (idleSpins < IDLE_SPIN_LIMIT) setImmediate(schedulePump);
    else setTimeout(schedulePump, 1);
  }

  function close(exitCode) {
    router.close();
    if (commandRouter !== null) commandRouter.close();
    ctx.close();
    process.exit(exitCode);
  }

  process.stderr.write(`[framework-server-l0] endpoint=${endpoint} stats=${metricsUrl}\n`);
  if (l1Permit) {
    const shutdown = new AbortController();
    // A capacity wait suspends only the socket that requested the permit.
    const pumps = [runPermittedPump(router, received, 'request', shutdown.signal)];
    if (commandRouter !== null) {
      pumps.push(runPermittedPump(commandRouter, commandReceived, 'command', shutdown.signal));
    }
    process.once('SIGTERM', () => shutdown.abort());
    void Promise.all(pumps).then(
      () => close(0),
      async (error) => {
        shutdown.abort();
        await Promise.allSettled(pumps);
        console.error(`ladder L1 pump failed: ${error.message}`);
        close(1);
      }
    );
  } else {
    process.once('SIGTERM', () => close(0));
    setImmediate(schedulePump);
  }
} else {
const packetName = jsonBody ? 'BenchGameMessage' : contract.PACKET_NAME;
const requestHandler = jsonBody
  ? class {
      async handle(request) {
        metrics.recordGamePayload(request);
        return request;
      }
    }
  : EchoHandler;
const sendHandler = jsonBody
  ? class {
      async handle(message) {
        metrics.recordGamePayload(message);
        return undefined;
      }
    }
  : CommandHandler;
if (jsonBody) {
  const gamePayload = require('../shared/game-payload');
  Injectable()(requestHandler);
  Injectable()(sendHandler);
  requestHandler.messageType = gamePayload.GameMessage;
  sendHandler.messageType = gamePayload.GameMessage;
}
class BenchServerModule {}
Module({
  imports: [
    ZLinkModule.forRootFactory({
      inject: [],
      useFactory: () => {
        const builder = zlinkFramework();
        if (!jsonBody && !ladderL5ToL7) {
          builder.codecs().use({
            register: (codecs) => {
              codecs.addSerializer(ZLINK_PROTOBUF_CONTENT_TYPE, createBenchPayloadSerializer());
            }
          });
        }
        const mesh = builder.addRouteMesh(contract.MESH_NAME)
          .listen(endpoint)
          .routingId(contract.SERVER_ROUTING_ID);
        mesh.addRequestHandler(packetName, requestHandler);
        mesh.addSendHandler(packetName, sendHandler);
        return builder.build();
      }
    })
  ],
  providers: [
    { provide: BENCH_SERVER_METRICS, useValue: metrics }
  ]
})(BenchServerModule);

(async () => {
  const app = await NestFactory.createApplicationContext(BenchServerModule, {
    logger: false,
    abortOnError: false
  });
  startStatsServer(metricsUrl, metrics, {
    implementation: jsonBody ? 'zlink-framework-node-json' : 'zlink-framework-node',
    host: '@zlink-systems/nestjs',
    codec: jsonBody ? 'framework-default-typed-json'
      : ladderL5ToL7 ? 'framework-json-v1' : 'framework-codec-protobuf',
    endpoint
  });
  process.stderr.write(`[framework-server] endpoint=${endpoint} stats=${metricsUrl}\n`);
  process.on('SIGTERM', async () => {
    await app.close();
    process.exit(0);
  });
})().catch((error) => {
  console.error(`framework server failed: ${error && error.stack}`);
  process.exit(1);
});
}
