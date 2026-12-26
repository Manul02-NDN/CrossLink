/*
 * ChronoServerController — Native Zero-Dependency HTTP/1.1 + JSON Client for ChronoOS v1.6.0
 *
 * Implements:
 *   - 1-to-1 browser-style authentication (Sign In, Remember Session token-only without plaintext
 *     password on disk, Request Role + auto-promotion polling, default admin/admin prompt dismiss,
 *     Admin pending-request Approve/Reject, automatic HMAC-SHA256-64 tandem key fetch).
 *   - Centralized LAN Audio Fabric (CFAB1) topology sync, cross-PC route creation, remote Primary
 *     Audio Output selection, and global Fabric Snapshots.
 *   - Server control (ON AIR, 260-ch RF64 Recorder, CSPL2 Preamps, Virtual Soundcheck transport,
 *     GitHub Cloud Update check, Safe Reboot/Shutdown).
 */
#ifndef CROSSLINK_SERVER_CTRL_HPP
#define CROSSLINK_SERVER_CTRL_HPP

#include "chrono/chrono_fabric.h"
#include "cl_multi_device.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace crosslink {

struct PendingRoleRequest {
    std::string username;
    std::string requested_role;
    uint8_t     aux_bus = 0u;
    std::string note;
};

struct FabricNodeView {
    std::string                  node_id;
    std::string                  ip;
    bool                         is_stagebox = false;
    bool                         allow_central = true;
    uint64_t                     last_seen_unix = 0u;
    std::vector<LocalDeviceDesc> devices;
};

struct FabricRouteView {
    uint32_t    route_id = 0u;
    std::string src_node;
    uint8_t     src_dev_id = 0u;
    uint16_t    src_ch = 0u;
    std::string dst_node;
    uint8_t     dst_dev_id = 0u;
    uint16_t    dst_ch = 0u;
    int16_t     gain_db_x10 = 0;
    uint8_t     flags = CHRONO_ROUTE_FLAG_ACTIVE;
    int16_t     trunk_tx_ch = -1;
    int16_t     trunk_rx_ch = -1;
    std::string label;
};

struct ServerSessionState {
    bool        connected = false;
    bool        pending_approval = false;
    bool        is_owner = false;
    bool        suggest_credential_change = false;
    bool        remember_session = true;
    uint8_t     aux_bus = 0u;
    std::string server_url = "http://127.0.0.1:8080";
    std::string username;
    std::string role; /* "OwnerAdmin", "Admin", "Engineer", "Talent", "Observer", "Pending" */
    std::string token;
    std::string tandem_key_hex;
    std::string last_error;

    /* Live server telemetry */
    std::string server_version;
    bool        on_air_locked = false;
    bool        rec_active = false;
    double      lufs_m = -70.0;
    double      dbtp = -70.0;
    double      rt_jitter_max_us = 0.0;
    std::string github_status;
    std::string mt_state = "STOPPED";
    uint32_t    pending_requests_count = 0u;
};

class ChronoServerController {
public:
    ChronoServerController();

    /* Session storage path (never stores plaintext passwords!) */
    static std::string default_session_path();
    void set_session_path(const std::string &path);

    /* Auth & Role Lifecycle */
    bool login(const std::string &server_url, const std::string &username,
               const std::string &password, bool remember_session, std::string &err);
    void logout();
    bool restore_saved_session(std::string &err);
    bool request_role(const std::string &server_url, const std::string &username,
                      const std::string &password, const std::string &role,
                      uint8_t aux_bus, const std::string &note, std::string &err);
    bool poll_pending_approval(bool &approved_now, std::string &err);
    bool change_credentials(const std::string &old_pw, const std::string &new_user,
                            const std::string &new_pw, std::string &err);
    bool dismiss_default_creds_prompt(std::string &err);

    /* Admin User Management */
    bool fetch_pending_requests(std::vector<PendingRoleRequest> &out, std::string &err);
    bool decide_role_request(const std::string &username, bool approve, std::string &err);

    /* Tandem Key Auto-Provisioning */
    bool fetch_tandem_key(std::string &key_hex_out, std::string &err);

    /* Centralized LAN Fabric API */
    bool register_local_node(const std::string &node_id, const std::string &local_ip,
                             bool allow_central, const std::vector<LocalDeviceDesc> &devices,
                             std::string &err);
    bool fetch_fabric_topology(std::vector<FabricNodeView> &nodes_out,
                               std::vector<FabricRouteView> &routes_out,
                               std::string &err);
    bool set_fabric_route(const FabricRouteView &r, bool remove_route, std::string &err);
    bool set_remote_device_config(const std::string &node_id, uint8_t dev_id,
                                  bool is_primary_out, bool is_attached, std::string &err);
    bool save_fabric_scene(const std::string &name, std::string &err);
    bool load_fabric_scene(const std::string &name, std::string &err);

    /* v1.4.0 LAN MIDI Matrix, CTRP1 Transport/Setlist & USB Ingest */
    bool set_fabric_midi_route(const std::string &src_node, uint8_t src_port,
                               const std::string &dst_node, uint8_t dst_port,
                               uint8_t ch_filter, int32_t offset_samples,
                               const std::string &label, bool remove_route, uint32_t route_id, std::string &err);
    bool trigger_midi_panic(std::string &err);
    bool set_multitrack_mode(const std::string &mode, std::string &err);
    bool send_ctrp_cmd(const std::string &cmd, uint16_t marker_idx, uint32_t bpm_x100, uint64_t seek_sample, std::string &err);
    bool trigger_usb_import(const std::string &source_dir, std::string &err);

    /* Direct Server Controls */
    bool poll_telemetry(std::string &err);
    bool set_on_air(bool lock, std::string &err);
    bool set_recorder(bool start, std::string &err);
    bool set_preamp(uint16_t ch, double gain_db, std::string &err);
    bool set_multitrack_transport(const std::string &action, const std::string &session_id, std::string &err);
    bool check_github_update(std::string &status_out, std::string &err);
    bool request_server_power(const std::string &action, std::string &err);

    /* Role capability checks */
    ServerSessionState session() const;
    bool can_edit_fabric() const;
    bool can_manage_users() const;
    bool is_observer() const;

    /* Low-level HTTP helper (exposed for tests) */
    static bool http_request(const std::string &base_url, const std::string &method,
                             const std::string &path, const std::string &body,
                             const std::string &bearer_token,
                             int &status_code, std::string &resp_body, std::string &err);

private:
    void save_session_locked() const;
    void delete_session_file() const;

    mutable std::mutex m_;
    ServerSessionState st_;
    std::string        session_path_;
};

} /* namespace crosslink */
#endif /* CROSSLINK_SERVER_CTRL_HPP */
