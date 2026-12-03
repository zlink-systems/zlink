#include "zlink_udp_issuer.h"
#include "../issuer/secure_zero.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 7)
        return 64;

    char *end;
    errno = 0;
    unsigned long lifetime = strtoul(argv[2], &end, 10);
    if (errno || end == argv[2] || *end || argv[2][0] == '-' ||
        lifetime == 0 || lifetime > UINT32_MAX)
        return 64;

    uint64_t client_id = strtoull(argv[3], NULL, 0);
    uint64_t protocol_id = strtoull(argv[4], NULL, 0);
    uint8_t key[ZLINK_UDP_TOKEN_KEY_BYTES];
    if (strlen(argv[5]) != sizeof key * 2)
        return 64;
    for (size_t i = 0; i < sizeof key; ++i) {
        unsigned byte;
        if (sscanf(argv[5] + 2 * i, "%2x", &byte) != 1) {
            zlink_udp_secure_zero(key, sizeof key);
            return 64;
        }
        key[i] = (uint8_t)byte;
    }

    const char *address = argv[1];
    const uint8_t empty_user_data = 0;
    uint8_t token[ZLINK_UDP_CONNECT_TOKEN_BYTES];
    size_t length;
    zlink_udp_issue_result result = zlink_udp_issue_connect_token(
        protocol_id, client_id, &address, 1, &empty_user_data, 0,
        (uint32_t)lifetime, key, sizeof key, token, sizeof token, &length);
    zlink_udp_secure_zero(key, sizeof key);
    if (result != ZLINK_UDP_ISSUE_OK)
        return 1;

    FILE *file = fopen(argv[6], "wb");
    if (!file)
        return 2;
    size_t written = fwrite(token, 1, length, file);
    int closed = fclose(file);
    return written == length && closed == 0 ? 0 : 3;
}
