package systems.zlink.framework.runtime.actors;

import systems.zlink.framework.actors.ZLinkActor;
import systems.zlink.framework.runtime.internal.backend.ZLinkBackendActorRef;
import systems.zlink.framework.runtime.internal.execution.ZLinkStateLane;
import systems.zlink.framework.runtime.internal.relocation.ZLinkActorJoinRelocationPort;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceM6BWireCodec;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceMessageFollowWireCodec;
import systems.zlink.framework.runtime.internal.spots.SpotTransportAddress;

import java.lang.reflect.Field;
import java.util.Arrays;

/** Test-only access to package-owned actor runtime state. */
public final class ZLinkActorRuntimeTestAccess {
    private ZLinkActorRuntimeTestAccess() {}

    public static void retainMessageFollowSource(
            ZLinkActorRuntime runtime,
            ZLinkActor actor,
            ZLinkBackendActorRef sourceActorRef,
            ZLinkBackendActorRef targetActorRef,
            SpotTransportAddress targetAddress,
            ZLinkServiceMessageFollowWireCodec.ActorRoute targetRoute) {
        runtime.retainMessageFollowSource(
                actor, sourceActorRef, targetActorRef, targetAddress, targetRoute);
    }

    public static ZLinkServiceMessageFollowWireCodec.ActorRoute messageFollowSourceRoute(
            ZLinkActorRuntime runtime, String actorId) {
        return runtime.handoff.messageFollowSource(actorId).orElseThrow().sourceRoute();
    }

    public static ZLinkServiceM6BWireCodec.ActorRouteFence messageFollowTargetRoute(
            ZLinkActorRuntime runtime, String actorId) {
        return runtime.handoff.messageFollowSource(actorId).orElseThrow().rawTargetRoute();
    }

    public static void removeMessageFollowSource(
            ZLinkActorRuntime runtime, ZLinkServiceMessageFollowWireCodec.ActorRoute sourceRoute) {
        var source = runtime.handoff.messageFollowSource(sourceRoute).orElseThrow();
        runtime.removeMessageFollowSource(source);
    }

    public static ZLinkStateLane dispatchLane(ZLinkActorRuntime runtime) {
        return runtime.dispatches.stateLane;
    }

    public static ZLinkActorJoinRelocationPort actorJoinRelocationPort(
            ZLinkActorRuntime runtime) {
        Field[] portFields =
                Arrays.stream(ZLinkActorRuntime.class.getDeclaredFields())
                        .filter(
                                field ->
                                        ZLinkActorJoinRelocationPort.class.isAssignableFrom(
                                                field.getType()))
                        .toArray(Field[]::new);
        if (portFields.length != 1) {
            throw new IllegalStateException(
                    "Expected exactly one Actor Join relocation port field");
        }

        Field portField = portFields[0];
        if (!portField.trySetAccessible()) {
            throw new IllegalStateException("Actor Join relocation port field is inaccessible");
        }
        try {
            return (ZLinkActorJoinRelocationPort) portField.get(runtime);
        } catch (IllegalAccessException error) {
            throw new IllegalStateException("Could not read Actor Join relocation port", error);
        }
    }
}
