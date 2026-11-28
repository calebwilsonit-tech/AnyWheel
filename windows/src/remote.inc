// AnyWheel phone remote: a tiny HTTP server on the local network + UDP discovery.
// Off by default. Every API call needs the 6-digit pairing code shown in the app.
#include <iphlpapi.h>
#include <bcrypt.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "bcrypt.lib")

#define WM_APP_REMOTE (WM_APP + 10)
struct RemoteCmd { std::string what, key; int val = 0, src = 0; char type = 0; bool ok = false; std::string err; };

// implemented in ui.inc (they need the UI state)
static std::string BuildStateJson();
static void RemoteDispatch(RemoteCmd& c);

static std::atomic<bool> g_remoteListening{ false };
static std::wstring g_remoteErr;
static std::mutex g_remoteMx; static std::string g_remoteClient; static DWORD g_remoteLastSeen = 0;
static std::atomic<int> g_remoteBad{ 0 }; static DWORD g_remoteLockUntil = 0;

static std::string U8(const std::wstring& w) {
    if (w.empty()) return {}; int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}
static std::string JStr(const std::string& s) {
    std::string o = "\""; for (char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += c; } else if ((unsigned char)c < 0x20) o += ' '; else o += c; } return o + "\"";
}

static void EnsurePin(bool regenerate = false) {
    if (!regenerate && g_cfg.pin.size() == 6) return;
    uint32_t r = 0; BCryptGenRandom(nullptr, (PUCHAR)&r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    wchar_t b[8]; swprintf_s(b, L"%06u", r % 1000000u); g_cfg.pin = b; SaveConfig();
}

// Windows Firewall: allow this exe only from the local subnet while the remote is on
static void FirewallRule(bool allow) {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring netsh = L"C:\\Windows\\System32\\netsh.exe";
    RunHidden(netsh, L"advfirewall firewall delete rule name=\"AnyWheel Remote\"");
    if (allow) {
        DWORD rc = RunHidden(netsh, std::wstring(L"advfirewall firewall add rule name=\"AnyWheel Remote\" dir=in action=allow program=\"") + exe +
            L"\" enable=yes profile=any remoteip=localsubnet");
        Log(L"firewall rule added -> %u", rc);
    } else Log(L"firewall rule removed");
}

// IPv4 addresses of connected adapters (for display)
static std::vector<std::wstring> LocalIPs() {
    std::vector<std::wstring> out; ULONG len = 16384; std::vector<BYTE> buf(len);
    auto* a = (IP_ADAPTER_ADDRESSES*)buf.data();
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS, nullptr, a, &len) != NO_ERROR) return out;
    for (; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || !a->FirstGatewayAddress) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto* sin = (sockaddr_in*)u->Address.lpSockaddr; wchar_t ip[32];
            InetNtopW(AF_INET, &sin->sin_addr, ip, 32); out.push_back(ip);
        }
    }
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

static void SendHttp(SOCKET s, int code, const char* type, const std::string& body) {
    const char* msg = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 429 ? "Too Many Requests" : "Bad Request";
    char hdr[512];
    int n = sprintf_s(hdr, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nAccess-Control-Allow-Origin: *\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n", code, msg, type, body.size());
    send(s, hdr, n, 0); size_t off = 0;
    while (off < body.size()) { int k = send(s, body.data() + off, (int)std::min<size_t>(body.size() - off, 65536), 0); if (k <= 0) break; off += k; }
}

static std::string EmbeddedWebUi() {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA); if (!r) return "<h1>AnyWheel</h1>";
    HGLOBAL g = LoadResource(nullptr, r); return std::string((const char*)LockResource(g), SizeofResource(nullptr, r));
}

static std::string PingJson() {
    wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = {}; DWORD n = MAX_COMPUTERNAME_LENGTH + 1; GetComputerNameW(pc, &n);
    return std::string("{\"app\":\"AnyWheel\",\"version\":\"") + AW_VERSION + "\",\"pc\":" + JStr(U8(pc)) + ",\"port\":" + std::to_string(g_cfg.remotePort) + "}";
}

static void HandleClient(SOCKET s, const std::string& peer) {
    DWORD tv = 2000; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    std::string req; char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) { int k = recv(s, buf, sizeof(buf), 0); if (k <= 0) break; req.append(buf, k); }
    size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) { SendHttp(s, 400, "text/plain", "bad request"); return; }
    std::string method = req.substr(0, sp1), target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string path = target.substr(0, target.find('?')), query = target.find('?') != std::string::npos ? target.substr(target.find('?') + 1) : "";
    if (method == "OPTIONS") { SendHttp(s, 200, "text/plain", ""); return; }
    if (path == "/" || path == "/index.html") { SendHttp(s, 200, "text/html; charset=utf-8", EmbeddedWebUi()); return; }
    if (path == "/api/ping") { SendHttp(s, 200, "application/json", PingJson()); return; }
    if (path.rfind("/api/", 0) != 0) { SendHttp(s, 404, "text/plain", "not found"); return; }

    // ---- authenticated API
    DWORD now = GetTickCount();
    if (g_remoteLockUntil && (LONG)(g_remoteLockUntil - now) > 0) { SendHttp(s, 429, "application/json", "{\"error\":\"locked\"}"); return; }
    if (U8(g_cfg.pin).empty() || QueryParam(query, "pin") != U8(g_cfg.pin)) {
        if (++g_remoteBad >= 10) { g_remoteLockUntil = now + 60000; g_remoteBad = 0; Log(L"remote: too many wrong codes, locked for 60 s"); }
        Sleep(300); SendHttp(s, 403, "application/json", "{\"error\":\"pin\"}"); return;
    }
    g_remoteBad = 0;
    { std::lock_guard<std::mutex> l(g_remoteMx); g_remoteClient = peer; g_remoteLastSeen = now; }
    if (path == "/api/state") { SendHttp(s, 200, "application/json", BuildStateJson()); return; }
    if (path == "/api/do" || path == "/api/set") {
        RemoteCmd c; c.what = path == "/api/do" ? QueryParam(query, "a") : "set";
        c.key = QueryParam(query, "k"); c.val = atoi(QueryParam(query, "v").c_str());
        c.src = atoi(QueryParam(query, "s").c_str()); std::string t = QueryParam(query, "t"); c.type = t.empty() ? 0 : t[0];
        DWORD_PTR res = 0;
        SendMessageTimeoutW(g_hwnd, WM_APP_REMOTE, 0, (LPARAM)&c, SMTO_BLOCK, 20000, &res);   // run on the UI thread
        SendHttp(s, c.ok ? 200 : 400, "application/json", c.ok ? BuildStateJson() : "{\"error\":" + JStr(c.err) + "}");
        return;
    }
    SendHttp(s, 404, "application/json", "{\"error\":\"unknown\"}");
}

static DWORD WINAPI RemoteThread(LPVOID) {
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET ls = INVALID_SOCKET; int boundPort = 0;
    while (!g_quit) {
        if (!g_cfg.remoteOn) {
            if (ls != INVALID_SOCKET) { closesocket(ls); ls = INVALID_SOCKET; g_remoteListening = false; }
            Sleep(200); continue;
        }
        if (ls == INVALID_SOCKET || boundPort != g_cfg.remotePort) {
            if (ls != INVALID_SOCKET) closesocket(ls);
            ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)g_cfg.remotePort); a.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 8) != 0) {
                g_remoteErr = L"port " + std::to_wstring(g_cfg.remotePort) + L" is in use"; closesocket(ls); ls = INVALID_SOCKET; g_remoteListening = false;
                Sleep(2000); continue;
            }
            boundPort = g_cfg.remotePort; g_remoteErr.clear(); g_remoteListening = true; Log(L"remote listening on port %d", boundPort);
        }
        fd_set rs; FD_ZERO(&rs); FD_SET(ls, &rs); timeval to = { 0, 200000 };
        if (select(0, &rs, nullptr, nullptr, &to) > 0) {
            sockaddr_in peer = {}; int pl = sizeof(peer);
            SOCKET c = accept(ls, (sockaddr*)&peer, &pl);
            if (c != INVALID_SOCKET) {
                char ip[32] = {}; inet_ntop(AF_INET, &peer.sin_addr, ip, 32);
                HandleClient(c, ip); shutdown(c, SD_BOTH); closesocket(c);
            }
        }
    }
    if (ls != INVALID_SOCKET) closesocket(ls);
    return 0;
}

// Discovery: the phone broadcasts "ANYWHEEL_DISCOVER" to remotePort+1; we answer with ping JSON.
static DWORD WINAPI DiscoveryThread(LPVOID) {
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)(g_cfg.remotePort + 1)); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr*)&a, sizeof(a)) != 0) { Log(L"discovery bind failed"); return 0; }
    DWORD tv = 300; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    char buf[256];
    while (!g_quit) {
        sockaddr_in from = {}; int fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0 || !g_cfg.remoteOn) continue;
        buf[n] = 0;
        if (strncmp(buf, "ANYWHEEL_DISCOVER", 17) == 0) { std::string r = PingJson(); sendto(s, r.c_str(), (int)r.size(), 0, (sockaddr*)&from, fl); }
    }
    closesocket(s);
    return 0;
}

static void SetRemote(bool on) {
    if (on) EnsurePin();
    FirewallRule(on);
    g_cfg.remoteOn = on ? 1 : 0; SaveConfig();
}
