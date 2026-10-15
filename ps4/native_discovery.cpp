#include "native_discovery.hpp"
#include "steamlink/discovery.hpp"
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

void NativeDiscovery::finish(steamlink::UiState& state,int result) {
    keep_socket_ = (result == 0 && socket_ >= 0);
    if(socket_>=0 && !keep_socket_) sceNetSocketClose(socket_);
    if(pool_>=0 && !keep_socket_) sceNetPoolDestroy(pool_);
    if(!keep_socket_) { socket_=-1; pool_=-1; }
    state.searching=false; state.diagnostic_result=result;
    if(log_) std::fprintf(log_,"diagnostic complete; result=%d; staying alive for manual close\n",result);
}
int NativeDiscovery::take_socket() {
    const int socket = socket_;
    socket_ = -1;
    keep_socket_ = false;
    return socket;
}
void NativeDiscovery::start(steamlink::UiState& state, std::uint64_t client_id) {
    if(socket_>=0) sceNetSocketClose(socket_);
    if(pool_>=0) sceNetPoolDestroy(pool_);
    if(log_) std::fclose(log_);
    socket_=-1; pool_=-1; heartbeats_=0;
    host_count_=0; selected_=0; manual_selection_=false;
    net_test_running_=false; net_test_state_=steamlink::NetTestState::idle; net_test_ms_=0;
    state.searching=true; state.host_found=false; state.streaming_advertised=false;
    state.queries=0; state.diagnostic_result=-1; state.hostname.clear(); state.address.clear();
    state.host_count=0; state.host_slot.clear();
    state.target="255.255.255.255";
    log_=std::fopen("/data/steamlink-discovery.log","w");
    if(!log_) { finish(state,1); return; }
    std::setvbuf(log_,nullptr,_IONBF,0);
    std::fprintf(log_,"SteamLink PS4 UI " STEAMLINK_BUILD_VERSION "; pairing and session negotiation available\n");
    const auto module=static_cast<std::int32_t>(sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET));
    const auto init=sceNetInit();
    std::fprintf(log_,"load network module=%d\nsceNetInit=%d\n",module,init);
    // Raw video arrives in large bursts. A 64 KiB network pool retained only
    // about 28 MTU-sized datagrams and dropped the rest of every frame.
    pool_=sceNetPoolCreate("steamlink-ui-pool",16*1024*1024,0);
    if(pool_<0) { std::fprintf(log_,"pool=%d\n",pool_); finish(state,1); return; }
    socket_=sceNetSocket("steamlink-ui",ORBIS_NET_AF_INET,ORBIS_NET_SOCK_DGRAM,0);
    if(socket_<0) { std::fprintf(log_,"socket=%d\n",socket_); finish(state,1); return; }
    int enabled=1;
    if(sceNetSetsockopt(socket_,SOL_SOCKET,SO_BROADCAST,&enabled,sizeof(enabled))<0 ||
       sceNetSetsockopt(socket_,SOL_SOCKET,0x1200,&enabled,sizeof(enabled))<0) {
        std::fprintf(log_,"socket configuration failed\n"); finish(state,1); return;
    }
    sockaddr_in local{};
    local.sin_len=sizeof(local); local.sin_family=ORBIS_NET_AF_INET;
    // Directed diagnostics (used by shadPS4) need an ephemeral host port:
    // Steam already owns UDP 27036 on Windows and would otherwise receive its
    // own reply instead of the emulated guest socket.
    bool directed=false;
    if(FILE* probe=std::fopen("/data/steamlink-target.txt","r")) { directed=true; std::fclose(probe); }
    local.sin_port=directed?0:sceNetHtons(steamlink::discovery_port);
    if(sceNetBind(socket_,reinterpret_cast<OrbisNetSockaddr*>(&local),sizeof(local))<0) {
        std::fprintf(log_,"bind 27036 failed; trying ephemeral\n"); local.sin_port=0;
        if(sceNetBind(socket_,reinterpret_cast<OrbisNetSockaddr*>(&local),sizeof(local))<0) { finish(state,1); return; }
    }
    target_=sceNetHtonl(0xffffffff);
    if(FILE* file=std::fopen("/data/steamlink-target.txt","r")) {
        char address[64]{};
        const bool read=std::fgets(address,sizeof(address),file)!=nullptr;
        std::fclose(file);
        std::size_t length=std::strlen(address);
        while(length && (address[length-1]=='\n' || address[length-1]=='\r' || address[length-1]==' ' || address[length-1]=='\t')) address[--length]=0;
        if(!read || sceNetInetPton(ORBIS_NET_AF_INET,address,&target_)!=1) { std::fprintf(log_,"invalid target IPv4\n"); finish(state,1); return; }
        state.target=address;
    }
    std::fprintf(log_,"target=%s port=%u\n",state.target.c_str(),unsigned(steamlink::discovery_port));
    OrbisNetEtherAddr mac{};
    if(sceNetGetMacAddress(&mac,0)<0) { std::fprintf(log_,"MAC unavailable\n"); finish(state,1); return; }
    id_=client_id;
    mac_hex_.clear();
    for(const auto byte:mac.data) {
        char text[3]{};
        std::snprintf(text,sizeof(text),"%02x",unsigned(byte));
        mac_hex_+=text;
    }
    instance_=sceKernelGetProcessTime(); next_query_=instance_;
}
void NativeDiscovery::tick(steamlink::UiState& state) {
    if(socket_<0) return;
    // The socket stays open after discovery (pairing and streaming reuse it),
    // so the network test must keep polling it even when searching is over.
    if(!state.searching && !net_test_running_) return;
    const auto now=sceKernelGetProcessTime();
    if(state.searching && now>=next_query_) {
        if(state.queries>=10) { finish(state,state.host_found?0:2); return; }
        sockaddr_in target{};
        target.sin_len=sizeof(target); target.sin_family=ORBIS_NET_AF_INET;
        target.sin_port=sceNetHtons(steamlink::discovery_port); target.sin_addr.s_addr=target_;
        const auto bytes=steamlink::encode_discovery(id_,instance_,state.queries+1);
        const auto sent=sceNetSendto(socket_,bytes.data(),bytes.size(),0,reinterpret_cast<OrbisNetSockaddr*>(&target),sizeof(target));
        if(sent!=int(bytes.size())) { std::fprintf(log_,"send=%d\n",sent); finish(state,1); return; }
        ++state.queries; next_query_=now+1000000;
    }
    if(net_test_running_ && now>=net_test_deadline_us_) {
        net_test_running_=false;
        net_test_state_=steamlink::NetTestState::bad;
        net_test_ms_=0;
        if(log_) std::fprintf(log_,"net test timed out\n");
    }
    // Bounded receive work so a packet flood cannot starve rendering/input.
    static unsigned char buffer[65536];
    for(unsigned i=0;i<32;++i) {
        sockaddr_in source{}; OrbisNetSocklen_t length=sizeof(source);
        const auto count=sceNetRecvfrom(socket_,buffer,sizeof(buffer),0,reinterpret_cast<OrbisNetSockaddr*>(&source),&length);
        if(count<0) break;
        steamlink::Packet packet; steamlink::Status status; std::string error;
        const steamlink::Bytes bytes(buffer,buffer+count);
        if(!steamlink::decode_packet(bytes,packet,error) || packet.header.message_type!=1 || packet.header.client_id==id_ ||
           !steamlink::decode_status(packet.body,status,error)) continue;
        const auto ip=sceNetNtohl(source.sin_addr.s_addr);
        char address[32]{};
        std::snprintf(address,sizeof(address),"%u.%u.%u.%u",unsigned(ip>>24),unsigned((ip>>16)&255),unsigned((ip>>8)&255),unsigned(ip&255));
        const auto hostname=steamlink::printable(status.hostname);
        // Keep every responder: two Steam machines on the same LAN both answer
        // the broadcast, and the selected one drives pairing/streaming.
        unsigned index=host_count_;
        for(unsigned i=0;i<host_count_;++i)
            if(hosts_[i].client_id==packet.header.client_id) { index=i; break; }
        if(index==host_count_) {
            if(host_count_<max_hosts_) ++host_count_;
            else index=max_hosts_-1;
        }
        hosts_[index].address=address;
        hosts_[index].hostname=hostname;
        hosts_[index].port=status.connect_port;
        hosts_[index].streaming=status.streaming_enabled();
        hosts_[index].client_id=packet.header.client_id;
        if(!manual_selection_) {
            if(matches_preferred(address,hostname)) selected_=index;
            else if(selected_>=host_count_) selected_=0;
        }
        if(net_test_running_ && selected_<host_count_ && hosts_[selected_].client_id==packet.header.client_id) {
            const auto rtt=now-net_test_send_us_;
            net_test_ms_=unsigned(rtt/1000);
            net_test_state_=net_test_ms_<15?steamlink::NetTestState::good:
                net_test_ms_<40?steamlink::NetTestState::limited:steamlink::NetTestState::bad;
            net_test_running_=false;
            if(log_) std::fprintf(log_,"net test host=%s rtt=%ums\n",hostname.c_str(),net_test_ms_);
        }
        publish(state);
        std::fprintf(log_,"host=%s address=%s connect_port=%u streaming=%d client_id=%llu selected=%u/%u\n",
            hostname.c_str(), address, unsigned(status.connect_port), status.streaming_enabled(),
            static_cast<unsigned long long>(packet.header.client_id), selected_+1, host_count_);
    }
}
void NativeDiscovery::heartbeat() {
    if(log_ && heartbeats_<10) { std::fprintf(log_,"alive after diagnostic\n"); ++heartbeats_; }
}

// Releases everything discovery owns. Called once from the ordered shutdown
// path in main() after the streaming session stopped: while a session is live
// the socket belongs to NativeStreaming (take_socket) and is closed there.
void NativeDiscovery::shutdown() {
    if(socket_>=0) { sceNetSocketClose(socket_); socket_=-1; }
    if(pool_>=0) { sceNetPoolDestroy(pool_); pool_=-1; }
    if(log_) {
        std::fprintf(log_,"discovery shutdown\n");
        std::fclose(log_);
        log_=nullptr;
    }
    keep_socket_=false;
    net_test_running_=false;
}

// Publishes the selected host into the UI state (hostname/address/port plus
// the "1/N" slot when more than one Steam PC answered).
void NativeDiscovery::publish(steamlink::UiState& state) {
    if(!host_count_) return;
    if(selected_>=host_count_) selected_=0;
    const auto& host=hosts_[selected_];
    state.host_found=true;
    state.hostname=host.hostname;
    state.address=host.address;
    state.host_port=host.port;
    state.streaming_advertised=host.streaming;
    state.host_count=host_count_;
    state.host_slot=host_count_>1 ? std::to_string(selected_+1)+"/"+std::to_string(host_count_) : std::string();
    host_client_id_=host.client_id;
    // The computers page lists every responder; `paired` marks the host this
    // console is paired with so the list never shows the selected PC twice.
    state.hosts.clear();
    for(unsigned i=0;i<host_count_;++i)
        state.hosts.push_back({hosts_[i].hostname,hosts_[i].address,hosts_[i].streaming,
            matches_preferred(hosts_[i].address,hosts_[i].hostname)});
}

void NativeDiscovery::select_next(steamlink::UiState& state) {
    if(host_count_<2) return;
    selected_=(selected_+1)%host_count_;
    manual_selection_=true;
    publish(state);
    if(log_) std::fprintf(log_,"host selection=%u/%u host=%s address=%s\n",
        selected_+1,host_count_,state.hostname.c_str(),state.address.c_str());
}

void NativeDiscovery::select_host(unsigned index, steamlink::UiState& state) {
    if(index>=host_count_) return;
    selected_=index;
    manual_selection_=true;
    publish(state);
    if(log_) std::fprintf(log_,"host selected=%u/%u host=%s address=%s\n",
        selected_+1,host_count_,state.hostname.c_str(),state.address.c_str());
}

// Directed round trip: one discovery query to the selected host, timed until
// its status reply lands. Classification thresholds follow the reference
// client's "good/limited" wording (LAN should stay well under 15 ms).
void NativeDiscovery::start_network_test(steamlink::UiState& state) {
    (void)state; // the result is published through net_test_state()/net_test_ms()
    if(socket_<0 || !host_count_ || selected_>=host_count_) {
        net_test_state_=steamlink::NetTestState::idle;
        net_test_ms_=0;
        return;
    }
    sockaddr_in target{};
    target.sin_len=sizeof(target); target.sin_family=ORBIS_NET_AF_INET;
    target.sin_port=sceNetHtons(hosts_[selected_].port?hosts_[selected_].port:steamlink::discovery_port);
    if(sceNetInetPton(ORBIS_NET_AF_INET,hosts_[selected_].address.c_str(),&target.sin_addr.s_addr)!=1) {
        net_test_state_=steamlink::NetTestState::bad;
        net_test_ms_=0;
        return;
    }
    const auto now=sceKernelGetProcessTime();
    const auto bytes=steamlink::encode_discovery(id_,instance_,0xFFFFu);
    const auto sent=sceNetSendto(socket_,bytes.data(),bytes.size(),0,reinterpret_cast<OrbisNetSockaddr*>(&target),sizeof(target));
    if(sent!=int(bytes.size())) {
        net_test_state_=steamlink::NetTestState::bad;
        net_test_ms_=0;
        if(log_) std::fprintf(log_,"net test send failed=%d\n",sent);
        return;
    }
    net_test_running_=true;
    net_test_send_us_=now;
    net_test_deadline_us_=now+2500000ull;
    net_test_state_=steamlink::NetTestState::running;
    net_test_ms_=0;
    if(log_) std::fprintf(log_,"net test started host=%s address=%s\n",
        hosts_[selected_].hostname.c_str(),hosts_[selected_].address.c_str());
}

void NativeDiscovery::set_preferred(const std::string& address, const std::string& hostname) {
    preferred_address_=address;
    preferred_hostname_=hostname;
    if(manual_selection_) return;
    for(unsigned i=0;i<host_count_;++i)
        if(matches_preferred(hosts_[i].address,hosts_[i].hostname)) { selected_=i; return; }
}

bool NativeDiscovery::matches_preferred(const std::string& address, const std::string& hostname) const {
    if(!preferred_address_.empty() && address==preferred_address_) return true;
    if(preferred_hostname_.empty() || hostname.empty()) return false;
    if(preferred_hostname_.size()!=hostname.size()) return false;
    for(std::size_t i=0;i<hostname.size();++i) {
        const auto a=static_cast<unsigned char>(hostname[i]);
        const auto b=static_cast<unsigned char>(preferred_hostname_[i]);
        const auto lower=[](unsigned char c){ return c>='A' && c<='Z' ? static_cast<unsigned char>(c-'A'+'a') : c; };
        if(lower(a)!=lower(b)) return false;
    }
    return true;
}
