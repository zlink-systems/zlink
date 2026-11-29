package systems.zlink.framework.runtime.internal.locations;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Objects;
import java.util.concurrent.CompletionStage;
import java.util.function.BiFunction;

public final class ZLinkAggregateRelocationCoordinatorTestAccess {
    private ZLinkAggregateRelocationCoordinatorTestAccess() {}

    public static ZLinkLocationRepository authorityStore(
            ZLinkAggregateRelocationCoordinator coordinator) {
        return coordinator.authorityStore;
    }

    public static ZLinkLocationRepository interceptingStore(
            ZLinkLocationRepository authorityStore) {
        return (ZLinkLocationRepository)
                Proxy.newProxyInstance(
                        ZLinkLocationRepository.class.getClassLoader(),
                        new Class<?>[] {ZLinkLocationRepository.class},
                        new InterceptingHandler(authorityStore));
    }

    public static void interceptCommit(
            ZLinkAggregateRelocationCoordinator coordinator,
            BiFunction<
                            ZLinkLocationRepository,
                            NewOwnerCommit,
                            CompletionStage<ZLinkAuthorityWriteResult>>
                    interceptor) {
        handler(coordinator).commit = Objects.requireNonNull(interceptor, "interceptor");
    }

    public record NewOwnerCommit(
            String key,
            ZLinkAuthorityExpectation expectation,
            ZLinkAuthorityMutation.NewOwner mutation,
            ZLinkStoreCancellation cancellation) {
        public CompletionStage<ZLinkAuthorityWriteResult> proceed(ZLinkLocationRepository store) {
            return store.compareExchange(key, expectation, mutation, cancellation);
        }
    }

    public static void interceptRead(
            ZLinkAggregateRelocationCoordinator coordinator,
            BiFunction<ZLinkLocationRepository, Object[], CompletionStage<?>> interceptor) {
        handler(coordinator).read = Objects.requireNonNull(interceptor, "interceptor");
    }

    private static InterceptingHandler handler(ZLinkAggregateRelocationCoordinator coordinator) {
        return (InterceptingHandler) Proxy.getInvocationHandler(coordinator.authorityStore);
    }

    private static final class InterceptingHandler implements InvocationHandler {
        private final ZLinkLocationRepository delegate;
        private volatile BiFunction<
                        ZLinkLocationRepository,
                        NewOwnerCommit,
                        CompletionStage<ZLinkAuthorityWriteResult>>
                commit;

        private volatile BiFunction<ZLinkLocationRepository, Object[], CompletionStage<?>> read;

        private InterceptingHandler(ZLinkLocationRepository delegate) {
            this.delegate = Objects.requireNonNull(delegate, "delegate");
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] arguments) throws Throwable {
            var current = commit;
            if (current != null
                    && method.getName().equals("compareExchange")
                    && arguments[2] instanceof ZLinkAuthorityMutation.NewOwner move) {
                return current.apply(
                        delegate,
                        new NewOwnerCommit(
                                (String) arguments[0],
                                (ZLinkAuthorityExpectation) arguments[1],
                                move,
                                (ZLinkStoreCancellation) arguments[3]));
            }
            var readInterceptor = read;
            if (readInterceptor != null && method.getName().equals("read")) {
                return readInterceptor.apply(delegate, arguments);
            }
            try {
                return method.invoke(delegate, arguments);
            } catch (InvocationTargetException failure) {
                throw failure.getCause();
            }
        }
    }
}
