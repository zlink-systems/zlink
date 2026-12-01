#include "message.hpp"
#include "../channel/channel.hpp"
#include "netcode.h"
#include <boost/asio.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <map>
#include <limits>
#include <vector>
#include <cstring>
#include <csignal>
#include <boost/asio/signal_set.hpp>

using boost::asio::ip::udp;
namespace {
class UdpServer {
public:
    UdpServer(boost::asio::io_context &io, uint16_t port, uint64_t protocol, const uint8_t *key, unsigned hz, bool amplification_probe)
        : io_(io), socket_(io_, udp::endpoint(udp::v4(), port)), timer_(io_), interval_(1000 / hz),
          adapter_([this](const yojimbo::Address &to, const uint8_t *data, int size){ Send(to,data,size); }),
          server_(yojimbo::GetDefaultAllocator(), key, yojimbo::Address("127.0.0.1", port), zlink_udp::Config(protocol), adapter_, zlink_udp::Now()),
          port_(port) { started_ = server_.Start(yojimbo::MaxClients); if(started_){Receive(); Tick();}
#ifdef ZLINK_UDP_AUTH_MUTATION_INFLATE
        if(amplification_probe){ traffic_["127.0.0.1:9"].first=1; const uint8_t byte=0; Send(yojimbo::Address("127.0.0.1",9),&byte,1); }
#else
        (void)amplification_probe;
#endif
    }
    ~UdpServer() { Stop(); }
    void Stop() {
        if (stopped_) return;
        stopped_ = true;
        if (started_) { server_.Stop(); started_ = false; }
        boost::system::error_code ignored;
        timer_.cancel(ignored);
        socket_.close(ignored);
        for(const auto &entry:traffic_) std::fprintf(stderr,"TRAFFIC %s:%u request=%llu response=%llu\n",entry.first.c_str(),port_,(unsigned long long)entry.second.first,(unsigned long long)entry.second.second);
        std::fflush(stderr);
    }
    bool Started() const { return started_; }
private:
    void Receive() {
        socket_.async_receive_from(boost::asio::buffer(buffer_), from_, [this](boost::system::error_code ec,size_t n){
            if (!ec || ec == boost::asio::error::message_size) { auto addr=from_.address().to_string(); auto key=addr+":"+std::to_string(from_.port()); auto it=traffic_.find(key); if(it!=traffic_.end()||traffic_.size()<4096){auto &counts=traffic_[key]; counts.first=std::min<uint64_t>(std::numeric_limits<uint64_t>::max()-n,counts.first)+n;} adapter_.Push(yojimbo::Address(addr.c_str(),from_.port()),buffer_.data(),n); }
            Receive();
        });
    }
    void Send(const yojimbo::Address &to,const uint8_t *data,int size) {
        try {
        auto endpoint=udp::endpoint(boost::asio::ip::address_v4(boost::asio::ip::address_v4::bytes_type{to.GetAddress4()[0],to.GetAddress4()[1],to.GetAddress4()[2],to.GetAddress4()[3]}),to.GetPort());
        auto addr=endpoint.address().to_string()+":"+std::to_string(endpoint.port());
#ifdef ZLINK_UDP_AUTH_MUTATION_INFLATE
        auto packet=std::make_shared<std::vector<uint8_t>>(data,data+size); packet->push_back(0); const auto response_size=size+1;
#else
        auto packet=std::make_shared<std::vector<uint8_t>>(data,data+size); const auto response_size=size;
#endif
        socket_.async_send_to(boost::asio::buffer(*packet),endpoint,[this,packet,addr,response_size](boost::system::error_code ec,size_t){
            if(ec)return; auto it=traffic_.find(addr); if(it==traffic_.end()&&traffic_.size()>=4096)return; auto &counts=traffic_[addr]; counts.second=std::min<uint64_t>(std::numeric_limits<uint64_t>::max()-response_size,counts.second)+response_size;
            if(counts.second>counts.first){std::fprintf(stderr,"AMPLIFICATION_FAIL %s request=%llu response=%llu\n",addr.c_str(),(unsigned long long)counts.first,(unsigned long long)counts.second); std::fflush(stderr);}
        });
        } catch (...) { io_failed_ = true; }
    }
    void Tick() {
        timer_.expires_after(interval_); timer_.async_wait([this](boost::system::error_code ec){ if(ec)return;
            server_.ReceivePackets(); server_.AdvanceTime(zlink_udp::Now());
            for(int i=0;i<yojimbo::MaxClients;i++) {
                if(!server_.IsClientConnected(i)) { incoming_[i].reset(); outgoing_[i].reset(); continue; }
                if(!incoming_[i]) incoming_[i].reset(new zlink_udp::ChannelLayer([] { return zlink_udp::ChannelClockMilliseconds(); }));
                if(!outgoing_[i]) outgoing_[i].reset(new zlink_udp::ChannelLayer([] { return zlink_udp::ChannelClockMilliseconds(); }));
                for(int ch=0;ch<2;ch++) while(auto *base=server_.ReceiveMessage(i,ch)) {
                    auto *message=static_cast<zlink_udp::PayloadMessage*>(base);
                    if(ch==0) {
                        zlink_udp::PayloadMessage *reply=nullptr;
                        try { reply=static_cast<zlink_udp::PayloadMessage*>(server_.CreateMessage(i,zlink_udp::PayloadMessageType));
                            if(reply){reply->bytes=message->bytes; if(server_.CanSendMessage(i,ch)) server_.SendMessage(i,ch,reply); else server_.ReleaseMessage(i,reply);}
                        } catch (...) { if(reply) server_.ReleaseMessage(i,reply); }
                    } else {
                        zlink_udp::UnreliableFrame frame;
                        if(incoming_[i]->ReceiveUnreliable(message->bytes.data(),message->bytes.size(),0,frame))
                            outgoing_[i]->QueueUnreliable(frame.channel,frame.binding_generation,frame.header_length,frame.body.data(),frame.body.size());
                    }
                    server_.ReleaseMessage(i,base);
                }
                outgoing_[i]->SendPending([this,i](const std::vector<uint8_t> &wire){
                    zlink_udp::PayloadMessage *reply=nullptr;
                    try { reply=static_cast<zlink_udp::PayloadMessage*>(server_.CreateMessage(i,zlink_udp::PayloadMessageType));
                        if(reply){reply->bytes=wire; if(server_.CanSendMessage(i,1)) server_.SendMessage(i,1,reply); else server_.ReleaseMessage(i,reply);}
                    } catch (...) { if(reply) server_.ReleaseMessage(i,reply); }
                });
            }
            server_.SendPackets();
            if(io_failed_){std::fprintf(stderr,"server send adapter failed on port %u\n",port_); Stop(); io_.stop(); return;}
            Tick(); });
    }
    boost::asio::io_context &io_; udp::socket socket_; boost::asio::steady_timer timer_; std::chrono::milliseconds interval_;
    std::array<uint8_t,yojimbo::MaxAdapterPacketBytes + 1> buffer_{}; udp::endpoint from_;
    zlink_udp::Adapter adapter_; yojimbo::Server server_; uint16_t port_; bool started_=false, stopped_=false, io_failed_=false;
    std::array<std::unique_ptr<zlink_udp::ChannelLayer>,yojimbo::MaxClients> incoming_{}, outgoing_{};
    std::map<std::string,std::pair<uint64_t,uint64_t>> traffic_;
};
}
int main(int argc,char **argv) {
    if(argc<4||argc>5)return 64;
    uint64_t protocol=std::strtoull(argv[2],nullptr,0); uint8_t key[yojimbo::KeyBytes]{};
    if(std::strlen(argv[3])!=yojimbo::KeyBytes*2)return 64;
    for(size_t i=0;i<sizeof key;i++){ unsigned x=0; std::sscanf(argv[3]+2*i,"%2x",&x); key[i]=static_cast<uint8_t>(x); }
    bool probe=argc==5&&std::strcmp(argv[4],"--amplification-mutation-test")==0;
    unsigned hz=argc==5&&!probe?static_cast<unsigned>(std::atoi(argv[4])):60; if(!hz||hz>1000)return 64;
    if(std::getenv("ZLINK_UDP_AUTH_TRACE")) netcode_log_level(NETCODE_LOG_LEVEL_DEBUG);
    if(!InitializeYojimbo())return 2;
    boost::asio::io_context io;
    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    std::vector<uint16_t> ports;
    char *save = nullptr;
    for (char *part = ::strtok_r(argv[1], ",", &save); part; part = ::strtok_r(nullptr, ",", &save)) {
        const unsigned port = static_cast<unsigned>(std::strtoul(part, nullptr, 10));
        if (!port || port > 65535) return 64;
        for (const auto existing : ports) if (existing == port) return 64;
        ports.push_back(static_cast<uint16_t>(port));
    }
    if (ports.empty()) return 64;
    std::vector<std::unique_ptr<UdpServer>> servers;
    for (const auto port : ports) {
        servers.emplace_back(new UdpServer(io, port, protocol, key, hz, probe));
        if (!servers.back()->Started()) {
            std::fprintf(stderr, "server object failed to start on port %u\n", port);
            for (auto &server : servers) server->Stop();
            servers.clear();
            ShutdownYojimbo();
            return 2;
        }
    }
    signals.async_wait([&](const boost::system::error_code &, int) {
        for (auto &server : servers) server->Stop();
        io.stop();
    });
    io.run(); ShutdownYojimbo(); return 0;
}
