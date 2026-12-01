/* SPDX-License-Identifier: MPL-2.0 */
#include "yojimbo.h"
#include "shared.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <initializer_list>

using namespace yojimbo;

namespace {
const int kReliable = 0;
const int kUnreliable = 1;
int kPort = 49381;
const double kStep = 0.001;

ClientServerConfig make_config()
{
    ClientServerConfig config;
    config.protocolId = ProtocolId;
    config.numChannels = 2;
    config.channel[kReliable].type = CHANNEL_TYPE_RELIABLE_ORDERED;
    config.channel[kUnreliable].type = CHANNEL_TYPE_UNRELIABLE_UNORDERED;
    config.networkSimulator = false;
    config.timeout = 8;
    return config;
}

double now_seconds()
{
    using clock = std::chrono::steady_clock;
    static const auto origin = clock::now();
    return 100.0 + std::chrono::duration<double>(clock::now() - origin).count();
}

bool send_message(Client &client, int channel, uint16_t sequence)
{
    TestMessage *message = (TestMessage *)client.CreateMessage(TEST_MESSAGE);
    if (!message) return false;
    message->sequence = sequence;
    client.SendMessage(channel, message);
    return true;
}

bool send_message(Server &server, int client_index, int channel, uint16_t sequence)
{
    TestMessage *message = (TestMessage *)server.CreateMessage(client_index, TEST_MESSAGE);
    if (!message) return false;
    message->sequence = sequence;
    server.SendMessage(client_index, channel, message);
    return true;
}

int server_main()
{
    auto config = make_config();
    uint8_t private_key[KeyBytes] = {};
    Server server(GetDefaultAllocator(), private_key, Address("127.0.0.1", kPort), config, adapter, now_seconds());
    if (!server.Start(1)) return 2;
    bool received_reliable = false, received_unreliable = false;
    bool sent_reliable = false, sent_unreliable = false;
    const auto started = std::chrono::steady_clock::now();
    auto sent_at = started;
    while (std::chrono::steady_clock::now() - started < std::chrono::seconds(9)) {
        server.SendPackets();
        server.ReceivePackets();
        server.AdvanceTime(now_seconds());
        for (int ci = 0; ci < 1; ++ci) {
            for (int channel : {kReliable, kUnreliable}) {
                while (Message *message = server.ReceiveMessage(ci, channel)) {
                    if (message->GetType() != TEST_MESSAGE) { server.ReleaseMessage(ci, message); server.Stop(); return 3; }
                    const auto sequence = ((TestMessage *)message)->sequence;
                    if (channel == kReliable && sequence == 101) {
                        received_reliable = true;
                        sent_reliable = send_message(server, ci, channel, 1101);
                    } else if (channel == kUnreliable && sequence == 202) {
                        received_unreliable = true;
                        sent_unreliable = send_message(server, ci, channel, 1202);
                    }
                    server.ReleaseMessage(ci, message);
                }
            }
        }
        if (sent_reliable && sent_unreliable && sent_at == started) sent_at = std::chrono::steady_clock::now();
        if (sent_at != started && std::chrono::steady_clock::now() - sent_at > std::chrono::milliseconds(500)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.Stop();
    if (!(received_reliable && received_unreliable && sent_reliable && sent_unreliable)) return 4;
    std::puts("server received and replied to both channels");
    return 0;
}

int client_main()
{
    auto config = make_config();
    Client client(GetDefaultAllocator(), Address("0.0.0.0", 0), config, adapter, now_seconds());
    uint8_t private_key[KeyBytes] = {};
    if (!client.InsecureConnect(private_key, 0x5555, Address("127.0.0.1", kPort))) return 5;
    bool sent = false, got_reliable = false, got_unreliable = false;
    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - started < std::chrono::seconds(9)) {
        client.SendPackets();
        client.ReceivePackets();
        client.AdvanceTime(now_seconds());
        if (client.ConnectionFailed() || client.IsDisconnected()) break;
        if (client.IsConnected() && !sent) {
            if (!send_message(client, kReliable, 101) || !send_message(client, kUnreliable, 202)) break;
            sent = true;
        }
        for (int channel : {kReliable, kUnreliable}) {
            while (Message *message = client.ReceiveMessage(channel)) {
                const auto sequence = message->GetType() == TEST_MESSAGE
                    ? ((TestMessage *)message)->sequence : 0;
                if (channel == kReliable && sequence == 1101) got_reliable = true;
                if (channel == kUnreliable && sequence == 1202) got_unreliable = true;
                client.ReleaseMessage(message);
            }
        }
        if (got_reliable && got_unreliable) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    client.Disconnect();
    if (!(sent && got_reliable && got_unreliable)) return 6;
    std::puts("client completed reliable and unreliable round trips");
    return 0;
}
}

int main(int argc, char **argv)
{
    if (argc > 2) return 64;
    if (argc == 2) {
        const int port = std::atoi(argv[1]);
        if (port <= 0 || port > 65535) return 64;
        kPort = port;
    }
    if (!InitializeYojimbo()) return 1;
#if defined(ZLINK_UDP_PEER_SERVER)
    const int result = server_main();
#else
    const int result = client_main();
#endif
    ShutdownYojimbo();
    return result;
}
