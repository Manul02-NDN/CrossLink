#include "cl_net_util.hpp"

#include <chrono>
#include <cstring>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace crosslink {

namespace {
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#if defined(_WIN32)
struct WsaInit {
    WsaInit() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
};
void wsa() { static WsaInit w; }
#else
void wsa() {}
#endif
} /* namespace */

std::vector<NicInfo> list_nics() {
    std::vector<NicInfo> v;
#if defined(_WIN32)
    ULONG len = 16384;
    std::vector<uint8_t> buf(len);
    auto *aa = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
    ULONG r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, aa, &len);
    if (r == ERROR_BUFFER_OVERFLOW) {
        buf.resize(len);
        aa = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
        r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, aa, &len);
    }
    if (r != NO_ERROR) return v;
    for (auto *a = aa; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto *u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto *sin = reinterpret_cast<const sockaddr_in *>(u->Address.lpSockaddr);
            const uint32_t ip = ntohl(sin->sin_addr.s_addr);
            const uint32_t mask = u->OnLinkPrefixLength >= 32 ? 0xFFFFFFFFu : (u->OnLinkPrefixLength == 0 ? 0u : ~((1u << (32u - u->OnLinkPrefixLength)) - 1u));
            in_addr b{};
            b.s_addr = htonl(ip | ~mask);
            char s1[32], s2[32], nm[256];
            inet_ntop(AF_INET, &sin->sin_addr, s1, sizeof(s1));
            inet_ntop(AF_INET, &b, s2, sizeof(s2));
            WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, nm, sizeof(nm), nullptr, nullptr);
            v.push_back(NicInfo{ nm, s1, s2 });
        }
    }
#else
    ifaddrs *ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return v;
    for (ifaddrs *p = ifa; p != nullptr; p = p->ifa_next) {
        if (p->ifa_addr == nullptr || p->ifa_addr->sa_family != AF_INET) continue;
        if ((p->ifa_flags & IFF_UP) == 0u || (p->ifa_flags & IFF_LOOPBACK) != 0u) continue;
        char s1[32] = {}, s2[32] = {};
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(p->ifa_addr)->sin_addr, s1, sizeof(s1));
        if ((p->ifa_flags & IFF_BROADCAST) != 0u && p->ifa_broadaddr != nullptr)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(p->ifa_broadaddr)->sin_addr, s2, sizeof(s2));
        v.push_back(NicInfo{ p->ifa_name, s1, s2 });
    }
    freeifaddrs(ifa);
#endif
    return v;
}

std::string host_name() {
    wsa();
    char b[256] = {};
    if (gethostname(b, sizeof(b) - 1) != 0) return "crosslink";
    std::string s(b);
    const size_t dot = s.find(".local");
    if (dot != std::string::npos) s.resize(dot);
    return s;
}

int current_pid() {
#if defined(_WIN32)
    return static_cast<int>(GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}

bool windows_driver_registered() {
#if defined(_WIN32)
    HKEY k = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\CrossLink ASIO (ULAC-256)", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegCloseKey(k);
        return true;
    }
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\ASIO\\CrossLink Virtual ASIO", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegCloseKey(k);
        return true;
    }
    return false;
#else
    return false;
#endif
}

bool DiscoverySocket::open(uint16_t port) {
    wsa();
    close();
#if defined(_WIN32)
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
    BOOL on = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&on), sizeof(on));
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&on), sizeof(on));
#else
    int s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return false;
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
#endif
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
#if defined(_WIN32)
        closesocket(s);
#else
        ::close(s);
#endif
        return false;
    }
    sock_ = static_cast<intptr_t>(s);
    return true;
}

void DiscoverySocket::close() {
    if (sock_ < 0) return;
#if defined(_WIN32)
    closesocket(static_cast<SOCKET>(sock_));
#else
    ::close(static_cast<int>(sock_));
#endif
    sock_ = -1;
}

void DiscoverySocket::send_to(const std::string &ip, uint16_t port, const uint8_t *buf, size_t n) {
    if (sock_ < 0) return;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) return;
#if defined(_WIN32)
    ::sendto(static_cast<SOCKET>(sock_), reinterpret_cast<const char *>(buf), static_cast<int>(n), 0, reinterpret_cast<sockaddr *>(&a), sizeof(a));
#else
    ::sendto(static_cast<int>(sock_), buf, n, 0, reinterpret_cast<sockaddr *>(&a), sizeof(a));
#endif
}

void DiscoverySocket::broadcast(const uint8_t *buf, size_t n, uint16_t port) {
    const int64_t t = now_ms();
    if (nics_.empty() || t - nics_t_ > 10000) { nics_ = list_nics(); nics_t_ = t; }
    bool any = false;
    for (const auto &nic : nics_) {
        if (nic.broadcast.empty()) continue;
        send_to(nic.broadcast, port, buf, n);
        any = true;
    }
    if (!any) send_to("255.255.255.255", port, buf, n);
}

int DiscoverySocket::recv(uint8_t *buf, size_t cap, std::string &src_ip, int timeout_ms) {
    if (sock_ < 0) return -1;
#if defined(_WIN32)
    WSAPOLLFD p{};
    p.fd = static_cast<SOCKET>(sock_);
    p.events = POLLRDNORM;
    if (WSAPoll(&p, 1, timeout_ms) <= 0) return 0;
    sockaddr_in a{};
    int al = sizeof(a);
    const int r = ::recvfrom(static_cast<SOCKET>(sock_), reinterpret_cast<char *>(buf), static_cast<int>(cap), 0, reinterpret_cast<sockaddr *>(&a), &al);
#else
    pollfd p{};
    p.fd = static_cast<int>(sock_);
    p.events = POLLIN;
    if (::poll(&p, 1, timeout_ms) <= 0) return 0;
    sockaddr_in a{};
    socklen_t al = sizeof(a);
    const int r = static_cast<int>(::recvfrom(static_cast<int>(sock_), buf, cap, 0, reinterpret_cast<sockaddr *>(&a), &al));
#endif
    if (r <= 0) return r;
    char s[32] = {};
    inet_ntop(AF_INET, &a.sin_addr, s, sizeof(s));
    src_ip = s;
    return r;
}

} /* namespace crosslink */
