package systems.zlink.framework.runtime.actors;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import org.junit.jupiter.api.RepeatedTest;

import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.errors.ZLinkFrameworkException;

import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

final class ZLinkObjectCreationDeadlineTest {
    private static final long DEADLINE_ALLOWANCE_MILLIS = 100;

    @RepeatedTest(20)
    void lateSuccessfulCreationDoesNotChangeCallerDeadlineResult() {
        long deadline = System.currentTimeMillis() + 50;
        var store = new DelayedCreationStore();
        UUID operationId = UUID.randomUUID();
        var storeCompletion = store.commit();
        CompletableFuture.delayedExecutor(200, TimeUnit.MILLISECONDS)
                .execute(() -> store.accept(operationId, storeCompletion));

        var caller = ZLinkActorCreationCoordinator.completeByDeadline(storeCompletion, deadline);
        CompletionException failure =
                assertThrows(CompletionException.class, () -> caller.toCompletableFuture().join());

        assertEquals(
                ZLinkFrameworkErrorKind.DEADLINE_EXCEEDED,
                assertInstanceOf(ZLinkFrameworkException.class, failure.getCause()).kind());
        // Timer scheduling can add a small OS scheduling delay; keep this test bound local.
        assertTrue(System.currentTimeMillis() <= deadline + DEADLINE_ALLOWANCE_MILLIS);
        storeCompletion.join();
        assertEquals("ready", store.findAuthority());
        assertEquals("created", store.findTerminal(operationId));
        assertEquals("created", store.replay(operationId));
    }

    private static final class DelayedCreationStore {
        private final AtomicReference<String> authority = new AtomicReference<>();
        private final ConcurrentHashMap<UUID, String> terminals = new ConcurrentHashMap<>();

        CompletableFuture<String> commit() {
            return new CompletableFuture<>();
        }

        void accept(UUID operationId, CompletableFuture<String> response) {
            authority.set("ready");
            terminals.put(operationId, "created");
            response.complete("created");
        }

        String findAuthority() {
            return authority.get();
        }

        String findTerminal(UUID operationId) {
            return terminals.get(operationId);
        }

        String replay(UUID operationId) {
            return terminals.get(operationId);
        }
    }
}
