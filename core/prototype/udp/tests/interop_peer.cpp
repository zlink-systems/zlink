/* SPDX-License-Identifier: MPL-2.0 */
#include "yojimbo.h"
#include "../server/message.hpp"
#include "../channel/channel.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace yojimbo;
namespace {
const uint64_t ProtocolId = 0x11223344556677ULL;
const uint32_t ReliableCount = 10000;
const uint32_t UnreliableCount = 10000;
const size_t MaxFrameSize = 65536;
const size_t SmallFrameSize = 32;
const size_t StreamPrefixSize = 6;
const size_t StreamHeaderSize = 8;
const int ReliableChannel = 0;
const int UnreliableChannel = 1;
const uint8_t PrivateKey[KeyBytes] = {};
int port = 49381;

class StressAdapter final : public Adapter {
public:
    MessageFactory *CreateMessageFactory(Allocator &allocator) override {
        return YOJIMBO_NEW(allocator, zlink_udp::PayloadFactory, allocator);
    }
};
class TestServer final : public Server {
public:
    using Server::Server;
    NetworkSimulator *Simulator() { return GetNetworkSimulator(); }
};
class TestClient final : public Client {
public:
    using Client::Client;
    NetworkSimulator *Simulator() { return GetNetworkSimulator(); }
};
StressAdapter adapter;

ClientServerConfig MakeConfig() {
    ClientServerConfig config;
    config.protocolId = ProtocolId;
    config.numChannels = 2;
    config.channel[ReliableChannel].type = CHANNEL_TYPE_RELIABLE_ORDERED;
    config.channel[UnreliableChannel].type = CHANNEL_TYPE_UNRELIABLE_UNORDERED;
    config.networkSimulator = true;
    config.timeout = 8;
    config.maxPacketSize = 70 * 1024;
    config.fragmentPacketsAbove = 1024;
    config.packetFragmentSize = 1024;
    config.maxPacketFragments = 70;
    return config;
}
double Now() {
    using Clock = std::chrono::steady_clock;
    static const auto origin = Clock::now();
    return 100.0 + std::chrono::duration<double>(Clock::now() - origin).count();
}
void ConfigureSimulator(NetworkSimulator *simulator) {
    if (!simulator) return;
    simulator->SetLatency(40.0f); // 40ms each direction = 80ms RTT
    simulator->SetPacketLoss(5.0f);
}
std::vector<uint8_t> Payload(uint32_t sequence, size_t size) {
    const size_t frame_header = StreamPrefixSize + StreamHeaderSize;
    if (size < frame_header + 4) return {};
    std::vector<uint8_t> bytes(size);
    const uint16_t header_size = StreamHeaderSize;
    const uint32_t payload_size = static_cast<uint32_t>(size - frame_header);
    bytes[0] = uint8_t(header_size >> 8); bytes[1] = uint8_t(header_size);
    bytes[2] = uint8_t(payload_size >> 24); bytes[3] = uint8_t(payload_size >> 16);
    bytes[4] = uint8_t(payload_size >> 8); bytes[5] = uint8_t(payload_size);
    for (size_t i = StreamPrefixSize; i < frame_header; ++i) bytes[i] = uint8_t(i * 13u);
    bytes[frame_header] = uint8_t(sequence >> 24); bytes[frame_header + 1] = uint8_t(sequence >> 16);
    bytes[frame_header + 2] = uint8_t(sequence >> 8); bytes[frame_header + 3] = uint8_t(sequence);
    for (size_t i = frame_header + 4; i < size; ++i) bytes[i] = uint8_t(sequence * 29u + i * 17u);
    return bytes;
}
uint32_t Sequence(const std::vector<uint8_t> &bytes) {
    if (bytes.size() < StreamPrefixSize + StreamHeaderSize + 4) return 0;
    return uint32_t(bytes[14]) << 24 | uint32_t(bytes[15]) << 16 | uint32_t(bytes[16]) << 8 | bytes[17];
}
uint32_t GameSequence(const std::vector<uint8_t> &body) {
    if (body.size() < StreamHeaderSize + 4) return 0;
    return uint32_t(body[8]) << 24 | uint32_t(body[9]) << 16 | uint32_t(body[10]) << 8 | body[11];
}
bool IsExpectedPayload(const std::vector<uint8_t> &actual, uint32_t sequence) {
    const size_t size = sequence == ReliableCount ? MaxFrameSize : SmallFrameSize;
    return actual == Payload(sequence, size);
}
bool Send(Client &client, int channel, const std::vector<uint8_t> &bytes) {
    auto *message = static_cast<zlink_udp::PayloadMessage *>(client.CreateMessage(zlink_udp::PayloadMessageType));
    if (!message) return false;
    message->bytes = bytes;
    client.SendMessage(channel, message);
    return true;
}
bool Send(Server &server, int client, int channel, const std::vector<uint8_t> &bytes) {
    auto *message = static_cast<zlink_udp::PayloadMessage *>(server.CreateMessage(client, zlink_udp::PayloadMessageType));
    if (!message) return false;
    message->bytes = bytes;
    server.SendMessage(client, channel, message);
    return true;
}

int server_main() {
    auto config = MakeConfig();
    TestServer server(GetDefaultAllocator(), PrivateKey, Address("127.0.0.1", port), config, adapter, Now());
    if (!server.Start(1)) return 2;
    ConfigureSimulator(server.Simulator());
    uint32_t reliable_received = 0;
    uint32_t unreliable_received = 0;
    uint32_t last_unreliable = 0;
    zlink_udp::ChannelLayer unreliable_receiver([] { return uint64_t(Now() * 1000.0); });
    std::chrono::steady_clock::time_point completion_started;
    while (true) {
        server.SendPackets(); server.ReceivePackets(); server.AdvanceTime(Now());
        for (int channel : {ReliableChannel, UnreliableChannel}) {
            while (Message *base = server.ReceiveMessage(0, channel)) {
                if (base->GetType() != zlink_udp::PayloadMessageType) { server.ReleaseMessage(0, base); server.Stop(); return 3; }
                const auto &bytes = static_cast<zlink_udp::PayloadMessage *>(base)->bytes;
                if (channel == ReliableChannel) {
                    const uint32_t sequence = Sequence(bytes);
                    if (sequence != reliable_received + 1 || !IsExpectedPayload(bytes, sequence) ||
                        !Send(server, 0, channel, bytes)) {
                        std::fprintf(stderr, "server reliable error expected=%u got=%u bytes=%zu\n", reliable_received + 1, sequence, bytes.size());
                        server.ReleaseMessage(0, base); server.Stop(); return 4;
                    }
                    ++reliable_received;
                } else {
                    zlink_udp::UnreliableFrame frame;
                    if (unreliable_receiver.ReceiveUnreliable(bytes.data(), bytes.size(), 0, frame)) {
                        const uint32_t sequence = GameSequence(frame.body);
                        if (sequence < last_unreliable || !Send(server, 0, channel, bytes)) {
                            std::fprintf(stderr, "server unreliable error last=%u got=%u\n", last_unreliable, sequence);
                            server.ReleaseMessage(0, base); server.Stop(); return 5;
                        }
                        if (sequence > last_unreliable) {
                            last_unreliable = sequence;
                            ++unreliable_received;
                        }
                    }
                }
                server.ReleaseMessage(0, base);
            }
        }
        // The server keeps running (and retransmitting echoes) until the client has received
        // everything and disconnects; a fixed grace period raced the last echoes under 5% loss.
        if (reliable_received == ReliableCount && last_unreliable == UnreliableCount) {
            if (completion_started == std::chrono::steady_clock::time_point()) completion_started = std::chrono::steady_clock::now();
            if (!server.IsClientConnected(0)) break;
            if (std::chrono::steady_clock::now() - completion_started > std::chrono::seconds(15)) {
                std::fprintf(stderr, "server: client did not finish within 15 s of server completion\n");
                server.Stop(); return 6;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.Stop();
    if (reliable_received != ReliableCount || unreliable_received == 0 || last_unreliable != UnreliableCount) return 7;
    std::printf("server verified reliable=%u unreliable=%u max_frame=%zu simulator_loss=5%% rtt=80ms\n",
                reliable_received, unreliable_received, MaxFrameSize);
    return 0;
}

int client_main() {
    auto config = MakeConfig();
    TestClient client(GetDefaultAllocator(), Address("0.0.0.0", 0), config, adapter, Now());
    ConfigureSimulator(client.Simulator());
    if (!client.InsecureConnect(PrivateKey, ProtocolId, Address("127.0.0.1", port))) return 8;
    zlink_udp::ChannelLayer unreliable_sender([] { return uint64_t(Now() * 1000.0); });
    zlink_udp::ChannelLayer unreliable_receiver([] { return uint64_t(Now() * 1000.0); });
    uint32_t next_reliable = 1, reliable_received = 0, next_unreliable = 1;
    uint32_t last_unreliable = 0;
    while (true) {
        client.SendPackets(); client.ReceivePackets(); client.AdvanceTime(Now());
        if (client.ConnectionFailed() || client.IsDisconnected()) {
            std::fprintf(stderr, "client disconnected reliable=%u next=%u unreliable=%u last=%u reason=%d\n",
                         reliable_received, next_reliable, next_unreliable, last_unreliable, client.GetDisconnectReason());
            break;
        }
        if (client.IsConnected()) {
            while (next_reliable <= ReliableCount && next_reliable - reliable_received <= 256) {
                const size_t size = next_reliable == ReliableCount ? MaxFrameSize : SmallFrameSize;
                if (!Send(client, ReliableChannel, Payload(next_reliable, size))) return 9;
                ++next_reliable;
            }
            if (next_unreliable <= UnreliableCount || last_unreliable != UnreliableCount) {
                const uint32_t sequence = std::min(next_unreliable, UnreliableCount);
                const uint8_t frame_body[] = {0, 0, 0, 0, 0, 0, 0, 0,
                                              uint8_t(sequence >> 24), uint8_t(sequence >> 16),
                                              uint8_t(sequence >> 8), uint8_t(sequence)};
                if (!unreliable_sender.QueueUnreliable(1, 0, StreamHeaderSize, frame_body, sizeof frame_body)) return 10;
                unreliable_sender.SendPending([&](const auto &wire) {
                    if (!Send(client, UnreliableChannel, wire)) next_unreliable = UnreliableCount + 1;
                });
                if (next_unreliable <= UnreliableCount) ++next_unreliable;
            }
        }
        for (int channel : {ReliableChannel, UnreliableChannel}) {
            while (Message *base = client.ReceiveMessage(channel)) {
                if (base->GetType() != zlink_udp::PayloadMessageType) { client.ReleaseMessage(base); return 11; }
                const auto &bytes = static_cast<zlink_udp::PayloadMessage *>(base)->bytes;
                if (channel == ReliableChannel) {
                    const uint32_t sequence = Sequence(bytes);
                    if (sequence != reliable_received + 1 || !IsExpectedPayload(bytes, sequence)) { client.ReleaseMessage(base); return 12; }
                    ++reliable_received;
                } else {
                    zlink_udp::UnreliableFrame frame;
                    if (unreliable_receiver.ReceiveUnreliable(bytes.data(), bytes.size(), 0, frame)) {
                        const uint32_t sequence = GameSequence(frame.body);
                        if (sequence < last_unreliable || sequence > UnreliableCount) { client.ReleaseMessage(base); return 13; }
                        if (sequence > last_unreliable) last_unreliable = sequence;
                    }
                }
                client.ReleaseMessage(base);
            }
        }
        if (reliable_received == ReliableCount && last_unreliable == UnreliableCount) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    client.Disconnect();
    if (reliable_received != ReliableCount || last_unreliable != UnreliableCount) {
        std::fprintf(stderr, "client incomplete reliable=%u next=%u unreliable=%u last=%u\n",
                     reliable_received, next_reliable, next_unreliable, last_unreliable);
        return 14;
    }
    std::printf("client verified reliable=%u unreliable_last=%u max_frame=%zu simulator_loss=5%% rtt=80ms\n",
                reliable_received, last_unreliable, MaxFrameSize);
    return 0;
}
}

int main(int argc, char **argv) {
    if (argc > 2) return 64;
    if (argc == 2) { port = std::atoi(argv[1]); if (port <= 0 || port > 65535) return 64; }
    if (!InitializeYojimbo()) return 1;
#if defined(ZLINK_UDP_PEER_SERVER)
    const int result = server_main();
#else
    const int result = client_main();
#endif
    ShutdownYojimbo();
    return result;
}
