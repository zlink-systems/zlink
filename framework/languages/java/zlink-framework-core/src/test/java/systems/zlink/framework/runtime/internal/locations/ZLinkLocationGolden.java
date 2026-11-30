package systems.zlink.framework.runtime.internal.locations;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;

import systems.zlink.framework.locationprovider.ZLinkStoreKey;

import java.nio.file.Files;
import java.nio.file.Path;

final class ZLinkLocationGolden {
    private ZLinkLocationGolden() {}

    static JsonNode readAggregateStorage() {
        Path directory = Path.of("").toAbsolutePath();
        while (directory != null) {
            Path path =
                    directory.resolve(
                            "framework/runtime/protocol/golden/aggregate-storage-v1.json");
            if (Files.isRegularFile(path)) {
                try {
                    return new ObjectMapper().readTree(path.toFile());
                } catch (java.io.IOException failure) {
                    throw new IllegalStateException(
                            "cannot read aggregate storage golden", failure);
                }
            }
            directory = directory.getParent();
        }
        throw new IllegalStateException("aggregate storage golden is missing");
    }

    static ZLinkStoreKey providerKey(String goldenKey) {
        return new ZLinkStoreKey(goldenKey.replaceFirst("^golden:", "zlink:v11:"));
    }
}
