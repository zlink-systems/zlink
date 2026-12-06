package systems.zlink.framework.testfixtures;

import java.nio.file.Files;
import java.nio.file.Path;

/**
 * Single place that locates the fetched zlink-wire folder (framework/runtime/wire) for tests.
 * Gradle passes its location as the {@code zlink.wire.dir} system property; without it (IDE runs)
 * the folder is searched upwards from the working directory.
 */
public final class ZLinkWireFiles {
    private static final String PROPERTY = "zlink.wire.dir";

    private ZLinkWireFiles() {}

    public static Path golden(String name) {
        return resolve("golden/" + name);
    }

    public static Path generated(String relative) {
        return resolve("generated/" + relative);
    }

    private static Path resolve(String relative) {
        String configured = System.getProperty(PROPERTY);
        if (configured != null && !configured.isBlank()) {
            return require(Path.of(configured).resolve(relative));
        }
        for (Path current = Path.of("").toAbsolutePath();
                current != null;
                current = current.getParent()) {
            for (String root : new String[] {"framework/runtime/wire/", "runtime/wire/"}) {
                Path candidate = current.resolve(root + relative);
                if (Files.isRegularFile(candidate)) {
                    return candidate;
                }
            }
        }
        throw new IllegalStateException(
                "zlink-wire file not found: " + relative + " (run scripts/wire/fetch-wire.sh)");
    }

    private static Path require(Path path) {
        if (!Files.isRegularFile(path)) {
            throw new IllegalStateException(
                    "zlink-wire file not found: " + path + " (run scripts/wire/fetch-wire.sh)");
        }
        return path;
    }
}
