/*
 * test_server_auth_and_roles — CrossLink v1.3.0-fabric authentication & RBAC certification test:
 *   - Admin login (admin / admin) -> 200 OK, auto-provisions tandem_key_hex, saves token-only session
 *     file with ZERO plaintext password on disk
 *   - Wrong password -> 401 Unauthorized
 *   - Role request (Engineer + Observer) -> PENDING -> Admin approves -> auto-promotion via poll
 *   - Observer attempting to edit Central LAN Fabric -> rejected HTTP 403 Forbidden
 *   - Engineer editing Central LAN Fabric -> 200 OK
 */
#include "cl_server_ctrl.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

struct MockUser {
    std::string password;
    std::string role;
    bool        approved = false;
};

class MockChronoHttp {
public:
    bool start(uint16_t &port_out) {
#if defined(_WIN32)
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
        srv_ = socket(AF_INET, SOCK_STREAM, 0);
        if (srv_ == INVALID_SOCKET) return false;
#else
        srv_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (srv_ < 0) return false;
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(srv_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) return false;
        if (listen(srv_, 16) != 0) return false;
        socklen_t alen = sizeof(addr);
        getsockname(srv_, reinterpret_cast<sockaddr *>(&addr), &alen);
        port_out = ntohs(addr.sin_port);

        users_["admin"] = { "admin", "OwnerAdmin", true };
        quit_.store(false);
        th_ = std::thread([this]() { serve(); });
        return true;
    }

    void stop() {
        quit_.store(true);
#if defined(_WIN32)
        if (srv_ != INVALID_SOCKET) { closesocket(srv_); srv_ = INVALID_SOCKET; }
#else
        if (srv_ >= 0) { ::shutdown(srv_, SHUT_RDWR); ::close(srv_); srv_ = -1; }
#endif
        if (th_.joinable()) th_.join();
    }

private:
    static std::string extract_str(const std::string &j, const std::string &k) {
        const std::string n = "\"" + k + "\":\"";
        const size_t p = j.find(n);
        if (p == std::string::npos) return {};
        const size_t e = j.find('"', p + n.size());
        return e == std::string::npos ? std::string() : j.substr(p + n.size(), e - (p + n.size()));
    }

    void serve() {
        while (!quit_.load()) {
            sockaddr_in cli{};
            socklen_t clen = sizeof(cli);
            auto c = accept(srv_, reinterpret_cast<sockaddr *>(&cli), &clen);
#if defined(_WIN32)
            if (c == INVALID_SOCKET) break;
#else
            if (c < 0) break;
#endif
            char buf[8192];
#if defined(_WIN32)
            const int n = recv(c, buf, sizeof(buf) - 1, 0);
#else
            const ssize_t n = ::recv(c, buf, sizeof(buf) - 1, 0);
#endif
            if (n > 0) {
                buf[n] = '\0';
                const std::string req(buf, static_cast<size_t>(n));
                const size_t sp1 = req.find(' ');
                const size_t sp2 = req.find(' ', sp1 + 1u);
                const std::string method = (sp1 != std::string::npos) ? req.substr(0u, sp1) : "";
                const std::string path   = (sp2 != std::string::npos) ? req.substr(sp1 + 1u, sp2 - sp1 - 1u) : "";
                const size_t bend = req.find("\r\n\r\n");
                const std::string body = (bend != std::string::npos) ? req.substr(bend + 4u) : "";
                std::string bearer;
                const size_t ap = req.find("Authorization: Bearer ");
                if (ap != std::string::npos) {
                    const size_t ae = req.find("\r\n", ap);
                    bearer = req.substr(ap + 22u, ae - (ap + 22u));
                }

                int code = 200;
                std::string rbody = "{\"ok\":true}";
                std::lock_guard<std::mutex> lk(m_);

                if (method == "POST" && path == "/api/v1/auth/login") {
                    const std::string u = extract_str(body, "username");
                    const std::string p = extract_str(body, "password");
                    auto it = users_.find(u);
                    if (it == users_.end() || it->second.password != p) {
                        code = 401; rbody = "{\"error\":\"INVALID_CREDENTIALS\"}";
                    } else {
                        const std::string tok = "chr1.tok." + u;
                        tokens_[tok] = u;
                        rbody = "{\"ok\":true,\"token\":\"" + tok + "\",\"username\":\"" + u +
                                "\",\"role\":\"" + it->second.role + "\",\"is_owner\":" +
                                (u == "admin" ? "true" : "false") +
                                ",\"status\":\"" + (it->second.approved ? "ACTIVE" : "PENDING") +
                                "\",\"suggest_credential_change\":true}";
                    }
                } else if (method == "POST" && path == "/api/v1/auth/request-role") {
                    const std::string u = extract_str(body, "username");
                    const std::string p = extract_str(body, "password");
                    const std::string r = extract_str(body, "requested_role");
                    users_[u] = { p, r, false };
                    const std::string tok = "chr1.pend." + u;
                    tokens_[tok] = u;
                    rbody = "{\"ok\":true,\"status\":\"PENDING\",\"username\":\"" + u + "\",\"token\":\"" + tok + "\"}";
                } else if (method == "GET" && path == "/api/v1/auth/status") {
                    auto tit = tokens_.find(bearer);
                    if (tit == tokens_.end()) {
                        code = 401; rbody = "{\"error\":\"AUTH_REQUIRED\"}";
                    } else {
                        const auto &u = users_[tit->second];
                        if (u.approved) {
                            const std::string ntok = "chr1.tok." + tit->second;
                            tokens_[ntok] = tit->second;
                            rbody = "{\"ok\":true,\"status\":\"ACTIVE\",\"role\":\"" + u.role + "\",\"token\":\"" + ntok + "\"}";
                        } else {
                            rbody = "{\"ok\":true,\"status\":\"PENDING\",\"role\":\"Pending\"}";
                        }
                    }
                } else if (method == "POST" && path == "/api/v1/users/approve") {
                    const std::string u = extract_str(body, "username");
                    if (users_.count(u)) users_[u].approved = true;
                    rbody = "{\"ok\":true}";
                } else if (method == "GET" && path == "/api/v1/security/tandem-key") {
                    rbody = "{\"ok\":true,\"hmac_required\":true,\"key_hex\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}";
                } else if (method == "POST" && path == "/api/v1/fabric/route") {
                    auto tit = tokens_.find(bearer);
                    if (tit == tokens_.end()) { code = 401; rbody = "{\"error\":\"AUTH_REQUIRED\"}"; }
                    else if (users_[tit->second].role == "Observer") { code = 403; rbody = "{\"error\":\"FORBIDDEN_OBSERVER_READONLY\"}"; }
                    else { rbody = "{\"ok\":true,\"route_id\":1}"; }
                }

                std::ostringstream resp;
                resp << "HTTP/1.1 " << code << (code == 200 ? " OK" : " ERR") << "\r\n"
                     << "Content-Type: application/json\r\n"
                     << "Content-Length: " << rbody.size() << "\r\nConnection: close\r\n\r\n" << rbody;
                const std::string rs = resp.str();
#if defined(_WIN32)
                send(c, rs.data(), static_cast<int>(rs.size()), 0);
                closesocket(c);
#else
                (void)::send(c, rs.data(), rs.size(), 0);
                ::close(c);
#endif
            } else {
#if defined(_WIN32)
                closesocket(c);
#else
                ::close(c);
#endif
            }
        }
    }

#if defined(_WIN32)
    SOCKET srv_ = INVALID_SOCKET;
#else
    int    srv_ = -1;
#endif
    std::atomic<bool> quit_{false};
    std::thread       th_;
    std::mutex        m_;
    std::map<std::string, MockUser>    users_;
    std::map<std::string, std::string> tokens_;
};

} /* namespace */

int main() {
    using namespace crosslink;
    int fails = 0;

    MockChronoHttp mock;
    uint16_t port = 0u;
    if (!mock.start(port)) { std::printf("FAIL mock HTTP start\n"); return 1; }
    const std::string url = "http://127.0.0.1:" + std::to_string(port);
    const std::string sess_file = "test_crosslink_session_tmp.json";
    std::remove(sess_file.c_str());

    ChronoServerController admin_c, eng_c, obs_c;
    admin_c.set_session_path(sess_file);
    std::string err;

    /* 1. Wrong password must fail (401) */
    if (admin_c.login(url, "admin", "wrong_pass", false, err)) {
        std::printf("FAIL wrong password succeeded\n"); ++fails;
    }

    /* 2. admin / admin login succeeds, auto-fetches tandem key, saves session WITHOUT plaintext password */
    if (!admin_c.login(url, "admin", "admin", true, err)) {
        std::printf("FAIL admin login: %s\n", err.c_str()); ++fails;
    }
    const auto as = admin_c.session();
    if (as.tandem_key_hex.size() != 64u || !admin_c.can_manage_users()) {
        std::printf("FAIL admin tandem_key or role\n"); ++fails;
    }
    {
        std::ifstream f(sess_file);
        std::ostringstream ss; ss << f.rdbuf();
        const std::string raw = ss.str();
        if (raw.find("chr1.tok.admin") == std::string::npos || raw.find("password") != std::string::npos) {
            std::printf("FAIL session file missing token or leaked password field: %s\n", raw.c_str()); ++fails;
        }
    }

    /* 3. Role request workflow: Engineer & Observer submit -> Admin approves -> auto-promotion */
    if (!eng_c.request_role(url, "foh_eng", "SecretEng123!", "Engineer", 0u, "FOH Desk", err)) {
        std::printf("FAIL engineer request_role: %s\n", err.c_str()); ++fails;
    }
    if (!obs_c.request_role(url, "guest_obs", "GuestPass123!", "Observer", 0u, "Monitor Only", err)) {
        std::printf("FAIL observer request_role: %s\n", err.c_str()); ++fails;
    }
    if (!admin_c.decide_role_request("foh_eng", true, err) || !admin_c.decide_role_request("guest_obs", true, err)) {
        std::printf("FAIL admin approve: %s\n", err.c_str()); ++fails;
    }
    bool eng_ok = false, obs_ok = false;
    if (!eng_c.poll_pending_approval(eng_ok, err) || !eng_ok || !eng_c.can_edit_fabric()) {
        std::printf("FAIL engineer auto-promotion: %s\n", err.c_str()); ++fails;
    }
    if (!obs_c.poll_pending_approval(obs_ok, err) || !obs_ok || !obs_c.is_observer()) {
        std::printf("FAIL observer auto-promotion: %s\n", err.c_str()); ++fails;
    }

    /* 4. RBAC Enforcement: Observer blocked 403 Forbidden, Engineer allowed 200 OK */
    FabricRouteView rv{};
    rv.src_node = "studio-node"; rv.dst_node = "workstation-node"; rv.label = "MixL";
    if (obs_c.set_fabric_route(rv, false, err) || err.find("403") == std::string::npos) {
        std::printf("FAIL observer was not blocked with 403 (err=%s)\n", err.c_str()); ++fails;
    }
    if (!eng_c.set_fabric_route(rv, false, err)) {
        std::printf("FAIL engineer fabric route rejected: %s\n", err.c_str()); ++fails;
    }

    std::remove(sess_file.c_str());
    mock.stop();
    std::printf("%s test_server_auth_and_roles failures=%d\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
