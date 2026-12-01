#include "netcode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 7) return 64;
    const char *public_addresses[NETCODE_MAX_SERVERS_PER_CONNECT];
    const char *internal_addresses[NETCODE_MAX_SERVERS_PER_CONNECT];
    int server_count=0;
    for(char *address=strtok(argv[1],",");address;address=strtok(NULL,",")) {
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
