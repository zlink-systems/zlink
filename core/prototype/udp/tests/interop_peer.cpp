/* SPDX-License-Identifier: MPL-2.0 */
#include "yojimbo.h"
#include "../server/message.hpp"
#include "../channel/channel.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <deque>
#include <random>
#include <array>
#include <cerrno>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace yojimbo;
namespace {
const uint64_t ProtocolId = 0x11223344556677ULL;
uint32_t ReliableCount = 10000;
uint32_t UnreliableCount = 10000;
const size_t MaxFrameSize = 65536;
const size_t SmallFrameSize = 32;
const size_t StreamPrefixSize = 6;
const size_t StreamHeaderSize = 8;
const int ReliableChannel = 0;
const int UnreliableChannel = 1;
const uint8_t PrivateKey[KeyBytes] = {};
int port = 49381;
uint64_t bandwidth_bps = 0;
bool unlimited_shaper = false;
bool legacy_packets = false;
int timeout_seconds = 8;
int outage_ms = 0;
uint32_t reliable_window = 0;
constexpr int LinkDelayMs = 40;
constexpr int DefaultLossPermille = 50;
constexpr int BandwidthLossPermille = 10;
std::chrono::steady_clock::time_point transfer_started;
std::vector<double> unreliable_ages_ms;

// Test-only IPv4 UDP link: loss and propagation delay precede a byte-rate
// serializer, matching NetworkSimulator's impairment-before-adapter-send path.
class PacketLink {
public:
    explicit PacketLink(bool server) {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in local{}; local.sin_family=AF_INET; local.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        local.sin_port=htons(server ? uint16_t(port) : 0);
        if (fd_ < 0 || bind(fd_, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0) std::abort();
        fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);
    }
    ~PacketLink() { if (fd_ >= 0) close(fd_); }
    void Send(const Address &to, const uint8_t *data, int bytes) {
        const auto now = Clock::now();
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - transfer_started).count();
        if (outage_ms && elapsed_ms >= 2000 && elapsed_ms < 2000 + outage_ms) {
            ++outage_drops_;
            return;
        }
        const int loss_per_mille = bandwidth_bps ? BandwidthLossPermille : DefaultLossPermille;
        if (std::uniform_int_distribution<int>(0, 999)(rng_) < loss_per_mille) {
            ++loss_;
            return;
        }
        const bool rate_limited = bandwidth_bps && !unlimited_shaper;
        if (rate_limited) {
            // The byte cap includes packets retained during 40 ms propagation.
            // The serialization queue is therefore about 210 ms, not 250 ms.
            const size_t cap = std::max<size_t>(1200, bandwidth_bps / 8 / 4);
            if (queued_bytes_ + size_t(bytes) > cap) {
                ++drops_;
                if (drops_ < 4) std::fprintf(stderr, "drop bytes=%d queued=%zu cap=%zu\n", bytes, queued_bytes_, cap);
                return;
            }
        }
        const auto start = rate_limited ? std::max(now, next_send_) : now;
        const auto serialization = rate_limited
            ? std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(double(bytes) * 8.0 / bandwidth_bps))
            : Clock::duration::zero();
        Packet p; p.to = to; p.size = bytes; std::copy(data, data + bytes, p.data.begin());
        p.enqueued = now;
        p.due = start + std::chrono::milliseconds(LinkDelayMs) + serialization;
        queue_.push_back(std::move(p));
        queued_bytes_ += bytes;
        if (rate_limited) next_send_ = start + serialization;
    }
    int Receive(Address &from, uint8_t *data, int max) {
        Drain();
        sockaddr_in peer{}; socklen_t n=sizeof peer;
        int bytes=recvfrom(fd_,data,max,0,reinterpret_cast<sockaddr*>(&peer),&n);
        if (bytes <= 0) return 0;
        uint8_t ip[4]; std::memcpy(ip,&peer.sin_addr.s_addr,4); from=Address(ip,ntohs(peer.sin_port));
        return bytes;
    }
    void Report(const char *label) { std::sort(delays_.begin(),delays_.end()); double p=delays_.empty()?0:delays_[(delays_.size()-1)*99/100]; std::printf("%s shaper_drop=%llu loss_drop=%llu outage_drop=%llu queue_delay_p99_ms=%.3f\n",label,(unsigned long long)drops_,(unsigned long long)loss_,(unsigned long long)outage_drops_,p); }
private:
    using Clock=std::chrono::steady_clock;
    struct Packet { Address to; std::array<uint8_t,MaxAdapterPacketBytes> data{}; int size=0; Clock::time_point due{},enqueued{}; };
    sockaddr_in Native(const Address &a) const { sockaddr_in x{}; x.sin_family=AF_INET; std::memcpy(&x.sin_addr.s_addr,a.GetAddress4(),4); x.sin_port=htons(a.GetPort()); return x; }
    void Drain() { auto now=Clock::now(); while(!queue_.empty() && queue_.front().due<=now) { auto &p=queue_.front(); auto dst=Native(p.to); sendto(fd_,p.data.data(),p.size,0,reinterpret_cast<sockaddr*>(&dst),sizeof dst); delays_.push_back(std::max(0.0,std::chrono::duration<double,std::milli>(now-p.enqueued).count()-LinkDelayMs)); queued_bytes_-=p.size; queue_.pop_front(); } }
    int fd_=-1; std::deque<Packet> queue_; size_t queued_bytes_=0;
    Clock::time_point next_send_{}; uint64_t drops_=0,loss_=0,outage_drops_=0; std::vector<double> delays_; std::mt19937 rng_{std::random_device{}()};
};

class StressAdapter final : public Adapter {
public:
    explicit StressAdapter(bool server) : link(server) {}
    MessageFactory *CreateMessageFactory(Allocator &allocator) override {
        return YOJIMBO_NEW(allocator, zlink_udp::PayloadFactory, allocator);
    }
    bool UseCustomPacketIO() const override { return true; }
    void SendPacket(const Address &to,const uint8_t *data,int bytes) override { link.Send(to,data,bytes); }
    int ReceivePacket(Address &from,uint8_t *data,int max) override { return link.Receive(from,data,max); }
    PacketLink link;
};
class TestServer final : public Server {
public:
    using Server::Server;
};
class TestClient final : public Client {
public:
    using Client::Client;
};

ClientServerConfig MakeConfig() {
    ClientServerConfig config = zlink_udp::Config(ProtocolId);
    config.networkSimulator = false;
    config.timeout = timeout_seconds;
    if (legacy_packets) { config.maxPacketSize = 70 * 1024; config.maxPacketFragments = 70; }
    return config;
}
double Now() {
    using Clock = std::chrono::steady_clock;
    static const auto origin = Clock::now();
    return 100.0 + std::chrono::duration<double>(Clock::now() - origin).count();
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
    const size_t size = bandwidth_bps || sequence == ReliableCount ? MaxFrameSize : SmallFrameSize;
    return actual == Payload(sequence, size);
}
bool Send(Client &client, int channel, const std::vector<uint8_t> &bytes) {
    auto *message = legacy_packets ? client.CreateMessage(zlink_udp::PayloadMessageType)
                                   : zlink_udp::CreatePayload(client, channel, bytes.data(), bytes.size());
    if (!message) return false;
    if (legacy_packets) static_cast<zlink_udp::PayloadMessage *>(message)->bytes = bytes;
    client.SendMessage(channel, message);
    return true;
}
bool Send(Server &server, int client, int channel, const std::vector<uint8_t> &bytes) {
    auto *message = legacy_packets ? server.CreateMessage(client, zlink_udp::PayloadMessageType)
                                   : zlink_udp::CreatePayload(server, client, channel, bytes.data(), bytes.size());
    if (!message) return false;
    if (legacy_packets) static_cast<zlink_udp::PayloadMessage *>(message)->bytes = bytes;
    server.SendMessage(client, channel, message);
    return true;
}

int server_main() {
    auto config = MakeConfig();
    StressAdapter adapter(true);
    TestServer server(GetDefaultAllocator(), PrivateKey, Address("127.0.0.1", port), config, adapter, Now());
    if (!server.Start(1)) return 2;
    uint32_t reliable_received = 0;
    double reliable_completion_s = 0.0;
    uint32_t unreliable_received = 0;
    uint32_t last_unreliable = 0;
    std::chrono::steady_clock::time_point last_unreliable_at;
    double unreliable_gap_max_ms = 0.0;
    zlink_udp::ChannelLayer unreliable_receiver([] { return uint64_t(Now() * 1000.0); });
    std::chrono::steady_clock::time_point completion_started;
    auto next_tick = std::chrono::steady_clock::now();
    while (true) {
        if (std::chrono::steady_clock::now() < next_tick) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
        next_tick += std::chrono::milliseconds(bandwidth_bps ? 16 : 2);
        server.SendPackets(); server.ReceivePackets(); server.AdvanceTime(Now());
        for (int channel : {ReliableChannel, UnreliableChannel}) {
            while (Message *base = server.ReceiveMessage(0, channel)) {
                if (!zlink_udp::IsPayloadMessage(base)) { server.ReleaseMessage(0, base); server.Stop(); return 3; }
                auto [data, size] = zlink_udp::PayloadBytes(base);
                const std::vector<uint8_t> bytes(data, data + size);
                if (channel == ReliableChannel) {
                    const uint32_t sequence = Sequence(bytes);
                    if (sequence != reliable_received + 1 || !IsExpectedPayload(bytes, sequence) ||
                        !Send(server, 0, channel, bytes)) {
                        std::fprintf(stderr, "server reliable error expected=%u got=%u bytes=%zu\n", reliable_received + 1, sequence, bytes.size());
                        server.ReleaseMessage(0, base); server.Stop(); return 4;
                    }
                    ++reliable_received;
                    if (reliable_received == ReliableCount) {
                        reliable_completion_s = std::chrono::duration<double>(std::chrono::steady_clock::now()-transfer_started).count();
                        if (bandwidth_bps && last_unreliable_at != std::chrono::steady_clock::time_point())
                            unreliable_gap_max_ms = std::max(unreliable_gap_max_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-last_unreliable_at).count());
                    }
                } else {
                    zlink_udp::UnreliableFrame frame;
                    if (unreliable_receiver.ReceiveUnreliable(bytes.data(), bytes.size(), 0, frame)) {
                        const uint32_t sequence = GameSequence(frame.body);
                        if (sequence < last_unreliable || !Send(server, 0, channel, bytes)) {
                            std::fprintf(stderr, "server unreliable error last=%u got=%u\n", last_unreliable, sequence);
                            server.ReleaseMessage(0, base); server.Stop(); return 5;
                        }
                        const auto received_at = std::chrono::steady_clock::now();
                        if (bandwidth_bps && reliable_received < ReliableCount && last_unreliable_at != std::chrono::steady_clock::time_point())
                            unreliable_gap_max_ms = std::max(unreliable_gap_max_ms, std::chrono::duration<double, std::milli>(received_at-last_unreliable_at).count());
                        last_unreliable_at = received_at;
                        if (sequence > last_unreliable) {
                            last_unreliable = sequence;
                            ++unreliable_received;
                        }
                        if (frame.body.size() >= 20) {
                            uint64_t sent = 0;
                            for (int i=12;i<20;++i) sent=(sent<<8)|frame.body[i];
                            const uint64_t received = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(received_at.time_since_epoch()).count());
                            if (!bandwidth_bps || reliable_received < ReliableCount)
                                unreliable_ages_ms.push_back(double(received-sent));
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
    }
    server.Stop();
    adapter.link.Report("server link");
    if (reliable_received != ReliableCount || unreliable_received == 0 || last_unreliable != UnreliableCount) return 7;
    std::sort(unreliable_ages_ms.begin(), unreliable_ages_ms.end());
    const double p50 = unreliable_ages_ms.empty() ? 0.0 : unreliable_ages_ms[(unreliable_ages_ms.size()-1)*50/100];
    const double p99 = unreliable_ages_ms.empty() ? 0.0 : unreliable_ages_ms[(unreliable_ages_ms.size()-1)*99/100];
    std::printf("server verified reliable=%u unreliable=%u unreliable_last=%u max_frame=%zu simulator_loss=%g%% rtt=%dms bandwidth=%llu duration_s=%.3f reliable_completion_s=%.3f unreliable_age_p50_ms=%.3f unreliable_age_p99_ms=%.3f unreliable_gap_max_ms=%.3f unreliable_during_reliable=%zu disconnect_reason=none\n",
                reliable_received, unreliable_received, last_unreliable, MaxFrameSize, (bandwidth_bps ? BandwidthLossPermille : DefaultLossPermille) / 10.0,
                2 * LinkDelayMs, (unsigned long long) bandwidth_bps,
                std::chrono::duration<double>(std::chrono::steady_clock::now()-transfer_started).count(), reliable_completion_s, p50, p99, unreliable_gap_max_ms, unreliable_ages_ms.size());
    return 0;
}

int client_main() {
    auto config = MakeConfig();
    StressAdapter adapter(false);
    TestClient client(GetDefaultAllocator(), Address("0.0.0.0", 0), config, adapter, Now());
    if (!client.InsecureConnect(PrivateKey, ProtocolId, Address("127.0.0.1", port))) return 8;
    zlink_udp::ChannelLayer unreliable_sender([] { return uint64_t(Now() * 1000.0); });
    zlink_udp::ChannelLayer unreliable_receiver([] { return uint64_t(Now() * 1000.0); });
    uint32_t next_reliable = 1, reliable_received = 0, next_unreliable = 1;
    double reliable_completion_s = 0.0;
    uint32_t last_unreliable = 0;
    std::chrono::steady_clock::time_point last_unreliable_at;
    double unreliable_gap_max_ms = 0.0;
    auto next_state = std::chrono::steady_clock::now();
    auto next_tick = next_state;
    auto next_legacy_report = next_state + std::chrono::seconds(5);
    while (true) {
        if (std::chrono::steady_clock::now() < next_tick) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
        next_tick += std::chrono::milliseconds(bandwidth_bps ? 16 : 2);
        client.SendPackets(); client.ReceivePackets(); client.AdvanceTime(Now());
        if (client.ConnectionFailed() || client.IsDisconnected()) {
            std::fprintf(stderr, "client disconnected reliable=%u next=%u unreliable=%u last=%u reason=%d(%s)\n",
                         reliable_received, next_reliable, next_unreliable, last_unreliable,
                         client.GetDisconnectReason(), GetClientDisconnectReasonString(client.GetDisconnectReason()));
            break;
        }
        if (client.IsConnected()) {
            while (next_reliable <= ReliableCount && next_reliable - reliable_received <= reliable_window) {
                const size_t size = (bandwidth_bps || next_reliable == ReliableCount) ? MaxFrameSize : SmallFrameSize;
                if (!Send(client, ReliableChannel, Payload(next_reliable, size))) return 9;
                ++next_reliable;
            }
            if (std::chrono::steady_clock::now() >= next_state &&
                (next_unreliable <= UnreliableCount || reliable_received != ReliableCount || last_unreliable != UnreliableCount)) {
                next_state += bandwidth_bps ? std::chrono::milliseconds(1000/60) : std::chrono::milliseconds(0);
                const uint32_t sequence = std::min(next_unreliable, UnreliableCount);
                uint8_t frame_body[20] = {0, 0, 0, 0, 0, 0, 0, 0,
                                              uint8_t(sequence >> 24), uint8_t(sequence >> 16),
                                              uint8_t(sequence >> 8), uint8_t(sequence)};
                const uint64_t sent = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
                for (int i=0;i<8;++i) frame_body[12+i]=uint8_t(sent>>(56-8*i));
                if (!unreliable_sender.QueueUnreliable(1, 0, StreamHeaderSize, frame_body, sizeof frame_body)) return 10;
                unreliable_sender.SendPending([&](const auto &wire) {
                    if (!Send(client, UnreliableChannel, wire)) next_unreliable = UnreliableCount + 1;
                });
                if (next_unreliable <= UnreliableCount) ++next_unreliable;
            }
        }
        for (int channel : {ReliableChannel, UnreliableChannel}) {
            while (Message *base = client.ReceiveMessage(channel)) {
                if (!zlink_udp::IsPayloadMessage(base)) { client.ReleaseMessage(base); return 11; }
                auto [data, size] = zlink_udp::PayloadBytes(base);
                const std::vector<uint8_t> bytes(data, data + size);
                if (channel == ReliableChannel) {
                    const uint32_t sequence = Sequence(bytes);
                    if (sequence != reliable_received + 1 || !IsExpectedPayload(bytes, sequence)) { client.ReleaseMessage(base); return 12; }
                    ++reliable_received;
                    if (reliable_received == ReliableCount) {
                        reliable_completion_s = std::chrono::duration<double>(std::chrono::steady_clock::now()-transfer_started).count();
                        if (bandwidth_bps && last_unreliable_at != std::chrono::steady_clock::time_point())
                            unreliable_gap_max_ms = std::max(unreliable_gap_max_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-last_unreliable_at).count());
                    }
                } else {
                    zlink_udp::UnreliableFrame frame;
                    if (unreliable_receiver.ReceiveUnreliable(bytes.data(), bytes.size(), 0, frame)) {
                        const uint32_t sequence = GameSequence(frame.body);
                        if (sequence < last_unreliable || sequence > UnreliableCount) { client.ReleaseMessage(base); return 13; }
                        const auto received_at = std::chrono::steady_clock::now();
                        if (bandwidth_bps && reliable_received < ReliableCount && last_unreliable_at != std::chrono::steady_clock::time_point())
                            unreliable_gap_max_ms = std::max(unreliable_gap_max_ms, std::chrono::duration<double, std::milli>(received_at-last_unreliable_at).count());
                        last_unreliable_at = received_at;
                        if (sequence > last_unreliable) last_unreliable = sequence;
                        if (frame.body.size() >= 20) {
                            uint64_t sent = 0;
                            for (int i=12;i<20;++i) sent=(sent<<8)|frame.body[i];
                            const uint64_t received = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(received_at.time_since_epoch()).count());
                            if (!bandwidth_bps || reliable_received < ReliableCount)
                                unreliable_ages_ms.push_back(double(received-sent));
                        }
                    }
                }
                client.ReleaseMessage(base);
            }
        }
        if (reliable_received == ReliableCount && last_unreliable == UnreliableCount) break;
        if (legacy_packets && std::chrono::steady_clock::now() >= next_legacy_report) {
            std::fprintf(stderr, "legacy progress reliable=%u next=%u unreliable_last=%u\n",
                         reliable_received, next_reliable, last_unreliable);
            next_legacy_report += std::chrono::seconds(5);
        }
    }
    client.Disconnect();
    adapter.link.Report("client link");
    if (reliable_received != ReliableCount || last_unreliable != UnreliableCount) {
        std::fprintf(stderr, "client incomplete reliable=%u next=%u unreliable=%u last=%u\n",
                     reliable_received, next_reliable, next_unreliable, last_unreliable);
        return 14;
    }
    std::sort(unreliable_ages_ms.begin(), unreliable_ages_ms.end());
    const double p50 = unreliable_ages_ms.empty() ? 0.0 : unreliable_ages_ms[(unreliable_ages_ms.size()-1)*50/100];
    const double p99 = unreliable_ages_ms.empty() ? 0.0 : unreliable_ages_ms[(unreliable_ages_ms.size()-1)*99/100];
    std::printf("client verified reliable=%u unreliable_last=%u max_frame=%zu simulator_loss=%g%% rtt=%dms bandwidth=%llu duration_s=%.3f reliable_completion_s=%.3f unreliable_age_p50_ms=%.3f unreliable_age_p99_ms=%.3f unreliable_gap_max_ms=%.3f unreliable_during_reliable=%zu disconnect_reason=none\n",
                reliable_received, last_unreliable, MaxFrameSize, (bandwidth_bps ? BandwidthLossPermille : DefaultLossPermille) / 10.0,
                2 * LinkDelayMs, (unsigned long long) bandwidth_bps,
                std::chrono::duration<double>(std::chrono::steady_clock::now()-transfer_started).count(), reliable_completion_s, p50, p99, unreliable_gap_max_ms, unreliable_ages_ms.size());
    return 0;
}
}

int main(int argc, char **argv) {
    for (int i=1; i<argc; ++i) {
        if (!std::strcmp(argv[i], "--bandwidth") && i+1<argc) bandwidth_bps=std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--count") && i+1<argc) ReliableCount=static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (!std::strcmp(argv[i], "--unreliable-count") && i+1<argc) UnreliableCount=static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (!std::strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--outage-ms") && i+1<argc) outage_ms=std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--reliable-window") && i+1<argc) reliable_window=static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (!std::strcmp(argv[i], "--unlimited")) unlimited_shaper=true;
        else if (!std::strcmp(argv[i], "--legacy-packets")) legacy_packets=true;
        else if (argv[i][0]!='-' && port==49381) port=std::atoi(argv[i]);
        else return 64;
    }
    if (port <= 0 || port > 65535 || ReliableCount == 0 || timeout_seconds <= 0 || outage_ms < 0) return 64;
    // A low-bandwidth run limits in-flight block messages so the unreliable state
    // channel continues to transmit while reliable fragments occupy the link.
    if (!reliable_window) reliable_window = bandwidth_bps ? 1 : 256;
    transfer_started=std::chrono::steady_clock::now();
    if (bandwidth_bps) UnreliableCount=1000;
    if (!InitializeYojimbo()) return 1;
#if defined(ZLINK_UDP_PEER_SERVER)
    const int result = server_main();
#else
    const int result = client_main();
#endif
    ShutdownYojimbo();
    return result;
}
