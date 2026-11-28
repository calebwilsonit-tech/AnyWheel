// AnyWheel self-updater: checks the latest GitHub release, downloads AnyWheel.exe,
// verifies it against the published SHA-256, swaps the files and restarts.
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

static const wchar_t* GH_REPO = L"calebwilsonit-tech/AnyWheel";
static const char* APK_URL = "https://github.com/calebwilsonit-tech/AnyWheel/releases/latest/download/AnyWheel.apk";

enum UpdState { UPD_IDLE, UPD_CHECKING, UPD_CURRENT, UPD_AVAILABLE, UPD_DOWNLOADING, UPD_ERROR };
static std::atomic<int> g_updState{ UPD_IDLE };
static std::atomic<int> g_updProgress{ 0 };      // percent while downloading
static std::mutex g_updMx; static std::string g_updLatest, g_updExeUrl, g_updShaUrl, g_updNotes; static std::wstring g_updErr;

// "1.10.2" > "1.9.9"
static int CompareVersions(const std::string& a, const std::string& b) {
    int x[3] = {}, y[3] = {};
    sscanf_s(a.c_str(), "%d.%d.%d", &x[0], &x[1], &x[2]); sscanf_s(b.c_str(), "%d.%d.%d", &y[0], &y[1], &y[2]);
    for (int i = 0; i < 3; i++) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

// HTTPS GET (follows redirects). onProgress(received, total) may be null.
static bool HttpGet(const std::wstring& url, std::string& out, std::wstring& err, void (*onProgress)(size_t, size_t) = nullptr) {
    URL_COMPONENTS uc = { sizeof(uc) }; wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { err = L"bad url"; return false; }
    std::wstring ua = std::wstring(L"AnyWheel-Updater/") + AW_VERSION_W;
    HINTERNET ses = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!ses) { err = L"no network"; return false; }
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, nullptr, nullptr, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    if (req) {
        WinHttpAddRequestHeaders(req, L"Accept: application/vnd.github+json, application/octet-stream, */*", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
        if (WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
            DWORD code = 0, sz = sizeof(code);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
            size_t total = 0; wchar_t lenBuf[32]; DWORD lb = sizeof(lenBuf);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, lenBuf, &lb, nullptr)) total = _wtoi64(lenBuf);
            if (code == 200) {
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(req, &avail) && avail) {
                    size_t old = out.size(); out.resize(old + avail); DWORD rd = 0;
                    if (!WinHttpReadData(req, &out[old], avail, &rd)) break;
                    out.resize(old + rd); if (onProgress) onProgress(out.size(), total);
                }
                ok = true;
            } else err = L"server returned " + std::to_wstring(code) + (code == 404 ? L" (no release yet?)" : L"");
        } else err = L"connection failed";
        WinHttpCloseHandle(req);
    }
    if (con) WinHttpCloseHandle(con); WinHttpCloseHandle(ses);
    return ok;
}

static std::string JsonField(const std::string& j, const char* name) {
    std::string key = std::string("\"") + name + "\""; size_t p = j.find(key); if (p == std::string::npos) return {};
    p = j.find(':', p); p = j.find('"', p); if (p == std::string::npos) return {};
    size_t e = p + 1; std::string v;
    while (e < j.size() && j[e] != '"') { if (j[e] == '\\' && e + 1 < j.size()) { e++; v += j[e] == 'n' ? '\n' : j[e]; } else v += j[e]; e++; }
    return v;
}
static std::string AssetUrl(const std::string& j, const std::string& fileName) {
    std::string tail = "/" + fileName + "\""; size_t p = j.find(tail); if (p == std::string::npos) return {};
    size_t s = j.rfind('"', p); return j.substr(s + 1, p + tail.size() - 1 - (s + 1));
}

static DWORD WINAPI CheckUpdateThread(LPVOID) {
    g_updState = UPD_CHECKING;
    std::string body; std::wstring err;
    if (!HttpGet(std::wstring(L"https://api.github.com/repos/") + GH_REPO + L"/releases/latest", body, err)) {
        std::lock_guard<std::mutex> l(g_updMx); g_updErr = err; g_updState = UPD_ERROR; return 0;
    }
    std::string tag = JsonField(body, "tag_name"); if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag = tag.substr(1);
    std::lock_guard<std::mutex> l(g_updMx);
    g_updLatest = tag; g_updExeUrl = AssetUrl(body, "AnyWheel.exe"); g_updShaUrl = AssetUrl(body, "AnyWheel.exe.sha256");
    g_updNotes = JsonField(body, "body");
    if (tag.empty()) { g_updErr = L"no release found"; g_updState = UPD_ERROR; }
    else if (CompareVersions(tag, AW_VERSION) > 0 && !g_updExeUrl.empty()) { g_updState = UPD_AVAILABLE; Log(L"update available: %S", tag.c_str()); }
    else g_updState = UPD_CURRENT;
    return 0;
}
static void CheckForUpdates() { if (g_updState != UPD_CHECKING && g_updState != UPD_DOWNLOADING) CloseHandle(CreateThread(nullptr, 0, CheckUpdateThread, nullptr, 0, nullptr)); }

static std::string Sha256Hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr; UCHAR dig[32] = {};
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0);
    BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0); BCryptFinishHash(h, dig, 32, 0);
    BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0);
    char hex[65]; for (int i = 0; i < 32; i++) sprintf_s(hex + i * 2, 3, "%02x", dig[i]); return hex;
}

static void UpdProgress(size_t got, size_t total) { if (total) g_updProgress = (int)(got * 100 / total); }

static DWORD WINAPI InstallUpdateThread(LPVOID) {
    std::string exeUrl, shaUrl; { std::lock_guard<std::mutex> l(g_updMx); exeUrl = g_updExeUrl; shaUrl = g_updShaUrl; }
    g_updState = UPD_DOWNLOADING; g_updProgress = 0;
    auto fail = [](const std::wstring& e) { std::lock_guard<std::mutex> l(g_updMx); g_updErr = e; g_updState = UPD_ERROR; Log(L"update failed: %s", e.c_str()); return (DWORD)0; };
    std::string bin, sha; std::wstring err;
    if (shaUrl.empty()) return fail(L"release has no checksum file");
    if (!HttpGet(std::wstring(exeUrl.begin(), exeUrl.end()), bin, err, UpdProgress)) return fail(err);
    if (!HttpGet(std::wstring(shaUrl.begin(), shaUrl.end()), sha, err)) return fail(err);
    std::string want = sha.substr(0, std::min<size_t>(64, sha.size())); for (auto& ch : want) ch = (char)tolower(ch);
    if (bin.size() < 100000 || Sha256Hex(bin) != want) return fail(L"download failed the checksum check");
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cur = exe, neu = cur + L".new", old = cur + L".old";
    FILE* f = _wfopen(neu.c_str(), L"wb"); if (!f) return fail(L"cannot write update file");
    fwrite(bin.data(), 1, bin.size(), f); fclose(f);
    DeleteFileW(old.c_str());
    if (!MoveFileExW(cur.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return fail(L"cannot replace the running app");
    if (!MoveFileExW(neu.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING)) { MoveFileExW(old.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING); return fail(L"cannot install update"); }
    Log(L"update installed, restarting");
    PostMessageW(g_hwnd, WM_APP_REMOTE + 1, 0, 0);   // UI thread: turn off bridge, start new exe, exit
    return 0;
}
static void InstallUpdate() { if (g_updState == UPD_AVAILABLE) CloseHandle(CreateThread(nullptr, 0, InstallUpdateThread, nullptr, 0, nullptr)); }
