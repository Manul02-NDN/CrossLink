#include "cl_fabric_agent.hpp"
#include "cl_server_ctrl.hpp"
#include "chrono/chrono_fabric.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmdeviceapi.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace crosslink {

namespace {

std::string json_esc(const std::string &s) {
    std::string o;
    o.reserve(s.size() + 8u);
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '"') o += "\\\"";
        else if (static_cast<unsigned char>(c) >= 0x20u) o.push_back(c);
    }
    return o;
}

bool extract_json_str(const std::string &j, const char *key, std::string &out) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t p = j.find(needle);
    if (p == std::string::npos) return false;
    p = j.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) ++p;
    if (p >= j.size() || j[p] != '"') return false;
    ++p;
    std::string r;
    while (p < j.size() && j[p] != '"') {
        if (j[p] == '\\' && p + 1u < j.size()) { ++p; r.push_back(j[p]); }
        else r.push_back(j[p]);
        ++p;
    }
    out = std::move(r);
    return true;
}

#if defined(_WIN32)
/* Event-driven Windows Audio Endpoint Hot-Plug listener (strictly non-RT COM thread) */
class WinAudioHotplugClient final : public IMMNotificationClient {
public:
    WinAudioHotplugClient(std::atomic<bool> &dirty, std::atomic<uint64_t> &cnt)
        : dirty_(dirty), cnt_(cnt) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        const long v = ref_.fetch_sub(1) - 1;
        if (v <= 0) { delete this; return 0; }
        return static_cast<ULONG>(v);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID **ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        cnt_.fetch_add(1u, std::memory_order_relaxed);
        dirty_.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        cnt_.fetch_add(1u, std::memory_order_relaxed);
        dirty_.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        cnt_.fetch_add(1u, std::memory_order_relaxed);
        dirty_.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override {
        cnt_.fetch_add(1u, std::memory_order_relaxed);
        dirty_.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

private:
    std::atomic<long>      ref_{1};
    std::atomic<bool>     &dirty_;
    std::atomic<uint64_t> &cnt_;
};
#endif

} /* namespace */

FabricDiscoveryAgent::FabricDiscoveryAgent() = default;
FabricDiscoveryAgent::~FabricDiscoveryAgent() { stop(); }

std::string FabricDiscoveryAgent::detect_local_hostname() {
    char buf[128]{};
#if defined(_WIN32)
    DWORD sz = static_cast<DWORD>(sizeof(buf) - 1u);
    if (GetComputerNameA(buf, &sz) && buf[0] != '\0') return std::string(buf);
#else
    if (::gethostname(buf, sizeof(buf) - 1u) == 0 && buf[0] != '\0') return std::string(buf);
#endif
    return "CrossLink-PC";
}

std::string FabricDiscoveryAgent::detect_local_lan_ip(const std::string &peer_ip) {
#if defined(_WIN32)
    WSADATA wsa{};
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
#else
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return "127.0.0.1";
#endif
    struct sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(CHRONO_PORT_FABRIC);
    const char *probe = (!peer_ip.empty() && peer_ip != "127.0.0.1") ? peer_ip.c_str() : CHRONO_FABRIC_MCAST_ADDR;
    if (::inet_pton(AF_INET, probe, &dst.sin_addr) != 1) {
        ::inet_pton(AF_INET, CHRONO_FABRIC_MCAST_ADDR, &dst.sin_addr);
    }
    std::string res = "127.0.0.1";
    if (::connect(s, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst)) == 0) {
        struct sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (::getsockname(s, reinterpret_cast<struct sockaddr *>(&local), &len) == 0) {
            char ipbuf[INET_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET, &local.sin_addr, ipbuf, sizeof(ipbuf)) != nullptr && ipbuf[0] != '\0') {
                res = ipbuf;
            }
        }
    }
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif
    return res;
}

std::string FabricDiscoveryAgent::build_inventory_json(const std::string &node_id,
                                                       const std::string &local_ip,
                                                       const std::vector<LocalDeviceDesc> &devs) {
    std::ostringstream ss;
    ss << "{\"node_id\":\"" << json_esc(node_id)
       << "\",\"ip\":\"" << json_esc(local_ip)
       << "\",\"allow_central\":true,\"devices\":[";
    const size_t n = std::min<size_t>(devs.size(), CHRONO_FABRIC_MAX_DEVS_PER_NODE);
    for (size_t i = 0u; i < n; ++i) {
        if (i > 0u) ss << ",";
        const auto &d = devs[i];
        ss << "{\"dev_id\":" << static_cast<unsigned>(d.dev_id)
           << ",\"kind\":" << static_cast<unsigned>(d.kind)
           << ",\"in_ch\":" << d.in_channels
           << ",\"out_ch\":" << d.out_channels
           << ",\"is_attached\":" << (d.is_attached ? "true" : "false")
           << ",\"is_primary_out\":" << (d.is_primary_out ? "true" : "false")
           << ",\"name\":\"" << json_esc(d.name)
           << "\",\"backend\":\"" << json_esc(d.backend) << "\"}";
    }
    ss << "]}";
    return ss.str();
}

bool FabricDiscoveryAgent::start(const std::string &node_name, const std::string &initial_server_ip) {
    if (running_.exchange(true)) return true;
    stop_req_.store(false, std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_);
        node_id_ = node_name.empty() ? detect_local_hostname() : node_name;
        server_ip_ = initial_server_ip;
        local_ip_ = detect_local_lan_ip(server_ip_);
    }
    worker_ = std::thread([this]() { worker_loop(); });
    return true;
}

void FabricDiscoveryAgent::stop() {
    if (!running_.load(std::memory_order_acquire)) return;
    stop_req_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
}

void FabricDiscoveryAgent::trigger_immediate_push() noexcept {
    dirty_.store(true, std::memory_order_release);
}

FabricAgentStatus FabricDiscoveryAgent::status() const {
    std::lock_guard<std::mutex> lk(m_);
    FabricAgentStatus s{};
    s.running = running_.load(std::memory_order_acquire);
    s.node_id = node_id_;
    s.local_ip = local_ip_;
    s.server_ip = server_ip_;
    s.server_http_port = server_http_port_;
    s.device_count = device_count_;
    s.beacons_rx = beacons_rx_.load(std::memory_order_relaxed);
    s.inventories_tx = inventories_tx_.load(std::memory_order_relaxed);
    s.hotplug_events = hotplug_events_.load(std::memory_order_relaxed);
    return s;
}

void FabricDiscoveryAgent::push_inventory_to_server(int udp_sock, const std::string &srv_ip, uint16_t http_port,
                                                    const std::vector<LocalDeviceDesc> &devs) {
    if (srv_ip.empty()) return;
    std::string nid, lip;
    uint64_t seq = 0u;
    {
        std::lock_guard<std::mutex> lk(m_);
        nid = node_id_;
        lip = detect_local_lan_ip(srv_ip);
        local_ip_ = lip;
        device_count_ = static_cast<uint32_t>(devs.size());
        seq = seq_nonce_++;
    }
    const std::string js = build_inventory_json(nid, lip, devs);

    /* Fast path: UDP CFAB1 NODE_INVENTORY (:50217) when <= 3800 bytes (zero TCP overhead on ChronoOS CPU 0-1) */
    if (udp_sock >= 0 && js.size() <= 3800u) {
        std::vector<uint8_t> pkt(chrono::fabric::kCfabHeaderBytes + js.size());
        const size_t n = chrono::fabric::pack_cfab_packet(
            pkt.data(), pkt.size(),
            CHRONO_CFAB_TYPE_NODE_INVENTORY, CHRONO_CFAB_FLAG_ALLOW_CENTRAL,
            seq, nid.c_str(), static_cast<uint16_t>(devs.size()),
            reinterpret_cast<const uint8_t *>(js.data()), static_cast<uint16_t>(js.size()), nullptr);
        if (n > 0u) {
            struct sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(CHRONO_PORT_FABRIC);
            if (::inet_pton(AF_INET, srv_ip.c_str(), &dst.sin_addr) == 1) {
#if defined(_WIN32)
                (void)sendto(static_cast<SOCKET>(udp_sock), reinterpret_cast<const char *>(pkt.data()),
                             static_cast<int>(n), 0, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst));
#else
                (void)::sendto(udp_sock, pkt.data(), n, 0,
                               reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst));
#endif
                inventories_tx_.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        }
    }

    /* Fallback for very large device inventories: direct LAN HTTP POST /api/v1/fabric/node/register */
    int sc = 0;
    std::string resp, err;
    const std::string base = "http://" + srv_ip + ":" + std::to_string(http_port);
    if (ChronoServerController::http_request(base, "POST", "/api/v1/fabric/node/register", js, "", sc, resp, err) && sc == 200) {
        inventories_tx_.fetch_add(1u, std::memory_order_relaxed);
    }
}

void FabricDiscoveryAgent::worker_loop() {
#if defined(_WIN32)
    /* Strict isolation from RT audio callbacks: run discovery at BELOW_NORMAL priority */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *imm_enum = nullptr;
    WinAudioHotplugClient *hotplug_cb = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&imm_enum))) && imm_enum) {
        hotplug_cb = new WinAudioHotplugClient(dirty_, hotplug_events_);
        (void)imm_enum->RegisterEndpointNotificationCallback(hotplug_cb);
    }
    WSADATA wsa{};
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const bool sock_ok = (sock != INVALID_SOCKET);
#else
    int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    const bool sock_ok = (sock >= 0);
#endif

    if (sock_ok) {
        int reuse = 1;
        int bcast = 1;
#if defined(_WIN32)
        (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
        (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&bcast), sizeof(bcast));
#else
        int nosig = 1;
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
        (void)::setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#else
        (void)nosig;
#endif
        (void)::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        (void)::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
#endif
        struct sockaddr_in baddr{};
        baddr.sin_family = AF_INET;
        baddr.sin_addr.s_addr = htonl(INADDR_ANY);
        baddr.sin_port = htons(CHRONO_PORT_FABRIC);
        if (::bind(sock, reinterpret_cast<struct sockaddr *>(&baddr), sizeof(baddr)) == 0) {
            struct ip_mreq mreq{};
            ::inet_pton(AF_INET, CHRONO_FABRIC_MCAST_ADDR, &mreq.imr_multiaddr);
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);
#if defined(_WIN32)
            (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&mreq), sizeof(mreq));
#else
            (void)::setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
#endif
        }
    }

    std::vector<LocalDeviceDesc> cached_devs = MultiDeviceRack::enumerate_audio_devices();
    auto last_push = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto last_rescan = std::chrono::steady_clock::now();

    while (!stop_req_.load(std::memory_order_acquire)) {
        if (sock_ok) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 150000; /* 150 ms wakeup for snappy < 0.5 s hot-plug push */
#if defined(_WIN32)
            const int sr = select(0, &rfds, nullptr, nullptr, &tv);
#else
            const int sr = ::select(sock + 1, &rfds, nullptr, nullptr, &tv);
#endif
            if (sr > 0 && FD_ISSET(sock, &rfds)) {
                uint8_t buf[1024];
                struct sockaddr_in src{};
                socklen_t slen = sizeof(src);
#if defined(_WIN32)
                const int n = recvfrom(sock, reinterpret_cast<char *>(buf), static_cast<int>(sizeof(buf)), 0,
                                       reinterpret_cast<struct sockaddr *>(&src), &slen);
#else
                const ssize_t n = ::recvfrom(sock, buf, sizeof(buf), 0,
                                             reinterpret_cast<struct sockaddr *>(&src), &slen);
#endif
                if (n > 0) {
                    chrono::fabric::CfabHeader hdr{};
                    const uint8_t *pl = nullptr;
                    if (chrono::fabric::verify_cfab_packet(buf, static_cast<size_t>(n), nullptr, false, hdr, &pl)) {
                        if (hdr.msg_type == CHRONO_CFAB_TYPE_SERVER_ANNOUNCE ||
                            hdr.msg_type == CHRONO_CFAB_TYPE_DISCOVER_NOW) {
                            beacons_rx_.fetch_add(1u, std::memory_order_relaxed);
                            char src_ip[INET_ADDRSTRLEN]{};
                            ::inet_ntop(AF_INET, &src.sin_addr, src_ip, sizeof(src_ip));
                            std::string js(reinterpret_cast<const char *>(pl), hdr.payload_len);
                            std::string ann_ip;
                            if (!extract_json_str(js, "ip", ann_ip) || ann_ip.empty() || ann_ip == "127.0.0.1") {
                                ann_ip = src_ip;
                            }
                            if (!ann_ip.empty() && ann_ip != "0.0.0.0") {
                                std::lock_guard<std::mutex> lk(m_);
                                server_ip_ = ann_ip;
                            }
                            if (hdr.msg_type == CHRONO_CFAB_TYPE_DISCOVER_NOW) {
                                dirty_.store(true, std::memory_order_release);
                            }
                        }
                    }
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }

        const auto now = std::chrono::steady_clock::now();
        const bool hotplug_dirty = dirty_.exchange(false, std::memory_order_acq_rel);
        /* Event-Driven Device Enumeration: on Windows, ONLY re-enumerate when IMMNotificationClient fires a real
           hardware event (NEVER poll WASAPI/ASIO on a timer — prevents disturbing VB-Audio Matrix / DAW slots!). */
#if defined(_WIN32)
        if (hotplug_dirty) {
            cached_devs = MultiDeviceRack::enumerate_audio_devices();
            last_rescan = now;
        }
#else
        if (hotplug_dirty || (now - last_rescan) >= std::chrono::seconds(15)) {
            cached_devs = MultiDeviceRack::enumerate_audio_devices();
            last_rescan = now;
        }
#endif
        std::string srv_ip;
        uint16_t hport = 8080u;
        {
            std::lock_guard<std::mutex> lk(m_);
            srv_ip = server_ip_;
            hport = server_http_port_;
        }
        if (!srv_ip.empty() && (hotplug_dirty || (now - last_push) >= std::chrono::seconds(2))) {
            push_inventory_to_server(sock_ok ? static_cast<int>(sock) : -1, srv_ip, hport, cached_devs);
            last_push = now;
        }
    }

    if (sock_ok) {
#if defined(_WIN32)
        closesocket(sock);
#else
        ::close(sock);
#endif
    }
#if defined(_WIN32)
    if (imm_enum) {
        if (hotplug_cb) {
            (void)imm_enum->UnregisterEndpointNotificationCallback(hotplug_cb);
            hotplug_cb->Release();
        }
        imm_enum->Release();
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
#endif
}

} /* namespace crosslink */
