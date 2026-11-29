package systems.zlink.framework.runtime;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;

import org.junit.jupiter.api.Test;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.contracts.core.Zlink;
import systems.zlink.framework.actors.ZLinkActor;
import systems.zlink.framework.runtime.binding.ZLinkJavaBackendAdapterFactory;
import systems.zlink.framework.runtime.configuration.DefaultZLinkFrameworkOptions;
import systems.zlink.framework.runtime.host.ZLinkFrameworkRuntime;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryLocationStore;
import systems.zlink.framework.spots.ZLinkEntrySpot;
import systems.zlink.framework.spots.ZLinkEntrySpotContext;
import systems.zlink.framework.spots.ZLinkInstanceSpot;
import systems.zlink.framework.spots.ZLinkInstanceSpotContext;
import systems.zlink.framework.spots.ZLinkSpotRequestHandler;

import java.time.Duration;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

final class InstanceSpotCreatingWaitIntegrationTest {
    // A caller that still waits after this window did not take a new placement.
    private static final long CREATING_WAIT_OBSERVATION_MILLIS = 100;

    @Test
    void requestObservedDuringInstanceCreationWaitsForTheSameAttempt() throws Exception {
        Zlink.version();
        GatedCreationSpot.entered = new CompletableFuture<>();
        GatedCreationSpot.release = new CompletableFuture<>();
        GatedCreationSpot.initializations.set(0);
        CreationEntrySpotOne.start = new CompletableFuture<>();
        CreationEntrySpotOne.reply = new CompletableFuture<>();
        CreationEntrySpotTwo.start = new CompletableFuture<>();
        CreationEntrySpotTwo.reply = new CompletableFuture<>();
        String suffix = Long.toUnsignedString(System.nanoTime(), 36);
        var store = new ZLinkInMemoryLocationStore();
        var firstOptions = gatedCreationNode(store, "creating-first-" + suffix, true);
        var secondOptions = gatedCreationNode(store, "creating-second-" + suffix, false);

        try (ZLinkFrameworkRuntime first =
                        RuntimeTestSupport.startFixedRidFramework(
                                firstOptions, new ZLinkJavaBackendAdapterFactory());
                ZLinkFrameworkRuntime second =
                        RuntimeTestSupport.startFixedRidFramework(
                                secondOptions, new ZLinkJavaBackendAdapterFactory())) {
            awaitPeersReady(first, second, "creating-first-" + suffix, "creating-second-" + suffix);
            String spotId = "creating-" + suffix;
            CreationEntrySpotOne.spotId = spotId;
            try {
                CreationEntrySpotOne.start.complete(null);
                GatedCreationSpot.entered.get(5, TimeUnit.SECONDS);
                CreationEntrySpotTwo.spotId = spotId;
                CreationEntrySpotTwo.start.complete(null);
                Thread.sleep(CREATING_WAIT_OBSERVATION_MILLIS);
                assertFalse(
                        CreationEntrySpotTwo.reply.isDone(),
                        "the caller that observed Creating must wait for the active attempt");
            } finally {
                GatedCreationSpot.release.complete(null);
            }
            assertEquals("ready", CreationEntrySpotOne.reply.get(5, TimeUnit.SECONDS));
            assertEquals("ready", CreationEntrySpotTwo.reply.get(5, TimeUnit.SECONDS));
            assertEquals(1, GatedCreationSpot.initializations.get());
        }
    }

    private static DefaultZLinkFrameworkOptions gatedCreationNode(
            ZLinkInMemoryLocationStore store, String rid, boolean first) {
        var options = new DefaultZLinkFrameworkOptions();
        options.addLocationStore(store);
        options.addRelocationStore(new InMemoryRelocationStore());
        options.configureLocations().setPollingInterval(Duration.ofMillis(20));
        var mesh =
                options.addRouteMesh("game")
                        .listen("tcp://127.0.0.1:0")
                        .setRoutingId(RoutingId.from(rid))
                        .objects();
        var server = mesh.server();
        server.addInstanceSpotFactory(
                "GatedCreationSpot",
                GatedCreationSpot.class,
                factory -> factory.disableRelocation());
        server.addEntrySpot(first ? CreationEntrySpotOne.class : CreationEntrySpotTwo.class);
        return options;
    }

    private record GatedCreationRequest() {}

    public static final class GatedCreationSpot implements ZLinkInstanceSpot {
        static volatile CompletableFuture<Void> entered = new CompletableFuture<>();
        static volatile CompletableFuture<Void> release = new CompletableFuture<>();
        static final AtomicInteger initializations = new AtomicInteger();
        private final ZLinkInstanceSpotContext context;

        public GatedCreationSpot(ZLinkInstanceSpotContext context) {
            this.context = context;
        }

        @Override
        public ZLinkInstanceSpotContext context() {
            return context;
        }

        @Override
        public void configure() {
            context.handlers().addPacket(GatedCreationHandler.class);
        }

        @Override
        public CompletionStage<Void> onInitialize() {
            initializations.incrementAndGet();
            entered.complete(null);
            return release;
        }
    }

    public static final class GatedCreationHandler
            implements ZLinkSpotRequestHandler<GatedCreationSpot, GatedCreationRequest, String> {
        @Override
        public CompletionStage<String> handle(
                GatedCreationSpot spot, GatedCreationRequest request) {
            return CompletableFuture.completedFuture("ready");
        }
    }

    private abstract static class CreationEntrySpotBase implements ZLinkEntrySpot<ZLinkActor> {
        private final ZLinkEntrySpotContext context;

        CreationEntrySpotBase(ZLinkEntrySpotContext context) {
            this.context = context;
        }

        abstract CompletableFuture<Void> startSignal();

        abstract CompletableFuture<String> reply();

        abstract String spotId();

        @Override
        public ZLinkEntrySpotContext context() {
            return context;
        }

        @Override
        public CompletionStage<Void> onJoinedActor(ZLinkActor actor) {
            return CompletableFuture.completedFuture(null);
        }

        @Override
        public CompletionStage<Void> onLeaveActor(ZLinkActor actor) {
            return CompletableFuture.completedFuture(null);
        }

        @Override
        public CompletionStage<Void> onInitialize() {
            startSignal()
                    .thenCompose(
                            ignored ->
                                    context.outbound()
                                            .requestToSpot(spotId(), new GatedCreationRequest())
                                            .instanceSpot("GatedCreationSpot")
                                            .inMesh("game")
                                            .timeout(Duration.ofSeconds(10))
                                            .submit(String.class))
                    .whenComplete(
                            (value, failure) -> {
                                if (failure == null) {
                                    reply().complete(value);
                                } else {
                                    reply().completeExceptionally(failure);
                                }
                            });
            return CompletableFuture.completedFuture(null);
        }
    }

    public static final class CreationEntrySpotOne extends CreationEntrySpotBase {
        static volatile CompletableFuture<Void> start = new CompletableFuture<>();
        static volatile CompletableFuture<String> reply = new CompletableFuture<>();
        static volatile String spotId;

        public CreationEntrySpotOne(ZLinkEntrySpotContext context) {
            super(context);
        }

        @Override
        CompletableFuture<Void> startSignal() {
            return start;
        }

        @Override
        CompletableFuture<String> reply() {
            return reply;
        }

        @Override
        String spotId() {
            return spotId;
        }
    }

    public static final class CreationEntrySpotTwo extends CreationEntrySpotBase {
        static volatile CompletableFuture<Void> start = new CompletableFuture<>();
        static volatile CompletableFuture<String> reply = new CompletableFuture<>();
        static volatile String spotId;

        public CreationEntrySpotTwo(ZLinkEntrySpotContext context) {
            super(context);
        }

        @Override
        CompletableFuture<Void> startSignal() {
            return start;
        }

        @Override
        CompletableFuture<String> reply() {
            return reply;
        }

        @Override
        String spotId() {
            return spotId;
        }
    }

    private static void awaitPeersReady(
            ZLinkFrameworkRuntime source,
            ZLinkFrameworkRuntime target,
            String sourceRid,
            String targetRid)
            throws Exception {
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5);
        while (!peerReady(source, targetRid) || !peerReady(target, sourceRid)) {
            if (System.nanoTime() > deadline) {
                throw new java.util.concurrent.TimeoutException(
                        "RouteMesh peers never became ready");
            }
            Thread.sleep(2);
        }
    }

    private static boolean peerReady(ZLinkFrameworkRuntime runtime, String peerRid) {
        RoutingId rid = RoutingId.from(peerRid);
        return runtime.routeMeshRuntime().snapshot("game").peers().stream()
                .anyMatch(
                        peer ->
                                peer.nodeRid().equals(rid)
                                        && peer.state()
                                                == systems.zlink.framework.monitoring.ZLinkPeerState
                                                        .READY);
    }
}
