/*
 * CrossLink v1.6.1-auto-lan — Always-On RT-Safe LAN Fabric Discovery & Hot-Plug Agent
 *
 * Runs strictly on a low-priority background service thread (THREAD_PRIORITY_BELOW_NORMAL on Windows),
 * 100% isolated from WASAPI/ASIO/CoreAudio RT callbacks (0 locks, 0 allocations in RT).
 *
 *  - Listens on UDP :50217 (Multicast 239.255.50.200 + Broadcast) for ChronoOS CFAB1 Server Announce
 *    and DISCOVER_NOW pulses.
 *  - Monitors OS audio device hot-plug events (Windows IMMNotificationClient, POSIX periodic check)
 *    and pushes updated node + audio device inventory to ChronoOS within < 500 ms.
 */
#ifndef CROSSLINK_FABRIC_AGENT_HPP
#define CROSSLINK_FABRIC_AGENT_HPP

#include "cl_multi_device.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace crosslink {

struct FabricAgentStatus {
    bool        running = false;
    std::string node_id;
    std::string local_ip;
    std::string server_ip;
    uint16_t    server_http_port = 8080u;
    uint32_t    device_count = 0u;
    uint64_t    beacons_rx = 0u;
    uint64_t    inventories_tx = 0u;
    uint64_t    hotplug_events = 0u;
};

class FabricDiscoveryAgent {
public:
    FabricDiscoveryAgent();
    ~FabricDiscoveryAgent();

    bool start(const std::string &node_name = "", const std::string &initial_server_ip = "");
    void stop();
    void trigger_immediate_push() noexcept;

    FabricAgentStatus status() const;

    /* Helper exposed for tests & serialization */
    static std::string build_inventory_json(const std::string &node_id,
                                            const std::string &local_ip,
                                            const std::vector<LocalDeviceDesc> &devs);
    static std::string detect_local_hostname();
    static std::string detect_local_lan_ip(const std::string &peer_ip);

private:
    void worker_loop();
    void push_inventory_to_server(int udp_sock, const std::string &srv_ip, uint16_t http_port,
                                  const std::vector<LocalDeviceDesc> &devs);

    std::atomic<bool>     running_{false};
    std::atomic<bool>     stop_req_{false};
    std::atomic<bool>     dirty_{true};
    std::atomic<uint64_t> hotplug_events_{0u};
    std::atomic<uint64_t> beacons_rx_{0u};
    std::atomic<uint64_t> inventories_tx_{0u};
    std::thread           worker_;

    mutable std::mutex    m_;
    std::string           node_id_;
    std::string           local_ip_;
    std::string           server_ip_;
    uint16_t              server_http_port_ = 8080u;
    uint32_t              device_count_ = 0u;
    uint64_t              seq_nonce_ = 1u;
};

} /* namespace crosslink */
#endif /* CROSSLINK_FABRIC_AGENT_HPP */
