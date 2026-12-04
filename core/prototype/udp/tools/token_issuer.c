#include "netcode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ZLINK_UDP_SLOT_QUERY
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

enum { SLOT_QUERY_FAILED = 4, NO_FREE_SLOTS = 5, IPV4_ENDPOINT_BYTES = 22 };

static FILE *open_slot_query(const char *path)
{
    struct sockaddr_un address = {0};
    address.sun_family = AF_UNIX;
    if (!path[0] || strlen(path) >= sizeof(address.sun_path)) return NULL;
    strcpy(address.sun_path, path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    const struct timeval timeout = {2, 0};
    FILE *response = NULL;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
        connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
        response = fdopen(fd, "r");
    }
    if (!response) close(fd);
    return response;
}

// The snapshot does not reserve a slot. If connection is denied, the caller requests a new token.
static int select_server(const char *path, char selected[IPV4_ENDPOINT_BYTES])
{
    FILE *response = open_slot_query(path);
    if (!response) return SLOT_QUERY_FAILED;

    // Rows contain the token address, connected count and capacity. A dot ends the snapshot.
    int status = SLOT_QUERY_FAILED;
    int have_rows = 0;
    unsigned most_free = 0;
    char line[64];
    while (fgets(line, sizeof(line), response)) {
        if (strcmp(line, ".\n") == 0) {
            if (have_rows) status = most_free ? 0 : NO_FREE_SLOTS;
            break;
        }

        char endpoint[IPV4_ENDPOINT_BYTES], extra;
        unsigned connected, capacity;
        if (sscanf(line, "%21s %5u %5u %c", endpoint, &connected, &capacity, &extra) != 3 ||
            !capacity || connected > capacity) break;

        have_rows = 1;
        const unsigned free_slots = capacity - connected;
        if (free_slots > most_free) {
            most_free = free_slots;
            strcpy(selected, endpoint);
        }
    }
    fclose(response);
    return status;
}
#endif

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        puts("Usage: udp_token_issuer <address[,address...]> <lifetime> <client-id> <protocol> <key> <output>");
#ifdef ZLINK_UDP_SLOT_QUERY
        puts("       udp_token_issuer --slots-socket <path> <lifetime> <client-id> <protocol> <key> <output>\n"
             "The issuer selects the server object with the most free slots. Ties use server order.\n"
             "The snapshot does not reserve a slot. If the connection is denied, request a new token.");
#endif
        return 0;
    }
#ifdef ZLINK_UDP_SLOT_QUERY
    const int use_slots = argc == 8 && strcmp(argv[1], "--slots-socket") == 0;
    if (use_slots) {
        --argc;
        ++argv;
    }
#endif
    if (argc != 7) return 64;
    const char *public_addresses[NETCODE_MAX_SERVERS_PER_CONNECT];
    const char *internal_addresses[NETCODE_MAX_SERVERS_PER_CONNECT];
    int server_count=0;
    char *address_list = argv[1];
#ifdef ZLINK_UDP_SLOT_QUERY
    char selected[IPV4_ENDPOINT_BYTES] = {0};
    if (use_slots) {
        const int status = select_server(argv[1], selected);
        if (status != 0) {
            fprintf(stderr, "%s\n", status == NO_FREE_SLOTS
                    ? "all UDP server objects are full" : "UDP slot query failed");
            return status;
        }
        address_list = selected;
    }
#endif
    for(char *address=strtok(address_list,",");address;address=strtok(NULL,",")) {
        if(server_count==NETCODE_MAX_SERVERS_PER_CONNECT)return 64;
        public_addresses[server_count]=address; internal_addresses[server_count]=address; ++server_count;
    }
    int lifetime = atoi(argv[2]);
    uint64_t client_id = strtoull(argv[3], NULL, 0);
    uint64_t protocol_id = strtoull(argv[4], NULL, 0);
    uint8_t key[NETCODE_KEY_BYTES] = {0}, user_data[NETCODE_USER_DATA_BYTES] = {0};
    uint8_t token[NETCODE_CONNECT_TOKEN_BYTES];
    if (strlen(argv[5]) != NETCODE_KEY_BYTES * 2) return 64;
    for (int i=0;i<NETCODE_KEY_BYTES;i++) { unsigned x=0; if(sscanf(argv[5]+2*i,"%2x",&x)!=1)return 64; key[i]=(uint8_t)x; }
    if (netcode_generate_connect_token(server_count, public_addresses, internal_addresses, lifetime, 10,
                                       client_id, protocol_id, key, user_data, token) != NETCODE_OK) return 1;
    FILE *f=fopen(argv[6],"wb"); if(!f)return 2;
    int ok=fwrite(token,1,sizeof token,f)==sizeof token; fclose(f);
    return ok?0:3;
}
