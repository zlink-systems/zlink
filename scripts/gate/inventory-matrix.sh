#!/usr/bin/env bash
# §8.3 Redis inventory interoperability. Build the Redis C++ test target,
# the .NET Redis test project (net8.0), and the Node packages before running.
set -euo pipefail

if [[ $# != 2 ]]; then
    echo "Usage: ZLINK_REDIS_TEST_ENDPOINT=host:port $0 <cpp-redis-test-binary> <log-directory>" >&2
    exit 2
fi
: "${ZLINK_REDIS_TEST_ENDPOINT:?Set the endpoint of an isolated Redis instance}"
cpp_test=$(realpath "$1")
test -x "$cpp_test"
mkdir -p "$2"
logs=$(realpath "$2")
root=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
sha=$(git -C "$root" rev-parse HEAD)
export ZLINK_INVENTORY_MATRIX_GOLDEN="$root/framework/runtime/protocol/golden/aggregate-storage-v1.json"
export MSBUILDDISABLENODEREUSE=1 DOTNET_CLI_USE_MSBUILD_SERVER=0

java_dir="$root/framework/languages/java"
java_results="$java_dir/zlink-framework-core/build/test-results/integrationTest"
dotnet_tests="$root/framework/languages/dotnet/tests/Zlink.Framework.Locations.Redis.Tests"
node_dir="$root/framework/languages/node"
run_prefix="inventory-matrix:${sha:0:12}:$(date -u +%Y%m%dT%H%M%S%N):$$"
languages=(cpp dotnet java node)

run() {
    local mode=$1 writer=$2 language=$3 name
    name="$mode-$writer-$language"
    (
        printf '%s\n' "$sha"
        printf 'mode=%s writer=%s language=%s namespace=%s\n' \
            "$mode" "$writer" "$language" "$run_prefix:$writer"
        date -u +%FT%TZ
        uptime
        free -g
        export ZLINK_INVENTORY_MATRIX_MODE="$mode"
        export ZLINK_INVENTORY_MATRIX_PREFIX="$run_prefix:$writer"
        case "$language" in
            cpp)
                nice -n 10 "$cpp_test" --gtest_filter='redis/redis_aggregate_inventory_matrix_t.*' \
                    --gtest_output="xml:$logs/$name.xml"
                ;;
            dotnet)
                nice -n 10 dotnet test "$dotnet_tests" --no-build -f net8.0 -m:2 \
                    --filter 'FullyQualifiedName~RedisAggregateInventoryMatrixTests' \
                    --logger 'console;verbosity=normal' --results-directory "$logs" \
                    --logger "trx;LogFileName=$name.trx" -- RunConfiguration.TreatNoTestsAsError=true
                ;;
            java)
                cd "$java_dir"
                ZLINK_CI_TEST_PROGRESS=true nice -n 10 bash gradlew --no-daemon --max-workers=4 \
                    :zlink-framework-core:integrationTest --tests '*ZLinkRedisAggregateInventoryMatrixTest' || exit "$?"
                xml="$java_results/TEST-systems.zlink.framework.runtime.internal.locations.ZLinkRedisAggregateInventoryMatrixTest.xml"
                cp "$xml" "$logs/$name.xml"
                ;;
            node)
                cd "$node_dir"
                nice -n 10 node --test-reporter=tap test/contract/relocation-aggregate-inventory-redis-matrix.test.js
                ;;
        esac
    ) > "$logs/$name.log" 2>&1
}

status=0
for writer in "${languages[@]}"; do
    if ! run write "$writer" "$writer"; then
        printf '%s: writer failed (%s)\n' "$writer" "$logs/write-$writer-$writer.log"
        status=1
        continue
    fi
    if ! run mutate "$writer" node; then
        printf '%s: mutation failed (%s)\n' "$writer" "$logs/mutate-$writer-node.log"
        status=1
        continue
    fi
    for reader in "${languages[@]}"; do
        if run read "$writer" "$reader"; then
            printf '%s -> %s: passed\n' "$writer" "$reader"
        else
            printf '%s -> %s: failed (%s)\n' "$writer" "$reader" "$logs/read-$writer-$reader.log"
            status=1
        fi
    done
done
exit "$status"
