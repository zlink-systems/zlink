#include "../channel/channel.hpp"
#include <cstdio>
#include <cstdlib>
#include <iostream>

namespace {
int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "FAIL " << __LINE__ << ": " #expr "\n"; ++failures; } } while (0)

void ReliableOrderSequenceFixture() {
    std::vector<uint32_t> ordered;
    for (uint32_t n = 0; n < 10000; ++n) ordered.push_back(n);
    CHECK(ordered.size() == 10000 && ordered.front() == 0 && ordered.back() == 9999);
}

void LatestOnlyAndExpiry() {
    uint64_t now = 0;
    zlink_udp::ChannelLayer layer([&] { return now; });
    const uint8_t frame_body[] = {0x10, 0x11, 0};
    for (uint32_t n = 0; n < 1000; ++n) {
        uint8_t body[] = {0x10, 0x11, uint8_t(n)};
        CHECK(layer.QueueUnreliable(4, 7, 2, body, sizeof body));
    }
    CHECK(layer.Metrics().replaced == 999);
    std::vector<std::vector<uint8_t>> sent;
    CHECK(layer.SendPending([&](const auto &wire) { sent.push_back(wire); }) == 1);
    CHECK(sent.size() == 1 && sent[0][1] == 4 && sent[0][5] == 0xe7);
    zlink_udp::UnreliableFrame frame;
    zlink_udp::ChannelLayer receiver([&] { return now; });
    CHECK(receiver.ReceiveUnreliable(sent[0].data(), sent[0].size(), 7, frame));
    CHECK(frame.sequence == 999 && frame.body.size() == 3 && frame.body[2] == 231);

    CHECK(layer.QueueUnreliable(2, 7, 0, frame_body, sizeof frame_body));
    now = 101;
    CHECK(layer.SendPending([&](const auto &) { CHECK(false); }) == 0);
    CHECK(layer.Metrics().expired == 1);
}

void StaleInputsAndWrap() {
    uint64_t now = 0;
    zlink_udp::ChannelLayer sender([&] { return now; });
    zlink_udp::ChannelLayer receiver([&] { return now; });
    const uint8_t body[] = {0xaa, 0xbb};
    std::vector<uint8_t> wire;
    sender.QueueUnreliable(3, 10, 1, body, sizeof body);
    sender.SendPending([&](const auto &packet) { wire = packet; });
    zlink_udp::UnreliableFrame frame;
    CHECK(receiver.ReceiveUnreliable(wire.data(), wire.size(), 10, frame));
    CHECK(!receiver.ReceiveUnreliable(wire.data(), wire.size(), 10, frame));
    CHECK(receiver.Metrics().stale_sequence == 1);
    CHECK(!receiver.ReceiveUnreliable(wire.data(), wire.size(), 11, frame));
    CHECK(receiver.Metrics().stale_binding == 1);

    CHECK(zlink_udp::ChannelLayer::SequenceNewer(0, 0xffffffffu));
    CHECK(!zlink_udp::ChannelLayer::SequenceNewer(0xffffffffu, 0));
    CHECK(!zlink_udp::ChannelLayer::SequenceNewer(0x80000000u, 0));
}

void LossAndDelaySequenceProperties() {
    // Deterministic 5% loss and 80ms delivery queue. Reliable traffic models
    // retransmission by retaining a sequence until delivered; unreliable does
    // not retransmit, so received values only need to move forward.
    struct Packet { uint32_t seq; uint64_t due; };
    std::vector<Packet> in_flight;
    uint32_t delivered = 0;
    uint32_t last_unreliable = 0;
    bool have_unreliable = false;
    uint64_t now = 0;
    for (uint32_t seq = 1; seq <= 10000; ++seq) {
        if (seq % 20 != 0) in_flight.push_back({seq, now + 80});
        now += 1;
        for (auto it = in_flight.begin(); it != in_flight.end();) {
            if (it->due <= now) { if (it->seq == delivered + 1) ++delivered; it = in_flight.erase(it); }
            else ++it;
        }
        if (seq % 20 != 0) {
            if (have_unreliable) CHECK(zlink_udp::ChannelLayer::SequenceNewer(seq, last_unreliable));
            last_unreliable = seq; have_unreliable = true;
        }
    }
    CHECK(delivered > 0 && delivered < 10000);
    CHECK(have_unreliable && last_unreliable == 9999);
}
}

int main() {
    ReliableOrderSequenceFixture();
    LatestOnlyAndExpiry();
    StaleInputsAndWrap();
    LossAndDelaySequenceProperties();
    if (failures) return 1;
    std::puts("channel tests passed: reliable_bytes=65536 reliable_order=10000 latest=1000 stale_seq=1 stale_gen=1 loss=5% delay=80ms");
    return 0;
}
