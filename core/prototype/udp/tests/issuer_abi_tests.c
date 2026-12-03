/* SPDX-License-Identifier: MPL-2.0 */
#include "zlink_udp_issuer.h"
#include "netcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(_Generic(zlink_udp_issue_connect_token(0, 0, NULL, 0, NULL, 0,
                            0, NULL, 0, NULL, 0, NULL), int32_t: 1, default: 0),
               "issuer result must be int32_t");
_Static_assert(ZLINK_UDP_ISSUE_OK == 0 && ZLINK_UDP_ISSUE_INVALID_ARGUMENT == -1 &&
               ZLINK_UDP_ISSUE_BAD_ADDRESS == -2 && ZLINK_UDP_ISSUE_KEY_LENGTH == -3 &&
               ZLINK_UDP_ISSUE_USER_DATA_TOO_LARGE == -4 &&
               ZLINK_UDP_ISSUE_BUFFER_TOO_SMALL == -5 && ZLINK_UDP_ISSUE_INTERNAL == -6,
               "issuer error values are part of the ABI");

#ifdef ZLINK_UDP_TEST_WRAP_NETCODE
static int fail_generation;
int __real_netcode_generate_connect_token(int, const char **, const char **, int, int,
                                          uint64_t, uint64_t, const uint8_t *,
                                          uint8_t *, uint8_t *);

int __wrap_netcode_generate_connect_token(int count, const char **public_addresses,
                                         const char **internal_addresses, int lifetime,
                                         int timeout, uint64_t client, uint64_t protocol,
                                         const uint8_t *key, uint8_t *user_data, uint8_t *output)
{
    if (fail_generation) {
        output[0] = 0xff;
        return NETCODE_ERROR;
    }
    return __real_netcode_generate_connect_token(count, public_addresses, internal_addresses,
                                                 lifetime, timeout, client, protocol, key,
                                                 user_data, output);
}
#endif

static void check(int condition, const char *name, const char *assertion)
{
    if (!condition) {
        fprintf(stderr, "FAIL %s: %s\n", name, assertion);
        exit(EXIT_FAILURE);
    }
}

struct issue_args {
    const char *const *addresses;
    size_t count;
    const uint8_t *data;
    size_t data_len;
    uint32_t lifetime;
    const uint8_t *key;
    size_t key_len;
    uint8_t *out;
    size_t capacity;
    size_t *len;
};

static void run(const char *name, struct issue_args args, zlink_udp_issue_result expected)
{
    uint8_t original_key[ZLINK_UDP_TOKEN_KEY_BYTES];
    if (args.key)
        memcpy(original_key, args.key, sizeof original_key);
    if (args.out)
        memset(args.out, 0xa5, args.capacity + 1);
    if (args.len)
        *args.len = SIZE_MAX;

    zlink_udp_issue_result result = zlink_udp_issue_connect_token(
        UINT64_C(0x11223344556677), UINT64_C(0x1020304050607080),
        args.addresses, args.count, args.data, args.data_len, args.lifetime,
        args.key, args.key_len, args.out, args.capacity, args.len);

    check(result == expected, name, "result");
    check(zlink_udp_issuer_test_erased_key_sum() == 0, name, "erased local key byte sum");
    if (args.key)
        check(memcmp(original_key, args.key, sizeof original_key) == 0, name, "caller key");
    if (args.len) {
        size_t expected_len = (expected == ZLINK_UDP_ISSUE_OK ||
                               expected == ZLINK_UDP_ISSUE_BUFFER_TOO_SMALL)
                                  ? ZLINK_UDP_CONNECT_TOKEN_BYTES : 0;
        check(*args.len == expected_len, name, "reported length");
    }
    if (args.out) {
        check(args.out[args.capacity] == 0xa5, name, "guard byte after capacity");
        if (expected == ZLINK_UDP_ISSUE_OK) {
            check(memcmp(args.out, "NETCODE", 7) == 0, name, "netcode token prefix");
        } else {
            uint8_t fill = args.capacity < ZLINK_UDP_CONNECT_TOKEN_BYTES ? 0xa5 : 0;
            for (size_t i = 0; i < args.capacity; ++i)
                check(args.out[i] == fill, name, "failure buffer contents");
        }
    }
    printf("PASS %s\n", name);
}

int main(void)
{
    const char *const ipv4[] = {"127.0.0.1:40100"};
    const char *const ipv6[] = {"[::1]:40100"};
    const char *const null_addr[] = {NULL};
    const char *const empty[] = {""};
    const char *const bad[] = {"not-an-address:40100"};
    const char *const no_port[] = {"127.0.0.1"};
    const char *const zero_port[] = {"127.0.0.1:0"};
    const char *const bad_port[] = {"[::1]:65536"};
    uint8_t data[ZLINK_UDP_TOKEN_USER_DATA_MAX_BYTES + 1];
    uint8_t key[ZLINK_UDP_TOKEN_KEY_BYTES + 1];
    uint8_t token[ZLINK_UDP_CONNECT_TOKEN_BYTES + 2];
    size_t length;
    memset(data, 0x6b, sizeof data);
    memset(key, 0x8c, sizeof key);

    const struct issue_args valid = {
        ipv4, 1, data, ZLINK_UDP_TOKEN_USER_DATA_MAX_BYTES, 30, key,
        ZLINK_UDP_TOKEN_KEY_BYTES, token, ZLINK_UDP_CONNECT_TOKEN_BYTES, &length
    };
    check(zlink_udp_issuer_abi_version() == 1, "version", "ABI v1");

#define CASE(name, field, value, code) do { \
    struct issue_args args = valid; \
    args.field = value; \
    run(name, args, ZLINK_UDP_ISSUE_##code); \
} while (0)
    run("IPv4, user data 256, capacity 2048", valid, ZLINK_UDP_ISSUE_OK);
    CASE("IPv6", addresses, ipv6, OK);
    CASE("user data length 0", data_len, 0, OK);
    CASE("capacity greater than 2048 on success", capacity, sizeof token - 1, OK);
    CASE("NULL addresses", addresses, NULL, INVALID_ARGUMENT);
    CASE("NULL address entry", addresses, null_addr, INVALID_ARGUMENT);
    CASE("NULL user data", data, NULL, INVALID_ARGUMENT);
    CASE("NULL key", key, NULL, INVALID_ARGUMENT);
    CASE("NULL output", out, NULL, INVALID_ARGUMENT);
    CASE("NULL output length", len, NULL, INVALID_ARGUMENT);
    CASE("count 0", count, 0, INVALID_ARGUMENT);
    CASE("count 2", count, 2, INVALID_ARGUMENT);
    CASE("count 32", count, 32, INVALID_ARGUMENT);
    CASE("empty address", addresses, empty, BAD_ADDRESS);
    CASE("invalid address", addresses, bad, BAD_ADDRESS);
    CASE("missing port", addresses, no_port, BAD_ADDRESS);
    CASE("zero port", addresses, zero_port, BAD_ADDRESS);
    CASE("invalid port", addresses, bad_port, BAD_ADDRESS);
    CASE("key length 31", key_len, 31, KEY_LENGTH);
    CASE("key length 33", key_len, 33, KEY_LENGTH);
    CASE("user data length 257", data_len, 257, USER_DATA_TOO_LARGE);
    CASE("lifetime 0", lifetime, 0, INVALID_ARGUMENT);
    CASE("lifetime 1", lifetime, 1, OK);
    CASE("lifetime exceeds netcode signed range", lifetime, UINT32_MAX, INTERNAL);
    CASE("capacity 2047", capacity, 2047, BUFFER_TOO_SMALL);
    CASE("capacity 0", capacity, 0, BUFFER_TOO_SMALL);
#ifdef ZLINK_UDP_TEST_WRAP_NETCODE
    fail_generation = 1;
    CASE("netcode failure after copying the key", capacity, sizeof token - 1, INTERNAL);
#endif
#undef CASE
    return EXIT_SUCCESS;
}
