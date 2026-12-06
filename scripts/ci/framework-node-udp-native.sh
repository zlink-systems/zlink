#!/usr/bin/env bash
set -euo pipefail
# Build the Core UDP issuer (shared, OpenSSL) and the Node connect token addon plus the
# contract test issuer addon, and stage the three files the STREAM connect token tests load
# through ZLINK_UDP_NATIVE_DIR. Usage: framework-node-udp-native.sh <work-dir> <out-dir>
work="${1:?work directory}"
out="${2:?output directory}"
node_include="${NODE_INCLUDE_DIR:-$(dirname "$(dirname "$(command -v node)")")/include/node}"
test -f "${node_include}/node_api.h"
mkdir -p "${out}"

cmake -S core/udp -B "${work}/udp-issuer" -DBUILD_SHARED_LIBS=ON -DCMAKE_BUILD_TYPE=Release \
  -DZLINK_UDP_CRYPTO=openssl
cmake --build "${work}/udp-issuer" --parallel 2 --target zlink_udp_issuer

cmake -S framework/languages/node/packages/framework/native/connect-token \
  -B "${work}/addon" -DCMAKE_BUILD_TYPE=Release -DZLINK_BUILD_CONNECT_TOKEN_TEST_ISSUER=ON \
  "-DNODE_INCLUDE_DIR=${node_include}" \
  "-DZLINK_UDP_ISSUER_INCLUDE_DIR=${PWD}/core/udp/issuer/include" \
  "-DZLINK_UDP_ISSUER_LIBRARY=${work}/udp-issuer/libzlink_udp_issuer.so"
cmake --build "${work}/addon" --parallel 2
cmake --install "${work}/addon" --prefix "${work}/stage"

cp "${work}/stage/lib/zlink_connect_token.node" \
  "${work}/stage/lib/zlink_connect_token_test_issuer.node" \
  "${work}/udp-issuer/libzlink_udp_issuer.so" "${out}/"
for file in zlink_connect_token.node zlink_connect_token_test_issuer.node libzlink_udp_issuer.so; do
  test -s "${out}/${file}"
done
# Both addons find the issuer through the $ORIGIN rpath, so load them from the staged folder.
node -e "for (const f of process.argv.slice(1)) { const a = require(f); if (typeof (a.open ?? a.issue) !== \"function\") throw new Error(f + \" has no entry point\"); } console.log(\"addons loaded\")" \
  "${out}/zlink_connect_token.node" "${out}/zlink_connect_token_test_issuer.node"
