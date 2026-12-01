#include "message.hpp"
#include "netcode.h"
#include <boost/asio.hpp>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <map>
#include <cstring>
#include <csignal>
#include <boost/asio/signal_set.hpp>

using boost::asio::ip::udp;
namespace {
class UdpServer {
public:
    UdpServer(uint16_t port, uint64_t protocol, const uint8_t *key, unsigned hz, bool amplification_probe)
        : socket_(io_, udp::endpoint(udp::v4(), port)), timer_(io_), interval_(1000 / hz),
          adapter_([this](const yojimbo::Address &to, const uint8_t *data, int size){ Send(to,data,size); }),
          server_(yojimbo::GetDefaultAllocator(), key, yojimbo::Address("127.0.0.1", port), zlink_udp::Config(protocol), adapter_, zlink_udp::Now()),
          signals_(io_, SIGINT, SIGTERM) { server_.Start(yojimbo::MaxClients); Receive(); Tick();
#ifdef ZLINK_UDP_AUTH_MUTATION_INFLATE
        if(amplification_probe){ traffic_["127.0.0.1:9"].first=1; const uint8_t byte=0; Send(yojimbo::Address("127.0.0.1",9),&byte,1); }
#else
        (void)amplification_probe;
#endif
        signals_.async_wait([this](auto, int){
              for(const auto &entry:traffic_) std::fprintf(stderr,"TRAFFIC %s request=%llu response=%llu\n",entry.first.c_str(),(unsigned long long)entry.second.first,(unsigned long long)entry.second.second);
              std::fflush(stderr); io_.stop(); }); }
    void Run() { io_.run(); }
private:
    void Receive() {
        socket_.async_receive_from(boost::asio::buffer(buffer_), from_, [this](boost::system::error_code ec,size_t n){
            if (!ec) { auto addr=from_.address().to_string(); auto key=addr+":"+std::to_string(from_.port()); traffic_[key].first += n; adapter_.Push(yojimbo::Address(addr.c_str(),from_.port()),buffer_.data(),n); }
            Receive();
        });
    }
    void Send(const yojimbo::Address &to,const uint8_t *data,int size) {
        auto endpoint=udp::endpoint(boost::asio::ip::address_v4(boost::asio::ip::address_v4::bytes_type{to.GetAddress4()[0],to.GetAddress4()[1],to.GetAddress4()[2],to.GetAddress4()[3]}),to.GetPort());
        auto addr=endpoint.address().to_string()+":"+std::to_string(endpoint.port());
#ifdef ZLINK_UDP_AUTH_MUTATION_INFLATE
        auto packet=std::make_shared<std::vector<uint8_t>>(data,data+size); packet->push_back(0); const auto response_size=size+1;
#else
        auto packet=std::make_shared<std::vector<uint8_t>>(data,data+size); const auto response_size=size;
#endif
        socket_.async_send_to(boost::asio::buffer(*packet),endpoint,[this,packet,addr,response_size](boost::system::error_code ec,size_t){
            if(ec)return; auto &counts=traffic_[addr]; counts.second += static_cast<uint64_t>(response_size);
            if(counts.second>counts.first){std::fprintf(stderr,"AMPLIFICATION_FAIL %s request=%llu response=%llu\n",addr.c_str(),(unsigned long long)counts.first,(unsigned long long)counts.second); std::fflush(stderr);}
        });
    }
    void Tick() {
        timer_.expires_after(interval_); timer_.async_wait([this](boost::system::error_code ec){ if(ec)return;
            server_.ReceivePackets(); server_.AdvanceTime(zlink_udp::Now());
            for(int i=0;i<yojimbo::MaxClients;i++) if(server_.IsClientConnected(i)) for(int ch=0;ch<2;ch++) while(auto *message=server_.ReceiveMessage(i,ch)) {
                auto *reply=static_cast<zlink_udp::PayloadMessage*>(server_.CreateMessage(i,zlink_udp::PayloadMessageType));
                if(reply){reply->bytes=static_cast<zlink_udp::PayloadMessage*>(message)->bytes; server_.SendMessage(i,ch,reply);}
                server_.ReleaseMessage(i,message);
            }
            server_.SendPackets(); Tick(); });
    }
    boost::asio::io_context io_; udp::socket socket_; boost::asio::steady_timer timer_; std::chrono::milliseconds interval_;
    std::array<uint8_t,yojimbo::MaxAdapterPacketBytes> buffer_{}; udp::endpoint from_;
    zlink_udp::Adapter adapter_; yojimbo::Server server_; boost::asio::signal_set signals_;
    std::map<std::string,std::pair<uint64_t,uint64_t>> traffic_;
};
}
int main(int argc,char **argv) {
    if(argc<4||argc>5)return 64; uint16_t port=static_cast<uint16_t>(std::atoi(argv[1]));
    uint64_t protocol=std::strtoull(argv[2],nullptr,0); uint8_t key[yojimbo::KeyBytes]{};
    if(std::strlen(argv[3])!=yojimbo::KeyBytes*2)return 64;
    for(size_t i=0;i<sizeof key;i++){ unsigned x=0; std::sscanf(argv[3]+2*i,"%2x",&x); key[i]=static_cast<uint8_t>(x); }
    bool probe=argc==5&&std::strcmp(argv[4],"--amplification-mutation-test")==0;
    unsigned hz=argc==5&&!probe?static_cast<unsigned>(std::atoi(argv[4])):60; if(!hz||hz>1000)return 64;
    if(std::getenv("ZLINK_UDP_AUTH_TRACE")) netcode_log_level(NETCODE_LOG_LEVEL_DEBUG);
    if(!InitializeYojimbo())return 2; UdpServer(port,protocol,key,hz,probe).Run(); ShutdownYojimbo(); return 0;
}
