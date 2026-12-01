#pragma once
#include "../channel/channel.hpp"
#include "yojimbo.h"
#include <algorithm>
#include <vector>
#include <deque>
#include <functional>
#include <utility>
#include <cstring>
#include <chrono>

namespace zlink_udp {
static const uint32_t MaxPayloadBytes = 65536;
static const uint32_t MaxWireBytes = MaxPayloadBytes + static_cast<uint32_t>(ChannelLayer::PrefixBytes);
struct PayloadMessage : yojimbo::Message {
    std::vector<uint8_t> bytes;
    template <typename Stream> bool Serialize(Stream &stream) {
        uint32_t size = static_cast<uint32_t>(bytes.size());
        serialize_bits(stream, size, 32);
        if (Stream::IsReading) {
            if (size > MaxWireBytes) return false;
            bytes.resize(size);
        }
        if (size) serialize_bytes(stream, bytes.data(), size);
        return true;
    }
    YOJIMBO_VIRTUAL_SERIALIZE_FUNCTIONS()
};
enum { PayloadMessageType, PayloadMessageCount };
YOJIMBO_MESSAGE_FACTORY_START(PayloadFactory, PayloadMessageCount);
YOJIMBO_DECLARE_MESSAGE_TYPE(PayloadMessageType, PayloadMessage);
YOJIMBO_MESSAGE_FACTORY_FINISH();
class Adapter : public yojimbo::Adapter {
public:
    static constexpr size_t MaxQueuedPackets = 1024;
    static constexpr size_t MaxDatagramBytes = yojimbo::MaxAdapterPacketBytes;
    using Send = std::function<void(const yojimbo::Address &, const uint8_t *, int)>;
    explicit Adapter(Send send) : send_(std::move(send)) {}
    yojimbo::MessageFactory *CreateMessageFactory(yojimbo::Allocator &a) override {
        return YOJIMBO_NEW(a, PayloadFactory, a);
    }
    bool UseCustomPacketIO() const override { return true; }
    void SendPacket(const yojimbo::Address &to, const uint8_t *data, int size) override { send_(to, data, size); }
    int ReceivePacket(yojimbo::Address &from, uint8_t *data, int capacity) override {
        while (!received_.empty()) {
            auto packet = std::move(received_.front()); received_.pop_front();
            if (packet.data.empty() || packet.data.size() > static_cast<size_t>(capacity) ||
                packet.data.size() > MaxDatagramBytes) continue;
            from = packet.from; std::memcpy(data, packet.data.data(), packet.data.size());
            return static_cast<int>(packet.data.size());
        }
        return 0;
    }
    void Push(const yojimbo::Address &from, const uint8_t *data, size_t size) {
        if (received_.size() >= MaxQueuedPackets) { ++dropped_packets_; return; }
        Packet p; p.from=from;
        if (size) p.data.assign(data, data + size);
        received_.push_back(std::move(p));
        peak_queue_depth_ = std::max(peak_queue_depth_, received_.size());
    }
    uint64_t DroppedPackets() const { return dropped_packets_; }
    size_t PeakQueueDepth() const { return peak_queue_depth_; }
    uint64_t ConnectedEvents() const { return connected_events_; }
    void OnServerClientConnected(int) override { ++connected_events_; }
private:
    struct Packet { yojimbo::Address from; std::vector<uint8_t> data; };
    Send send_; std::deque<Packet> received_; uint64_t dropped_packets_=0, connected_events_=0; size_t peak_queue_depth_=0;
};
inline yojimbo::ClientServerConfig Config(uint64_t protocol) {
    yojimbo::ClientServerConfig c; c.protocolId = protocol; c.numChannels = 2;
    c.clientMemory = 1024 * 1024;
    c.serverGlobalMemory = 10 * 1024 * 1024;
    c.serverPerClientMemory = 1024 * 1024;
    c.channel[0].type = yojimbo::CHANNEL_TYPE_RELIABLE_ORDERED;
    c.channel[1].type = yojimbo::CHANNEL_TYPE_UNRELIABLE_UNORDERED;
    c.networkSimulator = false; return c;
}
inline double Now() { using C=std::chrono::steady_clock; static auto start=C::now(); return 100.0+std::chrono::duration<double>(C::now()-start).count(); }
}
