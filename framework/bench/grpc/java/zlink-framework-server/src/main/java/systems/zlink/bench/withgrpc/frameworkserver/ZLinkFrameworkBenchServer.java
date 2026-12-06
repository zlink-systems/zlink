/* SPDX-License-Identifier: MPL-2.0 */

package systems.zlink.bench.withgrpc.frameworkserver;

import org.springframework.boot.WebApplicationType;
import org.springframework.boot.autoconfigure.SpringBootApplication;
import org.springframework.boot.builder.SpringApplicationBuilder;
import org.springframework.context.annotation.Bean;

import systems.zlink.bench.withgrpc.shared.Args;
import systems.zlink.bench.withgrpc.shared.BenchContract;
import systems.zlink.bench.withgrpc.shared.BenchGamePayload;
import systems.zlink.bench.withgrpc.shared.BenchServerMetrics;
import systems.zlink.bench.withgrpc.shared.BenchTypedPayload;
import systems.zlink.bench.withgrpc.shared.BenchStatsServer;
import systems.zlink.bench.withgrpc.shared.MeasurementTiming;
import systems.zlink.bench.withgrpc.shared.RawWire;
import systems.zlink.contracts.core.Context;
import systems.zlink.contracts.core.RoutingId;
import systems.zlink.contracts.core.Zlink;
import systems.zlink.contracts.errors.ZlinkRecvException;
import systems.zlink.contracts.messaging.Message;
import systems.zlink.contracts.messaging.Received;
import systems.zlink.contracts.sockets.RecvFlags;
import systems.zlink.contracts.sockets.RecvResult;
import systems.zlink.contracts.sockets.RouterSocket;
import systems.zlink.framework.configuration.ZLinkApplicationJobQueueProfile;
import systems.zlink.framework.runtime.internal.dispatch.ZLinkApplicationJobQueue;
import systems.zlink.framework.runtime.internal.service.ZLinkFrameworkMultipartView;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceM6AWireCodec;
import systems.zlink.framework.runtime.messaging.ZLinkChannelEnvelope;
import systems.zlink.framework.runtime.messaging.ZLinkJsonMessageSerializer;
import systems.zlink.framework.runtime.messaging.ZLinkMessagePayloads;
import systems.zlink.framework.runtime.messaging.ZLinkPayloadEncoding;

import java.nio.ByteBuffer;
import java.util.OptionalLong;
import java.util.concurrent.CancellationException;
import systems.zlink.framework.codecs.protobuf.ZLinkProtobufCodec;
import systems.zlink.framework.configuration.ZLinkUnhandledDispatchAction;
import systems.zlink.framework.spring.EnableZLinkFramework;
import systems.zlink.framework.spring.ZLinkFrameworkConfigurer;

/**
 * {@code zlink-framework-<lang>} server, java row.
 *
 * <p>RouteMesh ROUTER&lt;-&gt;ROUTER with node-direct request and send handlers. The host is the
 * Spring Boot starter, which is the public way to stand up {@code zlink-framework-core} -- the
 * analogue of .NET's {@code Zlink.Framework.AspNetCore} and node's {@code @zlink-systems/nestjs}.
 * No internal package of the framework is touched (G4).
 */
@EnableZLinkFramework
@SpringBootApplication(proxyBeanMethods = false)
public class ZLinkFrameworkBenchServer {
    private static final ZLinkChannelEnvelope.PreparedNames CHANNEL_NAMES =
            new ZLinkChannelEnvelope.PreparedNames(BenchContract.CHANNEL_NAME, null, null);
    private static final ZLinkChannelEnvelope.PreparedNames MESSAGE_NAMES =
            new ZLinkChannelEnvelope.PreparedNames(
                    null, "BenchPayload", "application/x-protobuf");
    private static final ZLinkServiceM6AWireCodec SERVICE_WIRE =
            new ZLinkServiceM6AWireCodec();
    private static final ZLinkChannelEnvelope.PreparedNames LADDER_PAYLOAD_NAMES =
            new ZLinkChannelEnvelope.PreparedNames(
                    null, "BenchTypedPayload", "application/json");
    // These are handed to the context as @Bean METHODS, not as singletons registered
    // on the bean factory. A registered singleton has an instance but no bean
    // DEFINITION, and the framework's Spring handler factory asks whether each
    // constructor dependency is a prototype -- a question that can only be answered
    // from a definition. A handler that depends on a registered singleton therefore
    // cannot be constructed, and the dispatcher swallows that failure silently: the
    // send is traced received/admitted/dispatched, the sender is told it succeeded,
    // and the handler never runs. This wiring is what makes the send row measurable.
    private static final BenchServerMetrics METRICS = new BenchServerMetrics();
    private static volatile String listenEndpoint = "tcp://127.0.0.1:5254";
    private static volatile boolean jsonImplementation;

    public static void main(String[] args) throws Exception {
        MeasurementTiming.initialize();
        String endpoint = Args.value(args, "--endpoint", "tcp://127.0.0.1:5254");
        String metricsUrl = Args.value(args, "--metrics-url", "http://127.0.0.1:5255");
        jsonImplementation =
                "zlink-framework-java-json"
                        .equals(Args.value(args, "--implementation", "zlink-framework-java"));
        BenchServerMetrics metrics = METRICS;
        listenEndpoint = endpoint;

        if (ladderMode()) {
            runLadderL0(endpoint, metricsUrl, metrics);
            return;
        }

        try (var context =
                new SpringApplicationBuilder(ZLinkFrameworkBenchServer.class)
                        .web(WebApplicationType.NONE)
                        .bannerMode(org.springframework.boot.Banner.Mode.OFF)
                        .run(args)) {

            var stats =
                    BenchStatsServer.start(
                            metricsUrl,
                            metrics,
                            "{\"implementation\":\""
                                    + (jsonImplementation
                                            ? "zlink-framework-java-json"
                                            : "zlink-framework-java")
                                    + "\","
                                    + "\"host\":\"zlink-framework-spring-boot-starter\","
                                    + "\"codec\":\""
                                    + ((jsonImplementation || System.getenv("ZLINK_BENCH_LADDER_L5_7") != null)
                                            ? "default-typed-json"
                                            : "zlink-framework-codec-protobuf")
                                    + "\","
                                    + "\"endpoint\":\""
                                    + endpoint
                                    + "\"}");
            try {
                System.err.println(
                        "[framework-server] endpoint=" + endpoint + " stats=" + metricsUrl);
                if (System.in.read() < 0) {
                    Thread.currentThread().join();
                }
            } finally {
                stats.stop(0);
            }
        }
    }

    /** Ladder L0/L1: binding-shaped owner loop and direct fixed handler. */
    private static void runLadderL0(
            String endpoint, String metricsUrl, BenchServerMetrics metrics) throws Exception {
        try (Context context = Zlink.createContext();
                RouterSocket router = context.createRouterSocket()) {
            router.setRoutingId(RoutingId.from(BenchContract.SERVER_ROUTING_ID));
            router.options().mandatory(true);
            router.bind(endpoint);
            boolean permitsEnabled = System.getenv("ZLINK_BENCH_LADDER_L1") != null
                    || System.getenv("ZLINK_BENCH_LADDER_L2") != null
                    || System.getenv("ZLINK_BENCH_LADDER_L3") != null
                    || System.getenv("ZLINK_BENCH_LADDER_L4") != null;
            ZLinkApplicationJobQueue permits = permitsEnabled
                    ? new ZLinkApplicationJobQueue(
                            ZLinkApplicationJobQueueProfile.BALANCED,
                            OptionalLong.empty(),
                            ZLinkApplicationJobQueue.productionProcessorCandidates(null))
                    : null;
            var stats = BenchStatsServer.start(
                    metricsUrl,
                    metrics,
                    "{\"implementation\":\"zlink-framework-java-ladder\","
                            + "\"shape\":\"binding receive and protobuf reply\","
                            + "\"endpoint\":\"" + endpoint + "\"}");
            Thread owner = new Thread(
                    () -> pumpLadderL0(router, metrics, permits), "bench-framework-ladder-owner");
            owner.setDaemon(true);
            try {
                owner.start();
                System.err.println("[framework-l0] endpoint=" + endpoint
                        + " stats=" + metricsUrl);
                if (System.in.read() < 0) {
                    Thread.currentThread().join();
                }
            } finally {
                if (permits != null) {
                    permits.close();
                }
                context.shutdown();
                owner.join();
                stats.stop(0);
            }
        }
    }

    private static void pumpLadderL0(
            RouterSocket router, BenchServerMetrics metrics, ZLinkApplicationJobQueue permits) {
        try (Received received = new Received()) {
            while (true) {
                ZLinkApplicationJobQueue.Permit permit = null;
                try {
                    if (permits != null) {
                        // This thread owns only the ingress ROUTER. The sender drives completions.
                        permit = permits.acquireBlocking(
                                ZLinkApplicationJobQueue.Origin.REMOTE);
                    }
                    if (!router.recv(received, RecvFlags.NONE)) {
                        continue;
                    }
                    handleLadderL0(received, metrics, permit);
                } catch (ZlinkRecvException failure) {
                    if (failure.getResult() == RecvResult.TERMINATED) {
                        return;
                    }
                    if (failure.getResult() != RecvResult.NO_DATA) {
                        metrics.recordError();
                        System.err.println("L0 receive failed: " + failure);
                    }
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    return;
                } catch (CancellationException queueClosed) {
                    return;
                } catch (RuntimeException failure) {
                    metrics.recordError();
                    System.err.println("L0 owner failed: " + failure);
                } finally {
                    if (permit != null) {
                        permit.abandonReservation();
                    }
                }
            }
        }
    }

    private static boolean ladderMode() {
        return System.getenv("ZLINK_BENCH_LADDER_L0") != null
                || System.getenv("ZLINK_BENCH_LADDER_L1") != null
                || System.getenv("ZLINK_BENCH_LADDER_L2") != null
                || System.getenv("ZLINK_BENCH_LADDER_L3") != null
                || System.getenv("ZLINK_BENCH_LADDER_L4") != null;
    }

    private static void handleLadderL0(
            Received received, BenchServerMetrics metrics, ZLinkApplicationJobQueue.Permit permit) {
        if (System.getenv("ZLINK_BENCH_LADDER_L4") != null) {
            handleLadderL4(received, metrics, permit);
            return;
        }
        if (System.getenv("ZLINK_BENCH_LADDER_L3") != null) {
            handleLadderL3(received, metrics, permit);
            return;
        }
        var parts = received.parts();
        if (parts.isEmpty()) {
            metrics.recordError();
            return;
        }
        ZLinkChannelEnvelope.Header requestHeader = null;
        if (System.getenv("ZLINK_BENCH_LADDER_L2") != null) {
            requestHeader = ZLinkChannelEnvelope.decodeHeader(
                    parts.getFirst().dataBuffer(), false);
            int expectedKind = received.replyToken().isPresent()
                    ? ZLinkChannelEnvelope.KIND_REQUEST
                    : ZLinkChannelEnvelope.KIND_COMMAND;
            if (requestHeader.kind() != expectedKind
                    || !BenchContract.CHANNEL_NAME.equals(requestHeader.channelName())
                    || !"BenchPayload".equals(requestHeader.messageName())
                    || !"application/x-protobuf".equals(requestHeader.contentType())) {
                metrics.recordError();
                return;
            }
        }
        var body = RawWire.decodeBenchPayloadBody(parts.getLast().dataBuffer());
        if (body == null) {
            metrics.recordError();
            return;
        }
        enterLadderHandler(metrics, body, permit);
        if (received.replyToken().isPresent()) {
            if (requestHeader != null) {
                replyLadderL2(received, requestHeader, body);
            } else {
                try (Message header = Message.from(RawWire.RESPONSE_ENVELOPE);
                        Message replyBody = RawWire.encodeBenchPayloadMessage(body)) {
                    received.reply().message(header).message(replyBody).submit();
                }
            }
        }
    }

    private static void enterLadderHandler(
            BenchServerMetrics metrics, ByteBuffer body, ZLinkApplicationJobQueue.Permit permit) {
        if (permit != null) {
            permit.handlerStarted();
        }
        metrics.record(body);
    }

    private static void replyLadderL2(
            Received received, ZLinkChannelEnvelope.Header requestHeader, ByteBuffer body) {
        var replyBody = ZLinkFrameworkMultipartView.owned(
                RawWire.encodeBenchPayloadMessage(body));
        java.util.List<Message> replyParts;
        try {
            replyParts = ZLinkChannelEnvelope.encode(
                    ZLinkChannelEnvelope.reply(requestHeader),
                    replyBody,
                    CHANNEL_NAMES,
                    MESSAGE_NAMES,
                    MESSAGE_NAMES);
        } catch (RuntimeException | Error failure) {
            replyBody.close();
            throw failure;
        }
        try {
            received.reply().message(replyParts.get(0)).message(replyParts.get(1)).submit();
        } finally {
            ZLinkFrameworkMultipartView.closeAll(replyParts);
        }
    }

    private static void handleLadderL4(
            Received received, BenchServerMetrics metrics, ZLinkApplicationJobQueue.Permit permit) {
        var wireParts = received.parts();
        if (wireParts.size() != 2) {
            metrics.recordError();
            return;
        }
        long correlation = 0;
        try {
            if (received.replyToken().isPresent()) {
                var serviceHeader = SERVICE_WIRE.decodeChannelRequestHeader(
                        wireParts.getFirst().toByteArray());
                if (!BenchContract.CHANNEL_NAME.equals(serviceHeader.channelName())) {
                    metrics.recordError();
                    return;
                }
                correlation = serviceHeader.correlation();
            } else if (!BenchContract.CHANNEL_NAME.equals(
                    SERVICE_WIRE.decodeChannelSendHeader(wireParts.getFirst().toByteArray()))) {
                metrics.recordError();
                return;
            }
        } catch (RuntimeException invalid) {
            metrics.recordError();
            return;
        }
        final long replyCorrelation = correlation;
        try (var parts = ZLinkServiceM6AWireCodec.decodeFrameworkMultipartFrameView(
                wireParts.get(1).dataBuffer())) {
            if (parts.size() != 2) {
                metrics.recordError();
                return;
            }
            var header = ZLinkChannelEnvelope.decodeHeader(parts.getFirst().dataBuffer(), false);
            int expectedKind = received.replyToken().isPresent()
                    ? ZLinkChannelEnvelope.KIND_REQUEST
                    : ZLinkChannelEnvelope.KIND_COMMAND;
            if (header.kind() != expectedKind
                    || !BenchContract.CHANNEL_NAME.equals(header.channelName())
                    || !"BenchTypedPayload".equals(header.messageName())
                    || !"application/json".equals(header.contentType())) {
                metrics.recordError();
                return;
            }
            BenchTypedPayload payload = ZLinkMessagePayloads.deserialize(
                    TypedJsonHolder.SERIALIZER,
                    parts.getLast().dataBuffer(), BenchTypedPayload.class);
            if (payload.body() == null) {
                metrics.recordError();
                return;
            }
            var body = java.nio.ByteBuffer.wrap(payload.body());
            enterLadderHandler(metrics, body, permit);
            if (received.replyToken().isPresent()) {
                var responseBody = ZLinkPayloadEncoding.encodeMessage(
                        TypedJsonHolder.SERIALIZER, payload, "application/json");
                var responseParts = ZLinkChannelEnvelope.encode(
                        ZLinkChannelEnvelope.reply(header),
                        responseBody,
                        CHANNEL_NAMES,
                        LADDER_PAYLOAD_NAMES,
                        LADDER_PAYLOAD_NAMES);
                try (Message framed = ZLinkServiceM6AWireCodec
                                .encodeFrameworkMultipartMessage(responseParts);
                        Message serviceHeader = Message.from(
                                SERVICE_WIRE.encodeReplyHeader(replyCorrelation, 0, 0))) {
                    received.reply().message(serviceHeader).message(framed).submit();
                } finally {
                    ZLinkFrameworkMultipartView.closeAll(responseParts);
                    responseBody.close();
                }
            }
        }
    }

    private static final class TypedJsonHolder {
        private static final ZLinkJsonMessageSerializer SERIALIZER =
                new ZLinkJsonMessageSerializer();
    }

    private static void handleLadderL3(
            Received received, BenchServerMetrics metrics, ZLinkApplicationJobQueue.Permit permit) {
        var wireParts = received.parts();
        if (wireParts.size() != 2) {
            metrics.recordError();
            return;
        }
        long correlation = 0;
        try {
            if (received.replyToken().isPresent()) {
                var serviceHeader = SERVICE_WIRE.decodeChannelRequestHeader(
                        wireParts.getFirst().toByteArray());
                if (!BenchContract.CHANNEL_NAME.equals(serviceHeader.channelName())) {
                    metrics.recordError();
                    return;
                }
                correlation = serviceHeader.correlation();
            } else if (!BenchContract.CHANNEL_NAME.equals(
                    SERVICE_WIRE.decodeChannelSendHeader(wireParts.getFirst().toByteArray()))) {
                metrics.recordError();
                return;
            }
        } catch (RuntimeException invalid) {
            metrics.recordError();
            return;
        }
        final long replyCorrelation = correlation;
        try (var parts = ZLinkServiceM6AWireCodec.decodeFrameworkMultipartFrameView(
                wireParts.get(1).dataBuffer())) {
            if (parts.size() != 2) {
                metrics.recordError();
                return;
            }
            var header = ZLinkChannelEnvelope.decodeHeader(parts.getFirst().dataBuffer(), false);
            int expectedKind = received.replyToken().isPresent()
                    ? ZLinkChannelEnvelope.KIND_REQUEST
                    : ZLinkChannelEnvelope.KIND_COMMAND;
            if (header.kind() != expectedKind
                    || !BenchContract.CHANNEL_NAME.equals(header.channelName())
                    || !"BenchPayload".equals(header.messageName())
                    || !"application/x-protobuf".equals(header.contentType())) {
                metrics.recordError();
                return;
            }
            var body = RawWire.decodeBenchPayloadBody(parts.getLast().dataBuffer());
            if (body == null) {
                metrics.recordError();
                return;
            }
            enterLadderHandler(metrics, body, permit);
            if (received.replyToken().isPresent()) {
                var responseBody = ZLinkFrameworkMultipartView.owned(
                        RawWire.encodeBenchPayloadMessage(body));
                java.util.List<Message> responseParts;
                try {
                    responseParts = ZLinkChannelEnvelope.encode(
                            ZLinkChannelEnvelope.reply(header),
                            responseBody,
                            CHANNEL_NAMES,
                            MESSAGE_NAMES,
                            MESSAGE_NAMES);
                } catch (RuntimeException | Error failure) {
                    responseBody.close();
                    throw failure;
                }
                try (Message framed = ZLinkServiceM6AWireCodec.encodeFrameworkMultipartMessage(
                                responseParts);
                        Message serviceHeader = Message.from(
                                SERVICE_WIRE.encodeReplyHeader(replyCorrelation, 0, 0))) {
                    received.reply().message(serviceHeader).message(framed).submit();
                } finally {
                    ZLinkFrameworkMultipartView.closeAll(responseParts);
                }
            }
        }
    }

    /** Carries the listen endpoint into the configurer without a system property. */
    public record BenchEndpoint(String value) {}

    @Bean
    BenchServerMetrics benchMetrics() {
        return METRICS;
    }

    @Bean
    BenchEndpoint benchEndpoint() {
        return new BenchEndpoint(listenEndpoint);
    }

    @Bean
    ZLinkFrameworkConfigurer benchFramework(BenchEndpoint endpoint) {
        return options -> {
            boolean ladderL5To7 = System.getenv("ZLINK_BENCH_LADDER_L5_7") != null;
            if (!jsonImplementation && !ladderL5To7) {
                options.codecs().use(ZLinkProtobufCodec.defaultCodec());
            }
            // A send that finds no handler is dropped silently by default, which
            // would reach the client as a throughput of zero with no explanation.
            // G3 counts what the SERVER received, so the server has to say when it
            // received something it could not dispatch.
            if (System.getenv("BENCH_FLOW_TRACE") != null) {
                options.configureDispatch()
                        .messageFlow(
                                systems.zlink.framework.configuration.ZLinkMessageFlowLogMode
                                        .NORMAL);
            }
            if (System.getenv("BENCH_DISPATCH_PROBE") != null) {
                options.useFilter(BenchDispatchProbeFilter.class);
            }
            options.configureDispatch()
                    .unhandled()
                    .setSend(ZLinkUnhandledDispatchAction.LOG_AND_DROP);
            var mesh =
                    options.addRouteMesh(BenchContract.MESH_NAME)
                            .listen(endpoint.value())
                            .setRoutingId(RoutingId.from(BenchContract.SERVER_ROUTING_ID));
            if (ladderL5To7) {
                mesh.addRouteRequestHandler(
                                BenchTypedEchoHandler.class,
                                BenchTypedPayload.class,
                                BenchTypedPayload.class)
                        .addRouteSendHandler(
                                BenchTypedCommandHandler.class, BenchTypedPayload.class);
            } else if (jsonImplementation) {
                mesh.addRouteRequestHandler(
                                BenchGameEchoHandler.class,
                                BenchGamePayload.class,
                                BenchGamePayload.class)
                        .addRouteSendHandler(BenchGameCommandHandler.class, BenchGamePayload.class);
            } else {
                mesh.addRouteRequestHandler(
                                BenchEchoHandler.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class)
                        .addRouteSendHandler(
                                BenchCommandHandler.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class);
            }
            // Kotlin reuses this server and still addresses the channel. Both public
            // namespaces use the same handlers, codec and metrics.
            if (!jsonImplementation && !ladderL5To7) {
                mesh.channelName(BenchContract.CHANNEL_NAME)
                        .server()
                        .addRequestHandler(
                                BenchEchoHandler.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class)
                        .addRouteSendHandler(
                                BenchCommandHandler.class,
                                systems.zlink.bench.withgrpc.proto.BenchPayload.class);
            }
        };
    }

    @Bean
    BenchDispatchProbeFilter benchDispatchProbeFilter() {
        return new BenchDispatchProbeFilter();
    }

    @Bean
    BenchEchoHandler benchEchoHandler(BenchServerMetrics metrics) {
        return new BenchEchoHandler(metrics);
    }

    @Bean
    BenchCommandHandler benchCommandHandler(BenchServerMetrics metrics) {
        return new BenchCommandHandler(metrics);
    }

    @Bean
    BenchTypedEchoHandler benchTypedEchoHandler(BenchServerMetrics metrics) {
        return new BenchTypedEchoHandler(metrics);
    }

    @Bean
    BenchTypedCommandHandler benchTypedCommandHandler(BenchServerMetrics metrics) {
        return new BenchTypedCommandHandler(metrics);
    }

    @Bean
    BenchGameEchoHandler benchGameEchoHandler(BenchServerMetrics metrics) {
        return new BenchGameEchoHandler(metrics);
    }

    @Bean
    BenchGameCommandHandler benchGameCommandHandler(BenchServerMetrics metrics) {
        return new BenchGameCommandHandler(metrics);
    }
}
