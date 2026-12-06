package systems.zlink.framework.runtime.streams;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

import systems.zlink.framework.streams.ZLinkConnectTokenClaims;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.nio.ByteOrder;
import java.nio.file.Path;
import java.time.Instant;

final class ZLinkUdpConnectTokenOpener {
    static final int TOKEN_BYTES = 2048;
    static final int KEY_BYTES = 32;
    private static final long ADDRESS_OFFSET = 3L * Long.BYTES;
    private static final long USER_DATA_OFFSET = ADDRESS_OFFSET + 256;
    private static final int USER_DATA_BYTES = 256;
    private static final long MAX_UNIX_SECONDS = 253402300799L;

    private ZLinkUdpConnectTokenOpener() {}

    static void ensureAvailable() {
        Native.ensureLoaded();
    }

    static Opened open(long protocolId, byte[] token, byte[] key, byte[] previousKey) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment input = arena.allocateFrom(JAVA_BYTE, token);
            MemorySegment nativeKey = arena.allocate(KEY_BYTES);
            MemorySegment output = arena.allocate(USER_DATA_OFFSET + USER_DATA_BYTES, Long.BYTES);
            try {
                if (!open(protocolId, input, nativeKey, key, output)
                        && (previousKey == null
                                || !open(protocolId, input, nativeKey, previousKey, output))) {
                    return null;
                }
                return readClaims(output);
            } finally {
                input.fill((byte) 0);
                output.fill((byte) 0);
            }
        }
    }

    private static boolean open(
            long protocolId,
            MemorySegment input,
            MemorySegment nativeKey,
            byte[] key,
            MemorySegment output) {
        nativeKey.copyFrom(MemorySegment.ofArray(key));
        try {
            return (int)
                            Native.OPEN.invokeExact(
                                    protocolId,
                                    input,
                                    input.byteSize(),
                                    nativeKey,
                                    nativeKey.byteSize(),
                                    output)
                    == 0;
        } catch (RuntimeException | Error failure) {
            throw failure;
        } catch (Throwable failure) {
            throw new IllegalStateException("UDP issuer open call failed", failure);
        } finally {
            nativeKey.fill((byte) 0);
        }
    }

    private static Opened readClaims(MemorySegment output) {
        MemorySegment address = output.asSlice(ADDRESS_OFFSET, 256);
        long end = 0;
        while (end < address.byteSize() && address.get(JAVA_BYTE, end) != 0) {
            end++;
        }
        if (end == 0 || end == address.byteSize()) return null;

        MemorySegment userData = output.asSlice(USER_DATA_OFFSET, USER_DATA_BYTES);
        long issued = userData.get(JAVA_LONG.withOrder(ByteOrder.LITTLE_ENDIAN), 0);
        long expires = output.get(JAVA_LONG, 2L * Long.BYTES);
        int length =
                Short.toUnsignedInt(
                        userData.get(JAVA_SHORT.withOrder(ByteOrder.LITTLE_ENDIAN), Long.BYTES));
        int applicationOffset = Long.BYTES + Short.BYTES;
        if (issued < 0
                || issued > MAX_UNIX_SECONDS
                || expires < 0
                || expires > MAX_UNIX_SECONDS
                || length > USER_DATA_BYTES - applicationOffset) {
            return null;
        }
        // The Framework issuer defines the length prefix and padding inside authenticated user
        // data.
        for (int i = applicationOffset + length; i < USER_DATA_BYTES; i++) {
            if (userData.get(JAVA_BYTE, i) != 0) return null;
        }
        return new Opened(
                new ZLinkConnectTokenClaims(
                        output.get(JAVA_LONG, 0),
                        address.getString(0),
                        Instant.ofEpochSecond(issued),
                        userData.asSlice(applicationOffset, length).toArray(JAVA_BYTE)),
                Instant.ofEpochSecond(expires));
    }

    record Opened(ZLinkConnectTokenClaims claims, Instant expiresAt) {}

    private static final class Native {
        static final MethodHandle OPEN = load();

        static void ensureLoaded() {}

        private static MethodHandle load() {
            String name = "zlink_udp_issuer";
            String directory = System.getenv("ZLINK_UDP_NATIVE_DIR");
            SymbolLookup lookup;
            if (directory == null || directory.isBlank()) {
                System.loadLibrary(name);
                lookup = SymbolLookup.loaderLookup();
            } else {
                Path path = Path.of(directory, System.mapLibraryName(name)).toAbsolutePath();
                lookup = SymbolLookup.libraryLookup(path, Arena.global());
            }
            Linker linker = Linker.nativeLinker();
            var size = linker.canonicalLayouts().get("size_t");
            MethodHandle open =
                    linker.downcallHandle(
                            lookup.findOrThrow("zlink_udp_open_connect_token"),
                            FunctionDescriptor.of(
                                    JAVA_INT, JAVA_LONG, ADDRESS, size, ADDRESS, size, ADDRESS));
            return MethodHandles.explicitCastArguments(
                    open,
                    MethodType.methodType(
                            int.class,
                            long.class,
                            MemorySegment.class,
                            long.class,
                            MemorySegment.class,
                            long.class,
                            MemorySegment.class));
        }
    }
}
