/*
 * Small OS helpers of CrossLinkEngine (BSD sockets / Winsock2, getifaddrs / GetAdaptersAddresses):
 * the CLNK discovery socket, the list of local IPv4 interfaces, host name, process id, driver registration probe.
 */
#ifndef CROSSLINK_NET_UTIL_HPP
#define CROSSLINK_NET_UTIL_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace crosslink {

struct NicInfo {
    std::string name;      /* interface name / friendly name */
    std::string ip;        /* IPv4 */
    std::string broadcast; /* directed broadcast */
};

std::vector<NicInfo> list_nics();
std::string host_name();
int current_pid();
bool windows_driver_registered(); /* "CrossLink Virtual ASIO" registration or the WDM endpoints (Windows only) */

/* UDP socket on the discovery port (SO_REUSEADDR, SO_BROADCAST): beacons to the directed broadcast of every NIC */
class DiscoverySocket {
public:
    ~DiscoverySocket() { close(); }
    bool open(uint16_t port);
    void close();
    void broadcast(const uint8_t *buf, size_t n, uint16_t port);
    void send_to(const std::string &ip, uint16_t port, const uint8_t *buf, size_t n);
    /* > 0 bytes, 0 timeout, < 0 error; src_ip receives the sender */
    int recv(uint8_t *buf, size_t cap, std::string &src_ip, int timeout_ms);

private:
    intptr_t sock_ = -1;
    std::vector<NicInfo> nics_;
    int64_t nics_t_ = 0;
};

} /* namespace crosslink */
#endif
