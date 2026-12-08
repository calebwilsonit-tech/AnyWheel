// AnyWheel phone remote: a tiny HTTP server on the local network + UDP discovery.
// Off by default. Every API call needs the 6-digit pairing code shown in the app.
// Same protocol as the Windows app, so the Android app and the browser page work unchanged.

struct RemoteCmd { std::string what, key; int val = 0, src = 0; char type = 0; bool ok = false; std::string err; };

// implemented in ui.inc (they need the UI state)
static std::string BuildStateJson();
static void RemoteDispatchOnUi(RemoteCmd& c);   // runs RemoteDispatch on the UI thread and waits

static std::atomic<bool> g_remoteListening{ false };
static std::string g_remoteErr;
static std::mutex g_remoteMx; static std::string g_remoteClient; static uint32_t g_remoteLastSeen = 0;
static std::atomic<int> g_remoteBad{ 0 }; static uint32_t g_remoteLockUntil = 0;

extern const unsigned char aw_index_html[]; extern const unsigned int aw_index_html_len;

static std::string JStr(const std::string& s) {
    std::string o = "\""; for (char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += c; } else if ((unsigned char)c < 0x20) o += ' '; else o += c; } return o + "\"";
}

static void EnsurePin(bool regenerate = false) {
    if (!regenerate && g_cfg.pin.size() == 6) return;
    uint32_t r = 0; if (getrandom(&r, sizeof(r), 0) != sizeof(r)) r = (uint32_t)time(nullptr) ^ (uint32_t)getpid();
    char b[8]; snprintf(b, sizeof(b), "%06u", r % 1000000u); g_cfg.pin = b; SaveConfig();
}

// IPv4 addresses of connected network interfaces (for display)
static std::vector<std::string> LocalIPs() {
    std::vector<std::string> out; ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return out;
    for (ifaddrs* a = ifa; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        std::string n = a->ifa_name;
        if (!n.rfind("docker", 0) || !n.rfind("br-", 0) || !n.rfind("veth", 0) || !n.rfind("virbr", 0) || !n.rfind("tun", 0) || !n.rfind("wg", 0)) continue;
        char ip[INET_ADDRSTRLEN]; inet_ntop(AF_INET, &((sockaddr_in*)a->ifa_addr)->sin_addr, ip, sizeof(ip));
        out.push_back(ip);
    }
    freeifaddrs(ifa);
    return out;
}

static std::string UrlDecode(const std::string& s) {
    std::string o; for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) { o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else o += s[i];
    }
    return o;
}
static std::string QueryParam(const std::string& q, const char* name) {
    std::string key = std::string(name) + "="; size_t p = 0;
    while (p < q.size()) {
        size_t e = q.find('&', p); if (e == std::string::npos) e = q.size();
        if (q.compare(p, key.size(), key) == 0) return UrlDecode(q.substr(p + key.size(), e - p - key.size()));
        p = e + 1;
    }
    return {};
}

static void SendAll(int s, const char* d, size_t n) { while (n) { ssize_t k = send(s, d, n, MSG_NOSIGNAL); if (k <= 0) return; d += k; n -= (size_t)k; } }
static void SendHttp(int s, int code, const char* type, const std::string& body) {
    const char* msg = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 429 ? "Too Many Requests" : "Bad Request";
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nAccess-Control-Allow-Origin: *\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n", code, msg, type, body.size());
    SendAll(s, hdr, (size_t)n); SendAll(s, body.data(), body.size());
}

static std::string PcName() { char h[256] = {}; gethostname(h, sizeof(h) - 1); return h; }
static std::string PingJson() {
    return std::string("{\"app\":\"AnyWheel\",\"version\":\"") + AW_VERSION + "\",\"pc\":" + JStr(PcName()) + ",\"port\":" + std::to_string(g_cfg.remotePort) + "}";
}

static void HandleClient(int s, const std::string& peer) {
    timeval tv = { 2, 0 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req; char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) { ssize_t k = recv(s, buf, sizeof(buf), 0); if (k <= 0) break; req.append(buf, (size_t)k); }
    size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) { SendHttp(s, 400, "text/plain", "bad request"); return; }
    std::string method = req.substr(0, sp1), target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string path = target.substr(0, target.find('?')), query = target.find('?') != std::string::npos ? target.substr(target.find('?') + 1) : "";
    if (method == "OPTIONS") { SendHttp(s, 200, "text/plain", ""); return; }
    if (path == "/" || path == "/index.html") { SendHttp(s, 200, "text/html; charset=utf-8", std::string((const char*)aw_index_html, aw_index_html_len)); return; }
    if (path == "/api/ping") { SendHttp(s, 200, "application/json", PingJson()); return; }
    if (path.rfind("/api/", 0) != 0) { SendHttp(s, 404, "text/plain", "not found"); return; }

    // ---- authenticated API
    uint32_t now = Tick();
    if (g_remoteLockUntil && (int32_t)(g_remoteLockUntil - now) > 0) { SendHttp(s, 429, "application/json", "{\"error\":\"locked\"}"); return; }
    if (g_cfg.pin.empty() || QueryParam(query, "pin") != g_cfg.pin) {
        if (++g_remoteBad >= 10) { g_remoteLockUntil = now + 60000; g_remoteBad = 0; Log("remote: too many wrong codes, locked for 60 s"); }
        SleepMs(300); SendHttp(s, 403, "application/json", "{\"error\":\"pin\"}"); return;
    }
    g_remoteBad = 0;
    { std::lock_guard<std::mutex> l(g_remoteMx); g_remoteClient = peer; g_remoteLastSeen = now; }
    if (path == "/api/state") { SendHttp(s, 200, "application/json", BuildStateJson()); return; }
    if (path == "/api/do" || path == "/api/set") {
        RemoteCmd c; c.what = path == "/api/do" ? QueryParam(query, "a") : "set";
        c.key = QueryParam(query, "k"); c.val = atoi(QueryParam(query, "v").c_str());
        c.src = atoi(QueryParam(query, "s").c_str()); std::string t = QueryParam(query, "t"); c.type = t.empty() ? 0 : t[0];
        RemoteDispatchOnUi(c);
        SendHttp(s, c.ok ? 200 : 400, "application/json", c.ok ? BuildStateJson() : "{\"error\":" + JStr(c.err) + "}");
        return;
    }
    SendHttp(s, 404, "application/json", "{\"error\":\"unknown\"}");
}

static void RemoteThread() {
    int ls = -1, boundPort = 0;
    while (!g_quit) {
        if (!g_cfg.remoteOn) {
            if (ls >= 0) { close(ls); ls = -1; g_remoteListening = false; }
            SleepMs(200); continue;
        }
        if (ls < 0 || boundPort != g_cfg.remotePort) {
            if (ls >= 0) close(ls);
            ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
            int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_cfg.remotePort); a.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 8) != 0) {
                g_remoteErr = "port " + std::to_string(g_cfg.remotePort) + " is in use"; close(ls); ls = -1; g_remoteListening = false;
                SleepMs(2000); continue;
            }
            boundPort = g_cfg.remotePort; g_remoteErr.clear(); g_remoteListening = true; Log("remote listening on port %d", boundPort);
        }
        pollfd p = { ls, POLLIN, 0 };
        if (poll(&p, 1, 200) > 0) {
            sockaddr_in peer = {}; socklen_t pl = sizeof(peer);
            int c = accept4(ls, (sockaddr*)&peer, &pl, SOCK_CLOEXEC);
            if (c >= 0) {
                char ip[INET_ADDRSTRLEN] = {}; inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
                HandleClient(c, ip); shutdown(c, SHUT_RDWR); close(c);
            }
        }
    }
    if (ls >= 0) close(ls);
}

// Discovery: the phone broadcasts "ANYWHEEL_DISCOVER" to remotePort+1; we answer with ping JSON.
static void DiscoveryThread() {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)(g_cfg.remotePort + 1)); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, (sockaddr*)&a, sizeof(a)) != 0) { Log("discovery bind failed"); if (s >= 0) close(s); return; }
    timeval tv = { 0, 300000 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[256];
    while (!g_quit) {
        sockaddr_in from = {}; socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(s, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0 || !g_cfg.remoteOn) continue;
        buf[n] = 0;
        if (strncmp(buf, "ANYWHEEL_DISCOVER", 17) == 0) { std::string r = PingJson(); sendto(s, r.c_str(), r.size(), 0, (sockaddr*)&from, fl); }
    }
    close(s);
}

// Linux has no per-app firewall rule to add from here; report whether a firewall is active so the UI can say
// which ports to open.
static std::string FirewallHint() {
    auto active = [](const char* unit) { std::string cmd = std::string("systemctl is-active --quiet ") + unit + " 2>/dev/null"; return system(cmd.c_str()) == 0; };
    std::string p = std::to_string(g_cfg.remotePort), d = std::to_string(g_cfg.remotePort + 1);
    if (active("firewalld")) return "firewalld is on: allow TCP " + p + " and UDP " + d + " for your home network zone.";
    if (active("ufw")) return "ufw is on: run  sudo ufw allow " + p + "/tcp  and  sudo ufw allow " + d + "/udp";
    return "";
}

static void SetRemote(bool on) {
    if (on) EnsurePin();
    g_cfg.remoteOn = on ? 1 : 0; SaveConfig();
    Log("phone remote %s", on ? "on" : "off");
}
