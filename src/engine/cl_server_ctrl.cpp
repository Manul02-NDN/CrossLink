#include "cl_server_ctrl.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crosslink {

namespace {

std::string json_escape(const std::string &s) {
    std::string o;
    o.reserve(s.size() + 8u);
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '"') o += "\\\"";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (static_cast<unsigned char>(c) >= 0x20u) o.push_back(c);
    }
    return o;
}

bool json_get_string(const std::string &j, const std::string &key, std::string &out) {
    const std::string needle = "\"" + key + "\"";
    size_t p = j.find(needle);
    if (p == std::string::npos) return false;
    p = j.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t' || j[p] == '\r' || j[p] == '\n')) ++p;
    if (p >= j.size() || j[p] != '"') return false;
    ++p;
    std::string res;
    while (p < j.size() && j[p] != '"') {
        if (j[p] == '\\' && p + 1u < j.size()) {
            ++p;
            if (j[p] == 'n') res.push_back('\n');
            else if (j[p] == 'r') res.push_back('\r');
            else res.push_back(j[p]);
        } else {
            res.push_back(j[p]);
        }
        ++p;
    }
    out = std::move(res);
    return true;
}

bool json_get_bool(const std::string &j, const std::string &key, bool &out) {
    const std::string needle = "\"" + key + "\"";
    size_t p = j.find(needle);
    if (p == std::string::npos) return false;
    p = j.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) ++p;
    if (j.compare(p, 4u, "true") == 0) { out = true; return true; }
    if (j.compare(p, 5u, "false") == 0) { out = false; return true; }
    return false;
}

bool json_get_double(const std::string &j, const std::string &key, double &out) {
    const std::string needle = "\"" + key + "\"";
    size_t p = j.find(needle);
    if (p == std::string::npos) return false;
    p = j.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) ++p;
    char *endp = nullptr;
    const double v = std::strtod(j.c_str() + p, &endp);
    if (endp == j.c_str() + p) return false;
    out = v;
    return true;
}

bool parse_http_url(const std::string &url, std::string &host, uint16_t &port) {
    std::string u = url;
    if (u.rfind("http://", 0) == 0) u = u.substr(7u);
    else if (u.rfind("https://", 0) == 0) u = u.substr(8u);
    const size_t slash = u.find('/');
    if (slash != std::string::npos) u = u.substr(0u, slash);
    const size_t colon = u.rfind(':');
    if (colon != std::string::npos) {
        host = u.substr(0u, colon);
        const long p = std::strtol(u.substr(colon + 1u).c_str(), nullptr, 10);
        port = (p > 0 && p <= 65535) ? static_cast<uint16_t>(p) : 8080u;
    } else {
        host = u;
        port = 8080u;
    }
    return !host.empty();
}

void ensure_parent_dir(const std::string &path) {
    const size_t sep = path.find_last_of("/\\");
    if (sep == std::string::npos) return;
    const std::string dir = path.substr(0u, sep);
#if defined(_WIN32)
    CreateDirectoryA(dir.c_str(), nullptr);
#else
    ::mkdir(dir.c_str(), 0700);
#endif
}

} /* namespace */

ChronoServerController::ChronoServerController() : session_path_(default_session_path()) {}

std::string ChronoServerController::default_session_path() {
#if defined(_WIN32)
    const char *ap = std::getenv("APPDATA");
    return std::string(ap ? ap : ".") + "\\CrossLink\\server_session.json";
#else
    const char *hm = std::getenv("HOME");
    return std::string(hm ? hm : ".") + "/.crosslink_server_session.json";
#endif
}

void ChronoServerController::set_session_path(const std::string &path) {
    std::lock_guard<std::mutex> lk(m_);
    session_path_ = path;
}

bool ChronoServerController::http_request(const std::string &base_url, const std::string &method,
                                          const std::string &path, const std::string &body,
                                          const std::string &bearer_token,
                                          int &status_code, std::string &resp_body, std::string &err) {
    status_code = 0;
    resp_body.clear();
    std::string host;
    uint16_t port = 8080u;
    if (!parse_http_url(base_url, host, port)) { err = "invalid server URL"; return false; }

#if defined(_WIN32)
    WSADATA wsa{};
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    const std::string port_str = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        err = "cannot resolve host: " + host;
        return false;
    }

#if defined(_WIN32)
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) { freeaddrinfo(res); err = "socket() failed"; return false; }
    DWORD tv = 4000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    if (connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0) {
        closesocket(s); freeaddrinfo(res); err = "connect failed to " + host + ":" + port_str; return false;
    }
#else
    int s = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s < 0) { freeaddrinfo(res); err = "socket() failed"; return false; }
    timeval tv{ 4, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (::connect(s, res->ai_addr, res->ai_addrlen) != 0) {
        ::close(s); freeaddrinfo(res); err = "connect failed to " + host + ":" + port_str; return false;
    }
#endif
    freeaddrinfo(res);

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "Connection: close\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << body.size() << "\r\n";
    if (!bearer_token.empty()) req << "Authorization: Bearer " << bearer_token << "\r\n";
    req << "\r\n" << body;

    const std::string raw_req = req.str();
    size_t sent = 0u;
    while (sent < raw_req.size()) {
#if defined(_WIN32)
        const int n = send(s, raw_req.data() + sent, static_cast<int>(raw_req.size() - sent), 0);
#else
        const ssize_t n = ::send(s, raw_req.data() + sent, raw_req.size() - sent, 0);
#endif
        if (n <= 0) {
#if defined(_WIN32)
            closesocket(s);
#else
            ::close(s);
#endif
            err = "HTTP send failed";
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw_resp;
    char buf[4096];
    for (;;) {
#if defined(_WIN32)
        const int n = recv(s, buf, sizeof(buf), 0);
#else
        const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
#endif
        if (n <= 0) break;
        raw_resp.append(buf, static_cast<size_t>(n));
        if (raw_resp.size() > 2u * 1024u * 1024u) break;
    }
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif

    const size_t hdr_end = raw_resp.find("\r\n\r\n");
    if (hdr_end == std::string::npos) { err = "malformed HTTP response"; return false; }
    const std::string status_line = raw_resp.substr(0u, raw_resp.find("\r\n"));
    const size_t sp1 = status_line.find(' ');
    if (sp1 != std::string::npos) {
        status_code = static_cast<int>(std::strtol(status_line.c_str() + sp1 + 1u, nullptr, 10));
    }
    resp_body = raw_resp.substr(hdr_end + 4u);
    return status_code > 0;
}

void ChronoServerController::save_session_locked() const {
    if (!st_.remember_session || st_.token.empty() || session_path_.empty()) return;
    ensure_parent_dir(session_path_);
    std::ofstream f(session_path_, std::ios::binary | std::ios::trunc);
    if (!f) return;
    /* SECURITY INVARIANT: NEVER store plaintext password on disk! Only signed chr1 token + metadata. */
    f << "{\"server_url\":\"" << json_escape(st_.server_url)
      << "\",\"username\":\"" << json_escape(st_.username)
      << "\",\"role\":\"" << json_escape(st_.role)
      << "\",\"is_owner\":" << (st_.is_owner ? "true" : "false")
      << ",\"aux_bus\":" << static_cast<unsigned>(st_.aux_bus)
      << ",\"token\":\"" << json_escape(st_.token) << "\"}\n";
}

void ChronoServerController::delete_session_file() const {
    if (!session_path_.empty()) std::remove(session_path_.c_str());
}

bool ChronoServerController::login(const std::string &server_url, const std::string &username,
                                   const std::string &password, bool remember_session, std::string &err) {
    const std::string body = "{\"username\":\"" + json_escape(username) +
                             "\",\"password\":\"" + json_escape(password) + "\"}";
    int sc = 0;
    std::string resp;
    if (!http_request(server_url, "POST", "/api/v1/auth/login", body, "", sc, resp, err)) return false;
    if (sc != 200) {
        std::string ecode;
        json_get_string(resp, "error", ecode);
        err = ecode.empty() ? ("HTTP " + std::to_string(sc)) : ecode;
        return false;
    }
    std::string tok, role, uname, status_s;
    bool is_owner = false, suggest_chg = false;
    double aux_b = 0.0;
    if (!json_get_string(resp, "token", tok) || tok.empty()) { err = "missing token"; return false; }
    json_get_string(resp, "role", role);
    json_get_string(resp, "username", uname);
    json_get_string(resp, "status", status_s);
    json_get_bool(resp, "is_owner", is_owner);
    json_get_bool(resp, "suggest_credential_change", suggest_chg);
    json_get_double(resp, "aux_bus", aux_b);

    {
        std::lock_guard<std::mutex> lk(m_);
        st_.server_url = server_url;
        st_.username = uname.empty() ? username : uname;
        st_.role = role;
        st_.token = tok;
        st_.is_owner = is_owner;
        st_.aux_bus = static_cast<uint8_t>(aux_b);
        st_.suggest_credential_change = suggest_chg;
        st_.remember_session = remember_session;
        st_.pending_approval = (status_s == "PENDING");
        st_.connected = !st_.pending_approval;
        st_.last_error.clear();
        if (remember_session) save_session_locked();
        else delete_session_file();
    }

    /* Auto-provision HMAC-SHA256-64 tandem key for authorized control roles */
    if (can_edit_fabric()) {
        std::string khex, kerr;
        (void)fetch_tandem_key(khex, kerr);
    }
    return true;
}

void ChronoServerController::logout() {
    std::lock_guard<std::mutex> lk(m_);
    st_.connected = false;
    st_.pending_approval = false;
    st_.token.clear();
    st_.role.clear();
    st_.tandem_key_hex.clear();
    delete_session_file();
}

bool ChronoServerController::restore_saved_session(std::string &err) {
    std::string raw;
    {
        std::lock_guard<std::mutex> lk(m_);
        std::ifstream f(session_path_, std::ios::binary);
        if (!f) { err = "no saved session"; return false; }
        std::ostringstream ss;
        ss << f.rdbuf();
        raw = ss.str();
    }
    std::string url, uname, role, tok;
    if (!json_get_string(raw, "server_url", url) || !json_get_string(raw, "token", tok) || tok.empty()) {
        err = "invalid saved session";
        return false;
    }
    json_get_string(raw, "username", uname);
    json_get_string(raw, "role", role);

    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/auth/status", "", tok, sc, resp, err)) return false;
    if (sc != 200) {
        delete_session_file();
        err = "session expired";
        return false;
    }
    std::string st_s, live_role;
    bool is_owner = false;
    double aux_b = 0.0;
    json_get_string(resp, "status", st_s);
    json_get_string(resp, "role", live_role);
    json_get_bool(resp, "is_owner", is_owner);
    json_get_double(resp, "aux_bus", aux_b);

    {
        std::lock_guard<std::mutex> lk(m_);
        st_.server_url = url;
        st_.username = uname;
        st_.role = live_role.empty() ? role : live_role;
        st_.token = tok;
        st_.is_owner = is_owner;
        st_.aux_bus = static_cast<uint8_t>(aux_b);
        st_.remember_session = true;
        st_.pending_approval = (st_s == "PENDING");
        st_.connected = (st_s == "ACTIVE");
    }
    if (can_edit_fabric()) {
        std::string khex, kerr;
        (void)fetch_tandem_key(khex, kerr);
    }
    return true;
}

bool ChronoServerController::request_role(const std::string &server_url, const std::string &username,
                                          const std::string &password, const std::string &role,
                                          uint8_t aux_bus, const std::string &note, std::string &err) {
    std::ostringstream b;
    b << "{\"username\":\"" << json_escape(username)
      << "\",\"password\":\"" << json_escape(password)
      << "\",\"requested_role\":\"" << json_escape(role)
      << "\",\"aux_bus\":" << static_cast<unsigned>(aux_bus)
      << ",\"note\":\"" << json_escape(note) << "\"}";
    int sc = 0;
    std::string resp;
    if (!http_request(server_url, "POST", "/api/v1/auth/request-role", b.str(), "", sc, resp, err)) return false;
    if (sc != 200) {
        std::string ecode;
        json_get_string(resp, "error", ecode);
        err = ecode.empty() ? ("HTTP " + std::to_string(sc)) : ecode;
        return false;
    }
    std::string ptok;
    json_get_string(resp, "token", ptok);
    std::lock_guard<std::mutex> lk(m_);
    st_.server_url = server_url;
    st_.username = username;
    st_.role = "Pending";
    st_.token = ptok;
    st_.aux_bus = aux_bus;
    st_.pending_approval = true;
    st_.connected = false;
    return true;
}

bool ChronoServerController::poll_pending_approval(bool &approved_now, std::string &err) {
    approved_now = false;
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url;
        tok = st_.token;
    }
    if (tok.empty()) { err = "no pending token"; return false; }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/auth/status", "", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::string st_s, new_tok, role;
    double aux_b = 0.0;
    json_get_string(resp, "status", st_s);
    if (st_s == "ACTIVE") {
        json_get_string(resp, "token", new_tok);
        json_get_string(resp, "role", role);
        json_get_double(resp, "aux_bus", aux_b);
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!new_tok.empty()) st_.token = new_tok;
            if (!role.empty()) st_.role = role;
            st_.aux_bus = static_cast<uint8_t>(aux_b);
            st_.pending_approval = false;
            st_.connected = true;
            if (st_.remember_session) save_session_locked();
        }
        if (can_edit_fabric()) {
            std::string khex, kerr;
            (void)fetch_tandem_key(khex, kerr);
        }
        approved_now = true;
    }
    return true;
}

bool ChronoServerController::change_credentials(const std::string &old_pw, const std::string &new_user,
                                                const std::string &new_pw, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    const std::string body = "{\"old_password\":\"" + json_escape(old_pw) +
                             "\",\"new_username\":\"" + json_escape(new_user) +
                             "\",\"new_password\":\"" + json_escape(new_pw) + "\"}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/auth/change-credentials", body, tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::string ntok;
    json_get_string(resp, "token", ntok);
    std::lock_guard<std::mutex> lk(m_);
    if (!ntok.empty()) st_.token = ntok;
    if (!new_user.empty()) st_.username = new_user;
    st_.suggest_credential_change = false;
    if (st_.remember_session) save_session_locked();
    return true;
}

bool ChronoServerController::dismiss_default_creds_prompt(std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/auth/dismiss-prompt", "{}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::lock_guard<std::mutex> lk(m_);
    st_.suggest_credential_change = false;
    return true;
}

bool ChronoServerController::fetch_pending_requests(std::vector<PendingRoleRequest> &out, std::string &err) {
    out.clear();
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/users", "", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }

    size_t pos = 0u;
    while ((pos = resp.find("\"status\":\"PENDING\"", pos)) != std::string::npos) {
        const size_t obj_s = resp.rfind('{', pos);
        const size_t obj_e = resp.find('}', pos);
        if (obj_s != std::string::npos && obj_e != std::string::npos) {
            const std::string sub = resp.substr(obj_s, obj_e - obj_s + 1u);
            PendingRoleRequest pr{};
            json_get_string(sub, "username", pr.username);
            json_get_string(sub, "requested_role", pr.requested_role);
            json_get_string(sub, "note", pr.note);
            double ab = 0.0;
            json_get_double(sub, "aux_bus", ab);
            pr.aux_bus = static_cast<uint8_t>(ab);
            if (!pr.username.empty()) out.push_back(std::move(pr));
        }
        pos += 18u;
    }
    std::lock_guard<std::mutex> lk(m_);
    st_.pending_requests_count = static_cast<uint32_t>(out.size());
    return true;
}

bool ChronoServerController::decide_role_request(const std::string &username, bool approve, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    const std::string path = approve ? "/api/v1/users/approve" : "/api/v1/users/reject";
    const std::string body = "{\"username\":\"" + json_escape(username) + "\"}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", path, body, tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::fetch_tandem_key(std::string &key_hex_out, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/security/tandem-key", "", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    if (!json_get_string(resp, "key_hex", key_hex_out)) { err = "missing key_hex"; return false; }
    std::lock_guard<std::mutex> lk(m_);
    st_.tandem_key_hex = key_hex_out;
    return true;
}

bool ChronoServerController::register_local_node(const std::string &node_id, const std::string &local_ip,
                                                 bool allow_central, const std::vector<LocalDeviceDesc> &devices,
                                                 std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    std::ostringstream b;
    b << "{\"node_id\":\"" << json_escape(node_id)
      << "\",\"ip\":\"" << json_escape(local_ip)
      << "\",\"allow_central\":" << (allow_central ? "true" : "false")
      << ",\"devices\":[";
    for (size_t i = 0u; i < devices.size(); ++i) {
        if (i > 0u) b << ",";
        const auto &d = devices[i];
        b << "{\"dev_id\":" << static_cast<unsigned>(d.dev_id)
          << ",\"kind\":" << static_cast<unsigned>(d.kind)
          << ",\"in_ch\":" << d.in_channels
          << ",\"out_ch\":" << d.out_channels
          << ",\"is_attached\":" << (d.is_attached ? "true" : "false")
          << ",\"is_primary_out\":" << (d.is_primary_out ? "true" : "false")
          << ",\"peak_dbfs\":" << d.peak_dbfs
          << ",\"name\":\"" << json_escape(d.name)
          << "\",\"backend\":\"" << json_escape(d.backend) << "\"}";
    }
    b << "]}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/node/register", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::fetch_fabric_topology(std::vector<FabricNodeView> &nodes_out,
                                                   std::vector<FabricRouteView> &routes_out,
                                                   std::string &err) {
    nodes_out.clear();
    routes_out.clear();
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/fabric/topology", "", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }

    /* Parse nodes array */
    size_t pos = 0u;
    while ((pos = resp.find("\"node_id\":\"", pos)) != std::string::npos) {
        const size_t obj_s = resp.rfind('{', pos);
        const size_t next_node = resp.find("\"node_id\":\"", pos + 11u);
        const size_t routes_p = resp.find("\"routes\":[");
        size_t lim = std::min(next_node, routes_p);
        if (lim == std::string::npos) lim = resp.size();
        if (obj_s != std::string::npos && obj_s < lim) {
            const std::string sub = resp.substr(obj_s, lim - obj_s);
            FabricNodeView nv{};
            json_get_string(sub, "node_id", nv.node_id);
            json_get_string(sub, "ip", nv.ip);
            json_get_bool(sub, "is_stagebox", nv.is_stagebox);
            json_get_bool(sub, "allow_central", nv.allow_central);
            size_t dp = 0u;
            while ((dp = sub.find("\"dev_id\":", dp)) != std::string::npos) {
                const size_t ds = sub.rfind('{', dp);
                const size_t de = sub.find('}', dp);
                if (ds != std::string::npos && de != std::string::npos) {
                    const std::string dsub = sub.substr(ds, de - ds + 1u);
                    LocalDeviceDesc dd{};
                    double v = 0.0;
                    if (json_get_double(dsub, "dev_id", v)) dd.dev_id = static_cast<uint8_t>(v);
                    if (json_get_double(dsub, "kind", v)) dd.kind = static_cast<uint8_t>(v);
                    if (json_get_double(dsub, "in_ch", v)) dd.in_channels = static_cast<uint16_t>(v);
                    if (json_get_double(dsub, "out_ch", v)) dd.out_channels = static_cast<uint16_t>(v);
                    json_get_bool(dsub, "is_attached", dd.is_attached);
                    json_get_bool(dsub, "is_primary_out", dd.is_primary_out);
                    json_get_string(dsub, "name", dd.name);
                    json_get_string(dsub, "backend", dd.backend);
                    nv.devices.push_back(std::move(dd));
                }
                dp += 9u;
            }
            if (!nv.node_id.empty()) nodes_out.push_back(std::move(nv));
        }
        pos += 11u;
    }

    /* Parse routes array */
    const size_t rp = resp.find("\"routes\":[");
    if (rp != std::string::npos) {
        size_t rpos = rp;
        while ((rpos = resp.find("\"route_id\":", rpos)) != std::string::npos) {
            const size_t rs = resp.rfind('{', rpos);
            const size_t re = resp.find('}', rpos);
            if (rs != std::string::npos && re != std::string::npos) {
                const std::string rsub = resp.substr(rs, re - rs + 1u);
                FabricRouteView rv{};
                double v = 0.0;
                if (json_get_double(rsub, "route_id", v)) rv.route_id = static_cast<uint32_t>(v);
                json_get_string(rsub, "src_node", rv.src_node);
                if (json_get_double(rsub, "src_dev_id", v)) rv.src_dev_id = static_cast<uint8_t>(v);
                if (json_get_double(rsub, "src_ch", v)) rv.src_ch = static_cast<uint16_t>(v);
                json_get_string(rsub, "dst_node", rv.dst_node);
                if (json_get_double(rsub, "dst_dev_id", v)) rv.dst_dev_id = static_cast<uint8_t>(v);
                if (json_get_double(rsub, "dst_ch", v)) rv.dst_ch = static_cast<uint16_t>(v);
                if (json_get_double(rsub, "gain_db_x10", v)) rv.gain_db_x10 = static_cast<int16_t>(v);
                if (json_get_double(rsub, "trunk_tx_ch", v)) rv.trunk_tx_ch = static_cast<int16_t>(v);
                if (json_get_double(rsub, "trunk_rx_ch", v)) rv.trunk_rx_ch = static_cast<int16_t>(v);
                json_get_string(rsub, "label", rv.label);
                routes_out.push_back(std::move(rv));
            }
            rpos += 11u;
        }
    }
    return true;
}

bool ChronoServerController::set_fabric_route(const FabricRouteView &r, bool remove_route, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    std::ostringstream b;
    b << "{\"action\":\"" << (remove_route ? "remove" : "add")
      << "\",\"route_id\":" << r.route_id
      << ",\"src_node\":\"" << json_escape(r.src_node)
      << "\",\"src_dev_id\":" << static_cast<unsigned>(r.src_dev_id)
      << ",\"src_ch\":" << r.src_ch
      << ",\"dst_node\":\"" << json_escape(r.dst_node)
      << "\",\"dst_dev_id\":" << static_cast<unsigned>(r.dst_dev_id)
      << ",\"dst_ch\":" << r.dst_ch
      << ",\"gain_db_x10\":" << r.gain_db_x10
      << ",\"flags\":" << static_cast<unsigned>(r.flags)
      << ",\"label\":\"" << json_escape(r.label) << "\"}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/route", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) {
        std::string ecode;
        json_get_string(resp, "error", ecode);
        err = ecode.empty() ? ("HTTP " + std::to_string(sc)) : ("HTTP " + std::to_string(sc) + " " + ecode);
        return false;
    }
    return true;
}

bool ChronoServerController::set_remote_device_config(const std::string &node_id, uint8_t dev_id,
                                                      bool is_primary_out, bool is_attached, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    std::ostringstream b;
    b << "{\"node_id\":\"" << json_escape(node_id)
      << "\",\"dev_id\":" << static_cast<unsigned>(dev_id)
      << ",\"is_primary_out\":" << (is_primary_out ? "true" : "false")
      << ",\"is_attached\":" << (is_attached ? "true" : "false") << "}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/device/config", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::save_fabric_scene(const std::string &name, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/scene/save", "{\"name\":\"" + json_escape(name) + "\"}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::load_fabric_scene(const std::string &name, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/scene/load", "{\"name\":\"" + json_escape(name) + "\"}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::set_fabric_midi_route(const std::string &src_node, uint8_t src_port,
                                                   const std::string &dst_node, uint8_t dst_port,
                                                   uint8_t ch_filter, int32_t offset_samples,
                                                   const std::string &label, bool remove_route, uint32_t route_id, std::string &err) {
    std::string url, tok;
    { std::lock_guard<std::mutex> lk(m_); url = st_.server_url; tok = st_.token; }
    std::ostringstream b;
    b << "{\"action\":\"" << (remove_route ? "remove" : "add")
      << "\",\"route_id\":" << route_id
      << ",\"src_node\":\"" << json_escape(src_node)
      << "\",\"src_port_id\":" << static_cast<unsigned>(src_port)
      << ",\"dst_node\":\"" << json_escape(dst_node)
      << "\",\"dst_port_id\":" << static_cast<unsigned>(dst_port)
      << ",\"ch_filter\":" << static_cast<unsigned>(ch_filter)
      << ",\"offset_samples\":" << offset_samples
      << ",\"label\":\"" << json_escape(label) << "\"}";
    int sc = 0; std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/midi/route", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::trigger_midi_panic(std::string &err) {
    std::string url, tok;
    { std::lock_guard<std::mutex> lk(m_); url = st_.server_url; tok = st_.token; }
    int sc = 0; std::string resp;
    if (!http_request(url, "POST", "/api/v1/fabric/midi/panic", "{}", tok, sc, resp, err)) return false;
    return sc == 200;
}

bool ChronoServerController::set_multitrack_mode(const std::string &mode, std::string &err) {
    std::string url, tok;
    { std::lock_guard<std::mutex> lk(m_); url = st_.server_url; tok = st_.token; }
    int sc = 0; std::string resp;
    if (!http_request(url, "POST", "/api/v1/multitrack/mode", "{\"mode\":\"" + json_escape(mode) + "\"}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::send_ctrp_cmd(const std::string &cmd, uint16_t marker_idx, uint32_t bpm_x100, uint64_t seek_sample, std::string &err) {
    std::string url, tok;
    { std::lock_guard<std::mutex> lk(m_); url = st_.server_url; tok = st_.token; }
    std::ostringstream b;
    b << "{\"cmd\":\"" << json_escape(cmd) << "\",\"marker_idx\":" << marker_idx
      << ",\"bpm_x100\":" << bpm_x100 << ",\"seek_sample\":" << seek_sample << "}";
    int sc = 0; std::string resp;
    if (!http_request(url, "POST", "/api/v1/transport/ctrp", b.str(), tok, sc, resp, err)) return false;
    return sc == 200;
}

bool ChronoServerController::trigger_usb_import(const std::string &source_dir, std::string &err) {
    std::string url, tok;
    { std::lock_guard<std::mutex> lk(m_); url = st_.server_url; tok = st_.token; }
    int sc = 0; std::string resp;
    if (!http_request(url, "POST", "/api/v1/system/usb-import", "{\"source_dir\":\"" + json_escape(source_dir) + "\"}", tok, sc, resp, err)) return false;
    return sc == 200;
}

bool ChronoServerController::poll_telemetry(std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "GET", "/api/v1/telemetry", "", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::lock_guard<std::mutex> lk(m_);
    json_get_string(resp, "version", st_.server_version);
    json_get_bool(resp, "on_air_locked", st_.on_air_locked);
    json_get_bool(resp, "rec_active", st_.rec_active);
    json_get_double(resp, "lufs_m", st_.lufs_m);
    json_get_double(resp, "dbtp", st_.dbtp);
    json_get_double(resp, "rt_jitter_max_us", st_.rt_jitter_max_us);
    return true;
}

bool ChronoServerController::set_on_air(bool lock, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/audio/on_air", lock ? "{\"locked\":true}" : "{\"locked\":false}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::lock_guard<std::mutex> lk(m_);
    st_.on_air_locked = lock;
    return true;
}

bool ChronoServerController::set_recorder(bool start, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/audio/recorder", start ? "{\"action\":\"start\"}" : "{\"action\":\"stop\"}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::lock_guard<std::mutex> lk(m_);
    st_.rec_active = start;
    return true;
}

bool ChronoServerController::set_preamp(uint16_t ch, double gain_db, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    std::ostringstream b;
    b << "{\"ch\":" << ch << ",\"preamp_db_x10\":" << static_cast<int>(gain_db * 10.0) << "}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/audio/preamp", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

bool ChronoServerController::set_multitrack_transport(const std::string &action, const std::string &session_id, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    std::ostringstream b;
    b << "{\"action\":\"" << json_escape(action) << "\"";
    if (!session_id.empty()) b << ",\"session_id\":\"" << json_escape(session_id) << "\"";
    b << "}";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/multitrack/transport", b.str(), tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    std::lock_guard<std::mutex> lk(m_);
    st_.mt_state = action;
    return true;
}

bool ChronoServerController::check_github_update(std::string &status_out, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", "/api/v1/system/update/check-github", "{}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    json_get_string(resp, "status", status_out);
    std::lock_guard<std::mutex> lk(m_);
    st_.github_status = status_out;
    return true;
}

bool ChronoServerController::request_server_power(const std::string &action, std::string &err) {
    std::string url, tok;
    {
        std::lock_guard<std::mutex> lk(m_);
        url = st_.server_url; tok = st_.token;
    }
    const std::string path = (action == "shutdown") ? "/api/v1/system/shutdown" : "/api/v1/system/reboot";
    int sc = 0;
    std::string resp;
    if (!http_request(url, "POST", path, "{}", tok, sc, resp, err)) return false;
    if (sc != 200) { err = "HTTP " + std::to_string(sc); return false; }
    return true;
}

ServerSessionState ChronoServerController::session() const {
    std::lock_guard<std::mutex> lk(m_);
    return st_;
}

bool ChronoServerController::can_edit_fabric() const {
    std::lock_guard<std::mutex> lk(m_);
    return st_.connected && (st_.role == "OwnerAdmin" || st_.role == "Admin" || st_.role == "Engineer");
}

bool ChronoServerController::can_manage_users() const {
    std::lock_guard<std::mutex> lk(m_);
    return st_.connected && (st_.role == "OwnerAdmin" || st_.role == "Admin");
}

bool ChronoServerController::is_observer() const {
    std::lock_guard<std::mutex> lk(m_);
    return st_.connected && st_.role == "Observer";
}

} /* namespace crosslink */
