/* SPDX-License-Identifier: MPL-2.0 */
#ifndef ZLINK_UDP_ISSUER_H
#define ZLINK_UDP_ISSUER_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(ZLINK_UDP_ISSUER_SHARED)
#  if defined(ZLINK_UDP_ISSUER_BUILD)
#    define ZLINK_UDP_ISSUER_API __declspec(dllexport)
#  else
#    define ZLINK_UDP_ISSUER_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define ZLINK_UDP_ISSUER_API __attribute__((visibility("default")))
#else
#  define ZLINK_UDP_ISSUER_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define ZLINK_UDP_ISSUER_ABI_VERSION 1
#define ZLINK_UDP_CONNECT_TOKEN_BYTES 2048
#define ZLINK_UDP_TOKEN_KEY_BYTES 32
#define ZLINK_UDP_TOKEN_USER_DATA_MAX_BYTES 256
#define ZLINK_UDP_TOKEN_SERVERS_MAX 1

enum zlink_udp_issue_result_code {
    ZLINK_UDP_ISSUE_OK = 0,
    ZLINK_UDP_ISSUE_INVALID_ARGUMENT = -1,
    ZLINK_UDP_ISSUE_BAD_ADDRESS = -2,
    ZLINK_UDP_ISSUE_KEY_LENGTH = -3,
    ZLINK_UDP_ISSUE_USER_DATA_TOO_LARGE = -4,
    ZLINK_UDP_ISSUE_BUFFER_TOO_SMALL = -5,
    ZLINK_UDP_ISSUE_INTERNAL = -6
};
typedef int32_t zlink_udp_issue_result;

ZLINK_UDP_ISSUER_API uint32_t zlink_udp_issuer_abi_version(void);

/*
 * Supply exactly one numeric IPv4:port or [IPv6]:port Spot address, a
 * lifetime in seconds of at least 1, and a 32-byte key. Supply a non-NULL
 * user_data pointer even for length zero. The token pads user_data to 256
 * bytes with zeros. Keep token_out and token_len separate from each other
 * and from the inputs.
 *
 * Success sets *token_len to 2048. A short token buffer is untouched and
 * reports the required length of 2048. Other failures set *token_len to
 * zero and clear token_capacity bytes when token_out has sufficient capacity.
 * Lifetimes beyond the backend's signed int range return INTERNAL.
 *
 * The connect timeout of 10 seconds is fixed in ABI v1.
 * The function clears its local key copy. The caller must clear its own key
 * buffer immediately after the call. The function emits no logs, including
 * logs containing key or user_data.
 */
ZLINK_UDP_ISSUER_API zlink_udp_issue_result zlink_udp_issue_connect_token(
    uint64_t protocol_id, uint64_t client_id,
    const char *const *spot_addresses, size_t spot_address_count,
    const uint8_t *user_data, size_t user_data_len,
    uint32_t lifetime_seconds, const uint8_t *key, size_t key_len,
    uint8_t *token_out, size_t token_capacity, size_t *token_len);

#ifdef ZLINK_UDP_TEST_HOOKS
/* Observes the local key after cleanup in the most recent call on this thread. */
unsigned zlink_udp_issuer_test_erased_key_sum(void);
#endif

#ifdef __cplusplus
}
#endif

#endif
