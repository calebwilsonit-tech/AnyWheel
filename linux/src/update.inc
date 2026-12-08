// AnyWheel self-updater (Linux): checks the latest GitHub release, downloads AnyWheel-linux-x86_64,
// verifies it against the published SHA-256, replaces the running binary and restarts.
#include <curl/curl.h>

static const char* GH_REPO = "calebwilsonit-tech/AnyWheel";
static const char* APK_URL = "https://github.com/calebwilsonit-tech/AnyWheel/releases/latest/download/AnyWheel.apk";
static const char* LINUX_ASSET = "AnyWheel-linux-x86_64";

enum UpdState { UPD_IDLE, UPD_CHECKING, UPD_CURRENT, UPD_AVAILABLE, UPD_DOWNLOADING, UPD_ERROR };
static std::atomic<int> g_updState{ UPD_IDLE };
static std::atomic<int> g_updProgress{ 0 };      // percent while downloading
static std::mutex g_updMx; static std::string g_updLatest, g_updExeUrl, g_updShaUrl, g_updNotes, g_updErr;
static void RequestRestartAfterUpdate();         // ui.inc

// "1.10.2" > "1.9.9"
static int CompareVersions(const std::string& a, const std::string& b) {
    int x[3] = {}, y[3] = {};
    sscanf(a.c_str(), "%d.%d.%d", &x[0], &x[1], &x[2]); sscanf(b.c_str(), "%d.%d.%d", &y[0], &y[1], &y[2]);
    for (int i = 0; i < 3; i++) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

struct HttpCtx { std::string* out; void (*onProgress)(size_t, size_t); };
static size_t HttpWrite(char* p, size_t sz, size_t n, void* u) { ((HttpCtx*)u)->out->append(p, sz * n); return sz * n; }
static int HttpXfer(void* u, curl_off_t total, curl_off_t now, curl_off_t, curl_off_t) {
    auto* c = (HttpCtx*)u; if (c->onProgress) c->onProgress((size_t)now, (size_t)total); return 0;
}
// HTTPS GET (follows redirects). onProgress(received, total) may be null.
static bool HttpGet(const std::string& url, std::string& out, std::string& err, void (*onProgress)(size_t, size_t) = nullptr) {
    CURL* c = curl_easy_init(); if (!c) { err = "no network"; return false; }
    HttpCtx ctx{ &out, onProgress };
    std::string ua = std::string("AnyWheel-Updater/") + AW_VERSION;
    curl_slist* h = curl_slist_append(nullptr, "Accept: application/vnd.github+json, application/octet-stream, */*");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua.c_str()); curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, HttpWrite); curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, HttpXfer); curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx); curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L); curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
    CURLcode rc = curl_easy_perform(c); long code = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(h); curl_easy_cleanup(c);
    if (rc != CURLE_OK) { err = "connection failed"; return false; }
    if (code != 200) { err = "server returned " + std::to_string(code) + (code == 404 ? " (no release yet?)" : ""); return false; }
    return true;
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

static void CheckUpdateThread() {
    g_updState = UPD_CHECKING;
    std::string body, err;
    if (!HttpGet(std::string("https://api.github.com/repos/") + GH_REPO + "/releases/latest", body, err)) {
        std::lock_guard<std::mutex> l(g_updMx); g_updErr = err; g_updState = UPD_ERROR; return;
    }
    std::string tag = JsonField(body, "tag_name"); if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag = tag.substr(1);
    std::lock_guard<std::mutex> l(g_updMx);
    g_updLatest = tag; g_updExeUrl = AssetUrl(body, LINUX_ASSET); g_updShaUrl = AssetUrl(body, std::string(LINUX_ASSET) + ".sha256");
    g_updNotes = JsonField(body, "body");
    if (tag.empty()) { g_updErr = "no release found"; g_updState = UPD_ERROR; }
    else if (CompareVersions(tag, AW_VERSION) > 0 && !g_updExeUrl.empty()) { g_updState = UPD_AVAILABLE; Log("update available: %s", tag.c_str()); }
    else g_updState = UPD_CURRENT;
}
static void CheckForUpdates() { if (g_updState != UPD_CHECKING && g_updState != UPD_DOWNLOADING) std::thread(CheckUpdateThread).detach(); }

static void UpdProgress(size_t got, size_t total) { if (total) g_updProgress = (int)(got * 100 / total); }

static std::string SelfExe() { char b[4096]; ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1); if (n <= 0) return ""; b[n] = 0; return b; }

static void InstallUpdateThread() {
    std::string exeUrl, shaUrl; { std::lock_guard<std::mutex> l(g_updMx); exeUrl = g_updExeUrl; shaUrl = g_updShaUrl; }
    g_updState = UPD_DOWNLOADING; g_updProgress = 0;
    auto fail = [](const std::string& e) { std::lock_guard<std::mutex> l(g_updMx); g_updErr = e; g_updState = UPD_ERROR; Log("update failed: %s", e.c_str()); };
    std::string bin, sha, err;
    if (shaUrl.empty()) return fail("release has no checksum file");
    if (!HttpGet(exeUrl, bin, err, UpdProgress)) return fail(err);
    if (!HttpGet(shaUrl, sha, err)) return fail(err);
    std::string want = sha.substr(0, std::min<size_t>(64, sha.size())); for (auto& ch : want) ch = (char)tolower(ch);
    gchar* got = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar*)bin.data(), bin.size());
    bool okSum = got && want == got; g_free(got);
    if (bin.size() < 100000 || !okSum || memcmp(bin.data(), "\x7f" "ELF", 4) != 0) return fail("download failed the checksum check");
    std::string cur = SelfExe(); if (cur.empty()) return fail("cannot find the running app");
    std::string neu = cur + ".new";
    FILE* f = fopen(neu.c_str(), "wb"); if (!f) return fail("cannot write update file");
    fwrite(bin.data(), 1, bin.size(), f); fclose(f); chmod(neu.c_str(), 0755);
    if (rename(neu.c_str(), cur.c_str()) != 0) { unlink(neu.c_str()); return fail("cannot replace the running app"); }   // Linux allows replacing a running binary
    Log("update installed, restarting");
    RequestRestartAfterUpdate();
}
static void InstallUpdate() { if (g_updState == UPD_AVAILABLE) std::thread(InstallUpdateThread).detach(); }
