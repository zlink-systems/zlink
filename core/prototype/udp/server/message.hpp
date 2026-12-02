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
struct PayloadBlockMessage : yojimbo::BlockMessage {};
enum { PayloadMessageType, PayloadBlockMessageType, PayloadMessageCount };
YOJIMBO_MESSAGE_FACTORY_START(PayloadFactory, PayloadMessageCount);
YOJIMBO_DECLARE_MESSAGE_TYPE(PayloadMessageType, PayloadMessage);
YOJIMBO_DECLARE_MESSAGE_TYPE(PayloadBlockMessageType, PayloadBlockMessage);
YOJIMBO_MESSAGE_FACTORY_FINISH();
// Leave room for the message, connection and reliable headers in a 1200-byte packet.
static constexpr size_t InlinePayloadBytes = 900;
inline int PayloadType(int channel, size_t size) {
    if (size > MaxPayloadBytes) return -1;
    if (channel != 0 && size > InlinePayloadBytes) return -1;
    return channel == 0 && size > InlinePayloadBytes ? PayloadBlockMessageType : PayloadMessageType;
}
inline bool IsPayloadMessage(const yojimbo::Message *message) {
    return message && (message->GetType() == PayloadMessageType ||
                       message->GetType() == PayloadBlockMessageType);
}
inline std::pair<const uint8_t *, size_t> PayloadBytes(const yojimbo::Message *message) {
    if (message->GetType() == PayloadBlockMessageType) {
        const auto *block = static_cast<const PayloadBlockMessage *>(message);
        return {block->GetBlockData(), static_cast<size_t>(block->GetBlockSize())};
    }
    const auto &bytes = static_cast<const PayloadMessage *>(message)->bytes;
    return {bytes.data(), bytes.size()};
}
inline yojimbo::Message *CreatePayload(yojimbo::Client &client, int channel, const uint8_t *data, size_t size) {
    const int type = PayloadType(channel, size);
    if (type < 0) return nullptr;
    if (type == PayloadBlockMessageType) {
        auto *message = client.CreateMessage(PayloadBlockMessageType);
        if (!message) return nullptr;
        auto *block = client.AllocateBlock(static_cast<int>(size));
        if (!block) { client.ReleaseMessage(message); return nullptr; }
        std::memcpy(block, data, size);
        client.AttachBlockToMessage(message, block, static_cast<int>(size));
        return message;
    }
    auto *message = static_cast<PayloadMessage *>(client.CreateMessage(PayloadMessageType));
    if (message && size) message->bytes.assign(data, data + size);
    return message;
}
inline yojimbo::Message *CreatePayload(yojimbo::Server &server, int client, int channel, const uint8_t *data, size_t size) {
    const int type = PayloadType(channel, size);
    if (type < 0) return nullptr;
    if (type == PayloadBlockMessageType) {
        auto *message = server.CreateMessage(client, PayloadBlockMessageType);
        if (!message) return nullptr;
        auto *block = server.AllocateBlock(client, static_cast<int>(size));
        if (!block) { server.ReleaseMessage(client, message); return nullptr; }
        std::memcpy(block, data, size);
        server.AttachBlockToMessage(client, message, block, static_cast<int>(size));
        return message;
    }
    auto *message = static_cast<PayloadMessage *>(server.CreateMessage(client, PayloadMessageType));
    if (message && size) message->bytes.assign(data, data + size);
    return message;
}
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
    c.maxPacketSize = 1200;
    c.maxPacketFragments = 2;
    c.channel[0].maxBlockSize = MaxPayloadBytes;
    c.channel[0].blockFragmentSize = 1024;
    c.networkSimulator = false; return c;
}
inline double Now() { using C=std::chrono::steady_clock; static auto start=C::now(); return 100.0+std::chrono::duration<double>(C::now()-start).count(); }
}
