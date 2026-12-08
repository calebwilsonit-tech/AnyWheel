// AnyWheel for Linux
// Reads a PXN V99 (or any force-feedback wheel) through evdev and re-exposes only steering / throttle /
// brake / clutch / buttons on a uinput virtual wheel, and passes force feedback from the game back to the
// real wheel. While ON, the real wheel is grabbed (EVIOCGRAB) so Forza Horizon 6 (running under Proton)
// only sees the clean virtual wheel.
//
// Windows -> Linux equivalents:
//   vJoy virtual wheel      -> uinput device with force feedback (EV_FF upload / erase / play)
//   HidHide                 -> exclusive evdev grab of the real wheel while the bridge is on
//   DirectInput wheel       -> evdev (input) + a second evdev handle for force feedback
//   SendInput keys          -> uinput keyboard
//   GDI+ window             -> GTK 4 + cairo (see ui.inc), same layout and pages

#include <gtk/gtk.h>
#include <glib-unix.h>
#include <csignal>
#include <libevdev/libevdev.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <time.h>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <functional>
#include <condition_variable>

#include "synth.h"     // shared with Windows: Forza telemetry parser + FFB synthesizer
#include "version.h"   // generated from VERSION

typedef long LONG;

// ------------------------------------------------------------------ settings
static const uint16_t WHEEL_VID = 0x11FF, WHEEL_PID = 0x3245;
// The virtual wheel uses vJoy's USB ids so FH6 picks the same wheel profile it uses on Windows.
static const uint16_t VIRT_VID = 0x1234, VIRT_PID = 0xBEAD;
static const char* VIRT_NAME = "vJoy Device";
static const char* KBD_NAME = "AnyWheel Keyboard";
static const int FH6_APPID = 2483190;

enum { NAXES = 12 };
static const int AXIS_CODES[NAXES] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_THROTTLE, ABS_RUDDER, ABS_WHEEL, ABS_GAS, ABS_BRAKE, ABS_MISC };
static const char* AXIS_NAMES[NAXES] = { "X", "Y", "Z", "Rx", "Ry", "Rz", "Throttle", "Rudder", "Wheel", "Gas", "Brake", "Misc" };
enum { F_STEER, F_THROTTLE, F_BRAKE, F_CLUTCH, F_COUNT };
static const char* FUNC_NAMES[F_COUNT] = { "Steering", "Throttle", "Brake", "Clutch" };

// ---- button / D-pad mapping
// sources 0..31 = wheel buttons 1..32, 32..35 = D-pad up/right/down/left
enum { SRC_BUTTONS = 32, SRC_POV0 = 32, SRC_COUNT = 36 };
enum MapType : char { MAP_DEFAULT = 'd', MAP_NONE = 'n', MAP_VBTN = 'v', MAP_KEY = 'k' };
struct Mapping { MapType type = MAP_DEFAULT; int val = 0; };   // val: virtual button 1..32, or Linux key code
static const char* POV_NAMES[4] = { "D-pad Up", "D-pad Right", "D-pad Down", "D-pad Left" };

struct Config {
    Mapping map[SRC_COUNT];
    int axis[F_COUNT] = { 0, 2, 5, 6 };    // axis slot (AXIS_CODES index), -1 = not used
    int invert[F_COUNT] = { 0, 0, 0, 0 };
    int ffbStrength = 25;                   // percent, 0..100 (direct-drive: start low)
    int ffbInvert = 0;
    int autoOff = 1;
    int configured = 0;
    int ffbMode = 0;        // 0 = Auto, 1 = FH6's own force feedback only, 2 = bridge-generated (telemetry) only
    int roadDetail = 50;    // 0..100
    int telePort = 5300;    // FH6 Data Out port
    int remoteOn = 0;       // phone remote (LAN web server) enabled
    int remotePort = 47800; // phone remote HTTP port (discovery uses remotePort + 1)
    std::string pin;        // 6-digit pairing code
    int autoUpdate = 1;     // check GitHub for updates on start
    std::string fh6Path;
} g_cfg;

static std::string g_cfgDir, g_stateDir, g_iniPath;

// ------------------------------------------------------------------ small helpers
static uint32_t Tick() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000ull + t.tv_nsec / 1000000); }
static void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static bool FileExists(const std::string& p) { struct stat s; return stat(p.c_str(), &s) == 0 && S_ISREG(s.st_mode); }
static std::string EnvOr(const char* k, const std::string& def) { const char* v = getenv(k); return v && *v ? v : def; }
static void MkdirP(const std::string& p) { std::string c; for (size_t i = 0; i < p.size(); i++) { c += p[i]; if (p[i] == '/' && c.size() > 1) mkdir(c.c_str(), 0755); } mkdir(p.c_str(), 0755); }
static std::string Fmt(const char* fmt, ...) { char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap); return b; }

static std::mutex g_logMx;
static void Log(const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> l(g_logMx);
    FILE* fp = fopen((g_stateDir + "/AnyWheel.log").c_str(), "a");
    if (fp) { time_t now = time(nullptr); tm lt; localtime_r(&now, &lt); timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        fprintf(fp, "%02d:%02d:%02d.%03ld  %s\n", lt.tm_hour, lt.tm_min, lt.tm_sec, ts.tv_nsec / 1000000, buf); fclose(fp); }
}

// ------------------------------------------------------------------ INI (same keys as the Windows app)
typedef std::map<std::string, std::map<std::string, std::string>> Ini;
static Ini ReadIni(const std::string& path) {
    Ini ini; std::ifstream f(path); std::string line, sec;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') { sec = line.substr(1, line.find(']') - 1); continue; }
        size_t eq = line.find('='); if (eq == std::string::npos) continue;
        ini[sec][line.substr(0, eq)] = line.substr(eq + 1);
    }
    return ini;
}
static int IniInt(Ini& ini, const char* s, const std::string& k, int def) { auto& m = ini[s]; auto it = m.find(k); return it == m.end() ? def : atoi(it->second.c_str()); }
static std::string IniStr(Ini& ini, const char* s, const std::string& k, const std::string& def) { auto& m = ini[s]; auto it = m.find(k); return it == m.end() ? def : it->second; }

static void LoadConfig() {
    Ini ini = ReadIni(g_iniPath); const char* s = "Bridge";
    Config d; g_cfg = d;
    for (int i = 0; i < F_COUNT; i++) {
        g_cfg.axis[i] = IniInt(ini, s, std::string(FUNC_NAMES[i]) + "Axis", g_cfg.axis[i]);
        if (g_cfg.axis[i] >= NAXES) g_cfg.axis[i] = -1;
        g_cfg.invert[i] = IniInt(ini, s, std::string(FUNC_NAMES[i]) + "Invert", g_cfg.invert[i]);
    }
    g_cfg.ffbStrength = std::clamp(IniInt(ini, s, "FFBStrength2", g_cfg.ffbStrength), 0, 100);
    g_cfg.ffbInvert = IniInt(ini, s, "FFBInvert", g_cfg.ffbInvert);
    g_cfg.autoOff = IniInt(ini, s, "AutoOff", g_cfg.autoOff);
    g_cfg.configured = IniInt(ini, s, "Configured", 0);
    g_cfg.ffbMode = std::clamp(IniInt(ini, s, "FFBMode", g_cfg.ffbMode), 0, 2);
    g_cfg.roadDetail = std::clamp(IniInt(ini, s, "RoadDetail", g_cfg.roadDetail), 0, 100);
    g_cfg.telePort = IniInt(ini, s, "TelemetryPort", g_cfg.telePort);
    g_cfg.remoteOn = IniInt(ini, s, "RemoteOn", g_cfg.remoteOn);
    g_cfg.remotePort = IniInt(ini, s, "RemotePort", g_cfg.remotePort);
    g_cfg.autoUpdate = IniInt(ini, s, "AutoUpdate", g_cfg.autoUpdate);
    g_cfg.pin = IniStr(ini, s, "Pin", "");
    g_cfg.fh6Path = IniStr(ini, s, "FH6Path", "");
    for (int i = 0; i < SRC_COUNT; i++) {
        std::string v = IniStr(ini, "Buttons", "S" + std::to_string(i), "d");
        Mapping m; m.type = v.empty() ? MAP_DEFAULT : (MapType)v[0]; m.val = v.size() > 1 ? atoi(v.c_str() + 1) : 0;
        if (m.type != MAP_NONE && m.type != MAP_VBTN && m.type != MAP_KEY) m.type = MAP_DEFAULT;
        if (m.type == MAP_VBTN && (m.val < 1 || m.val > 32)) m.type = MAP_DEFAULT;
        if (m.type == MAP_KEY && (m.val < 1 || m.val > KEY_MAX)) m.type = MAP_DEFAULT;
        g_cfg.map[i] = m;
    }
}
static void SaveConfig() {
    std::ostringstream o;
    o << "[Bridge]\n";
    for (int i = 0; i < F_COUNT; i++) o << FUNC_NAMES[i] << "Axis=" << g_cfg.axis[i] << "\n" << FUNC_NAMES[i] << "Invert=" << g_cfg.invert[i] << "\n";
    o << "FFBStrength2=" << g_cfg.ffbStrength << "\nFFBInvert=" << g_cfg.ffbInvert << "\nAutoOff=" << g_cfg.autoOff << "\nConfigured=" << g_cfg.configured
      << "\nFFBMode=" << g_cfg.ffbMode << "\nRoadDetail=" << g_cfg.roadDetail << "\nTelemetryPort=" << g_cfg.telePort
      << "\nRemoteOn=" << g_cfg.remoteOn << "\nRemotePort=" << g_cfg.remotePort << "\nAutoUpdate=" << g_cfg.autoUpdate
      << "\nPin=" << g_cfg.pin << "\nFH6Path=" << g_cfg.fh6Path << "\n[Buttons]\n";
    for (int i = 0; i < SRC_COUNT; i++) {
        const Mapping& m = g_cfg.map[i]; o << "S" << i << "=" << (char)m.type;
        if (m.type == MAP_VBTN || m.type == MAP_KEY) o << m.val;
        o << "\n";
    }
    std::string tmp = g_iniPath + ".tmp";
    { std::ofstream f(tmp, std::ios::trunc); f << o.str(); }
    rename(tmp.c_str(), g_iniPath.c_str());
}

// ------------------------------------------------------------------ processes / Steam
// FH6 runs under Proton: its Wine process has "...\forzahorizon6.exe" on the command line.
static bool IsFH6Running() {
    DIR* d = opendir("/proc"); if (!d) return false; bool found = false;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        std::ifstream f(std::string("/proc/") + e->d_name + "/cmdline", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(f)), {});
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        if (s.find("forzahorizon6.exe") != std::string::npos && s.find("anywheel") == std::string::npos) { found = true; break; }
    }
    closedir(d); return found;
}

static std::string FindFH6() {
    std::string home = EnvOr("HOME", "");
    std::vector<std::string> roots = { home + "/.local/share/Steam", home + "/.steam/steam", home + "/.var/app/com.valvesoftware.Steam/.local/share/Steam" };
    std::vector<std::string> libs = roots;
    for (auto& r : roots) {
        std::ifstream f(r + "/steamapps/libraryfolders.vdf"); std::string line;
        while (std::getline(f, line)) {
            size_t k = line.find("\"path\""); if (k == std::string::npos) continue;
            size_t a = line.find('"', k + 6); if (a == std::string::npos) continue; size_t e = line.find('"', a + 1); if (e == std::string::npos) continue;
            libs.push_back(line.substr(a + 1, e - a - 1));
        }
    }
    for (auto& l : libs) { std::string c = l + "/steamapps/common/ForzaHorizon6/forzahorizon6.exe"; if (FileExists(c)) return c; }
    return "";
}

static void OpenUrl(const std::string& url) {
    pid_t p = fork();
    if (p == 0) { setsid(); execlp("xdg-open", "xdg-open", url.c_str(), (char*)nullptr); _exit(127); }
}

// ------------------------------------------------------------------ shared state
static std::atomic<bool> g_quit{ false }, g_bridgeOn{ false }, g_setupActive{ false };
static std::atomic<int> g_helperMode{ 0 };      // 0 = all, 1+F = only that function live
static std::mutex g_stateMx;
static LONG g_raw[NAXES];                       // latest raw axes, normalized 0..32767
static LONG g_out[F_COUNT];
static std::string g_wheelStatus = "Wheel: not connected", g_vjoyStatus = "Virtual wheel: not started", g_wheelName;
static std::atomic<long> g_ffbCount{ 0 }, g_ffbConst{ 0 }, g_ffbCond{ 0 }, g_ffbPeriodic{ 0 };
static bool g_phys[SRC_COUNT];                  // live physical button / D-pad state (for the UI)
static std::atomic<bool> g_mapCapture{ false }; // UI is waiting for a key to assign
static std::atomic<bool> g_uiWantsInput{ false }; // a page showing live inputs is open
static std::atomic<int> g_wheelButtons{ 24 };
static std::atomic<bool> g_wheelPresent{ false }, g_devHasFfb{ false }, g_vjOwned{ false }, g_hidden{ false };
static std::string g_wheelPath; static std::mutex g_wheelPathMx;
static std::atomic<bool> g_uinputOk{ true };    // /dev/uinput usable

// ------------------------------------------------------------------ keyboard (uinput) for button -> key mappings
static int g_kbd = -1;
static bool g_keyDown[SRC_COUNT]; static int g_keyCode[SRC_COUNT];
static void Emit(int fd, int type, int code, int value) {
    input_event e = {}; e.type = (uint16_t)type; e.code = (uint16_t)code; e.value = value;
    if (write(fd, &e, sizeof(e)) < 0) {}
}
static bool OpenKeyboard() {
    if (g_kbd >= 0) return true;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0) return false;
    ioctl(fd, UI_SET_EVBIT, EV_KEY); ioctl(fd, UI_SET_EVBIT, EV_SYN);
    for (int k = 1; k < 256; k++) ioctl(fd, UI_SET_KEYBIT, k);
    uinput_setup us = {}; us.id.bustype = BUS_VIRTUAL; us.id.vendor = 0x1209; us.id.product = 0xA77E; us.id.version = 1;
    snprintf(us.name, UINPUT_MAX_NAME_SIZE, "%s", KBD_NAME);
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) { close(fd); return false; }
    g_kbd = fd; Log("keyboard device created"); return true;
}
static void SendKey(int code, bool down) {
    if (code <= 0 || code > 255 || !OpenKeyboard()) return;
    Emit(g_kbd, EV_KEY, code, down ? 1 : 0); Emit(g_kbd, EV_SYN, SYN_REPORT, 0);
}
static void ReleaseAllKeys() {
    for (int i = 0; i < SRC_COUNT; i++) if (g_keyDown[i]) { SendKey(g_keyCode[i], false); g_keyDown[i] = false; g_keyCode[i] = 0; }
}
static void CloseKeyboard() { ReleaseAllKeys(); if (g_kbd >= 0) { ioctl(g_kbd, UI_DEV_DESTROY); close(g_kbd); g_kbd = -1; } }

// ------------------------------------------------------------------ FFB command queue (virtual wheel thread -> FFB thread)
enum CmdKind { C_UPLOAD, C_ERASE, C_PLAY, C_GAIN, C_RESET };
struct FfbCmd { CmdKind kind; int id = -1; int value = 0; ff_effect eff{}; };
static std::mutex g_qMx; static std::deque<FfbCmd> g_q;
static void Push(const FfbCmd& c) { std::lock_guard<std::mutex> l(g_qMx); if (g_q.size() < 4096) g_q.push_back(c); g_ffbCount++; }

// ------------------------------------------------------------------ the real wheel (evdev)
static bool TestBit(const unsigned long* bits, int b) { return (bits[b / (8 * sizeof(long))] >> (b % (8 * sizeof(long)))) & 1; }
#define NLONGS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))

struct WheelDev {
    int fd = -1; std::string path, name;
    input_absinfo abs[NAXES] = {}; bool has[NAXES] = {};
    int btnCode[32] = {}; int nbtn = 0;
    LONG raw[NAXES] = {}; bool btn[32] = {}; int hatX = 0, hatY = 0;
    bool grabbed = false;
} g_wh;

// Picks the PXN wheel if present, otherwise the first force-feedback wheel/joystick (never our own devices).
static std::string FindWheelPath(std::string* nameOut) {
    std::vector<std::string> nodes;
    if (DIR* d = opendir("/dev/input")) { while (dirent* e = readdir(d)) if (!strncmp(e->d_name, "event", 5)) nodes.push_back(std::string("/dev/input/") + e->d_name); closedir(d); }
    std::sort(nodes.begin(), nodes.end(), [](const std::string& a, const std::string& b) { return atoi(a.c_str() + 16) < atoi(b.c_str() + 16); });
    std::string best, bestName; int bestScore = 0;
    for (auto& n : nodes) {
        int fd = open(n.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0) continue;
        input_id id = {}; char name[256] = {}; unsigned long ev[NLONGS(EV_MAX + 1)] = {}, ab[NLONGS(ABS_MAX + 1)] = {}, ff[NLONGS(FF_MAX + 1)] = {};
        ioctl(fd, EVIOCGID, &id); ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev); ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(ab)), ab); ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff)), ff);
        close(fd);
        if ((id.vendor == VIRT_VID && id.product == VIRT_PID) || !strncmp(name, "AnyWheel", 8)) continue;
        int score = 0;
        if (id.vendor == WHEEL_VID && id.product == WHEEL_PID) score = 3;
        else if (TestBit(ev, EV_ABS) && TestBit(ab, ABS_X) && TestBit(ev, EV_FF) && TestBit(ff, FF_CONSTANT)) score = 2;
        if (score > bestScore) { bestScore = score; best = n; bestName = name; }
    }
    if (nameOut) *nameOut = bestName;
    return best;
}

static LONG Norm(const input_absinfo& a, int v) {
    if (a.maximum <= a.minimum) return 0;
    double t = (double)(v - a.minimum) / (double)(a.maximum - a.minimum);
    return (LONG)std::lround(std::clamp(t, 0.0, 1.0) * 32767.0);
}

static void CloseWheel() {
    g_wheelPresent = false; g_hidden = false;
    if (g_wh.fd >= 0) { if (g_wh.grabbed) ioctl(g_wh.fd, EVIOCGRAB, 0); close(g_wh.fd); Log("wheel released"); }
    g_wh = WheelDev();
}

static bool OpenWheel() {
    if (g_wh.fd >= 0) return true;
    std::string name, path = FindWheelPath(&name); if (path.empty()) return false;
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { Log("cannot open %s: %s", path.c_str(), strerror(errno)); return false; }
    WheelDev w; w.fd = fd; w.path = path; w.name = name;
    unsigned long ab[NLONGS(ABS_MAX + 1)] = {}, kb[NLONGS(KEY_MAX + 1)] = {}, ks[NLONGS(KEY_MAX + 1)] = {};
    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(ab)), ab); ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kb)), kb); ioctl(fd, EVIOCGKEY(sizeof(ks)), ks);
    for (int i = 0; i < NAXES; i++) if (TestBit(ab, AXIS_CODES[i]) && ioctl(fd, EVIOCGABS(AXIS_CODES[i]), &w.abs[i]) == 0) { w.has[i] = true; w.raw[i] = Norm(w.abs[i], w.abs[i].value); }
    // button order like Linux joydev / DirectInput: BTN_JOYSTICK..KEY_MAX first, then BTN_MISC..BTN_JOYSTICK
    for (int k = BTN_JOYSTICK; k <= KEY_MAX && w.nbtn < 32; k++) if (TestBit(kb, k)) w.btnCode[w.nbtn++] = k;
    for (int k = BTN_MISC; k < BTN_JOYSTICK && w.nbtn < 32; k++) if (TestBit(kb, k)) w.btnCode[w.nbtn++] = k;
    for (int i = 0; i < w.nbtn; i++) w.btn[i] = TestBit(ks, w.btnCode[i]);
    input_absinfo h = {};
    if (TestBit(ab, ABS_HAT0X) && ioctl(fd, EVIOCGABS(ABS_HAT0X), &h) == 0) w.hatX = h.value;
    if (TestBit(ab, ABS_HAT0Y) && ioctl(fd, EVIOCGABS(ABS_HAT0Y), &h) == 0) w.hatY = h.value;
    g_wh = w; g_wheelButtons = std::max(1, w.nbtn);
    { std::lock_guard<std::mutex> l(g_wheelPathMx); g_wheelPath = path; }
    { std::lock_guard<std::mutex> l(g_stateMx); g_wheelName = name; }
    g_wheelPresent = true;
    Log("wheel opened for input: %s (%s), %d buttons", name.c_str(), path.c_str(), w.nbtn);
    return true;
}

// Hide the real wheel from the game: an exclusive grab means no other program receives its input.
static void SetGrab(bool on) {
    if (g_wh.fd < 0 || g_wh.grabbed == on) return;
    if (ioctl(g_wh.fd, EVIOCGRAB, on ? 1 : 0) == 0) { g_wh.grabbed = on; g_hidden = on; Log("wheel %s", on ? "grabbed (hidden from games)" : "ungrabbed"); }
    else Log("EVIOCGRAB(%d) failed: %s", (int)on, strerror(errno));
}

// ------------------------------------------------------------------ FFB effects on the real wheel
struct Eff {
    bool used = false; ff_effect eff{}; int real = -1;     // real = effect id on the wheel
    bool playing = false; int count = 1; int dirty = 0;
};
enum { MAX_VIRT_EFFECTS = 64 };
static Eff g_eff[MAX_VIRT_EFFECTS];
static int g_ffb = -1;                      // second handle on the wheel, used only by the FFB thread
static bool g_ffbHasGain = false;
static int g_devGain = 0xFFFF;              // gain the game asked for
static std::atomic<bool> g_ffbMuted{ false };   // safety cutoff tripped
static bool g_synthOwns = false;            // bridge-generated force feedback is driving the wheel
static uint32_t g_lastGameForceTick = 0;    // last time FH6 sent a real (non-zero) steering force

// ---- FFB trace (what the game actually sends) -> AnyWheel_ffb.log
static FILE* g_trace = nullptr; static long g_traceLines = 0; static std::mutex g_traceMx;
static void Trace(const char* fmt, ...) {
    std::lock_guard<std::mutex> tl(g_traceMx);
    if (g_traceLines > 400000) return;
    if (!g_trace) { g_trace = fopen((g_stateDir + "/AnyWheel_ffb.log").c_str(), "w"); if (!g_trace) return; }
    char buf[512]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    fprintf(g_trace, "%8u %s\n", Tick() % 100000000u, buf); g_traceLines++;
    if ((g_traceLines & 63) == 0) fflush(g_trace);
}

static void FfWrite(int code, int value) { if (g_ffb >= 0) Emit(g_ffb, EV_FF, code, value); }
static double SoftScale() {   // strength applied to the effects themselves when the wheel has no gain control
    if (g_ffbHasGain) return 1.0;
    return g_ffbMuted ? 0.0 : (g_devGain / 65535.0) * (g_cfg.ffbStrength / 100.0);
}
static void ApplyGain() {
    if (g_ffb < 0 || !g_devHasFfb || !g_ffbHasGain) return;
    double g = g_ffbMuted ? 0.0 : (g_devGain / 65535.0) * (g_cfg.ffbStrength / 100.0);
    FfWrite(FF_GAIN, (int)std::clamp(g * 65535.0, 0.0, 65535.0));
}

static void ReleaseReal(int& real) { if (real >= 0 && g_ffb >= 0) { FfWrite(real, 0); ioctl(g_ffb, EVIOCRMFF, real); } real = -1; }
static void ReleaseEffect(Eff& e) { ReleaseReal(e.real); e = Eff(); }
static void ReleaseAllEffects() { for (auto& e : g_eff) ReleaseEffect(e); }

static int16_t S16(double v) { return (int16_t)std::clamp(std::lround(v), -32767L, 32767L); }

// The game's effect as it should be played on the real wheel: reversed if asked, scaled when needed.
static ff_effect Translate(const ff_effect& src) {
    ff_effect e = src; double k = SoftScale(); bool inv = g_cfg.ffbInvert != 0; double s = inv ? -k : k;
    switch (e.type) {
    case FF_CONSTANT: e.u.constant.level = S16(src.u.constant.level * s); break;
    case FF_RAMP: e.u.ramp.start_level = S16(src.u.ramp.start_level * s); e.u.ramp.end_level = S16(src.u.ramp.end_level * s); break;
    case FF_PERIODIC: e.u.periodic.magnitude = S16(src.u.periodic.magnitude * s); e.u.periodic.offset = S16(src.u.periodic.offset * s);
        e.u.periodic.custom_data = nullptr; e.u.periodic.custom_len = 0;
        if (e.u.periodic.waveform == FF_CUSTOM) e.u.periodic.waveform = FF_SINE;
        break;
    case FF_SPRING: case FF_DAMPER: case FF_INERTIA: case FF_FRICTION:
        for (auto& c : e.u.condition) {
            if (inv) { std::swap(c.right_coeff, c.left_coeff); std::swap(c.right_saturation, c.left_saturation); c.center = S16(-c.center); }
            c.right_coeff = S16(c.right_coeff * k); c.left_coeff = S16(c.left_coeff * k);
        }
        break;
    }
    return e;
}

static bool UploadReal(const ff_effect& want, int& real) {
    ff_effect e = want; e.id = (int16_t)real;
    if (ioctl(g_ffb, EVIOCSFF, &e) < 0) {
        Log("EVIOCSFF type 0x%x failed: %s", want.type, strerror(errno));
        if (real >= 0) { ReleaseReal(real); e.id = -1; if (ioctl(g_ffb, EVIOCSFF, &e) < 0) return false; } else return false;
    }
    real = e.id; return true;
}

static void PushEffect(Eff& e) {
    if (g_ffb < 0 || !g_devHasFfb || !e.used) return;
    bool fresh = e.real < 0;
    if (!UploadReal(Translate(e.eff), e.real)) return;
    if (fresh && e.playing && !g_synthOwns) FfWrite(e.real, e.count);
}

static void TraceCmd(const FfbCmd& c) {
    switch (c.kind) {
    case C_UPLOAD: {
        const ff_effect& e = c.eff;
        // skip exact repeats (FH6 re-sends identical effects many times a second)
        static std::string last[MAX_VIRT_EFFECTS];
        std::string key = Fmt("%u %u %u %d %d %d %d", e.type, e.direction, e.replay.length, e.u.constant.level, e.u.periodic.magnitude, e.u.condition[0].right_coeff, e.u.condition[0].center);
        if (c.id >= 0 && c.id < MAX_VIRT_EFFECTS) { if (last[c.id] == key) return; last[c.id] = key; }
        Trace("UPLOAD  id=%d type=0x%02x dir=0x%04x len=%u delay=%u %s", c.id, e.type, e.direction, e.replay.length, e.replay.delay,
            e.type == FF_CONSTANT ? Fmt("level=%d", e.u.constant.level).c_str() :
            e.type == FF_PERIODIC ? Fmt("wave=0x%02x mag=%d off=%d period=%u", e.u.periodic.waveform, e.u.periodic.magnitude, e.u.periodic.offset, e.u.periodic.period).c_str() :
            e.type == FF_RAMP ? Fmt("%d -> %d", e.u.ramp.start_level, e.u.ramp.end_level).c_str() :
            Fmt("center=%d r=%d l=%d rs=%u ls=%u db=%u", e.u.condition[0].center, e.u.condition[0].right_coeff, e.u.condition[0].left_coeff,
                e.u.condition[0].right_saturation, e.u.condition[0].left_saturation, e.u.condition[0].deadband).c_str());
        break; }
    case C_ERASE: Trace("ERASE   id=%d", c.id); break;
    case C_PLAY: Trace("PLAY    id=%d count=%d", c.id, c.value); break;
    case C_GAIN: Trace("GAIN    %d", c.value); break;
    case C_RESET: Trace("RESET"); break;
    }
}

static void HandleFfb(const FfbCmd& c) {
    TraceCmd(c);
    if (c.kind == C_GAIN) { g_devGain = std::clamp(c.value, 0, 0xFFFF); if (g_ffbHasGain) ApplyGain(); else for (auto& e : g_eff) if (e.used) e.dirty = 1; return; }
    if (c.kind == C_RESET) { ReleaseAllEffects(); return; }
    if (c.id < 0 || c.id >= MAX_VIRT_EFFECTS) return;
    Eff& e = g_eff[c.id];
    switch (c.kind) {
    case C_UPLOAD: {
        if (e.used && e.eff.type != c.eff.type) ReleaseReal(e.real);
        bool same = e.used && memcmp(&e.eff, &c.eff, sizeof(ff_effect)) == 0;
        e.used = true; e.eff = c.eff; e.eff.id = (int16_t)c.id;
        if (c.eff.type == FF_CONSTANT) { g_ffbConst++; if (std::abs(c.eff.u.constant.level) > 160) g_lastGameForceTick = Tick(); }
        else if (c.eff.type == FF_PERIODIC) g_ffbPeriodic++;
        else if (c.eff.type >= FF_SPRING && c.eff.type <= FF_INERTIA) g_ffbCond++;
        if (!same || e.real < 0) e.dirty = 1;
        break; }
    case C_ERASE: ReleaseEffect(e); break;
    case C_PLAY:
        if (c.value <= 0) { e.playing = false; if (e.real >= 0) FfWrite(e.real, 0); }
        else {
            e.playing = true; e.count = c.value;
            if (e.real < 0 || e.dirty) { e.dirty = 0; bool had = e.real >= 0; PushEffect(e); if (had && !g_synthOwns && e.real >= 0) FfWrite(e.real, e.count); }
            else if (!g_synthOwns) FfWrite(e.real, e.count);
        }
        break;
    default: break;
    }
}

// Write each changed effect to the wheel once per tick. While the bridge's own force feedback is driving
// the wheel, FH6's changes are kept and written when FH6 takes over again.
static void FlushEffects() {
    if (g_ffb < 0 || !g_devHasFfb || g_synthOwns) return;
    for (auto& e : g_eff) if (e.used && e.dirty) { e.dirty = 0; PushEffect(e); }
}

// ------------------------------------------------------------------ FH6 "Data Out" telemetry (UDP)
static std::mutex g_teleMx; static Tele g_tele; static uint32_t g_teleTick = 0;
static std::atomic<long> g_telePackets{ 0 }; static std::atomic<int> g_teleRate{ 0 }; static std::atomic<int> g_teleLen{ 0 };
static std::string g_teleErr;

static void TeleThread() {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_cfg.telePort); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || bind(s, (sockaddr*)&a, sizeof(a)) != 0) {
        g_teleErr = "port " + std::to_string(g_cfg.telePort) + " busy (another telemetry app?)";
        Log("telemetry bind failed on port %d", g_cfg.telePort); if (s >= 0) close(s); return;
    }
    timeval tv = { 0, 200000 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[2048]; long countWindow = 0; uint32_t windowStart = Tick();
    while (!g_quit) {
        ssize_t n = recv(s, buf, sizeof(buf), 0);
        if (n > 0) {
            Tele t;
            if (ParseForza(buf, (int)n, t)) {
                std::lock_guard<std::mutex> l(g_teleMx); g_tele = t; g_teleTick = Tick();
                g_telePackets++; countWindow++; g_teleLen = (int)n;
            }
        }
        if (Tick() - windowStart >= 1000) { g_teleRate = (int)countWindow; countWindow = 0; windowStart = Tick(); }
    }
    close(s);
}

// ------------------------------------------------------------------ bridge-generated force feedback
// SynthOut is in DirectInput units (0..10000); Linux force feedback uses 0..0x7FFF.
struct SynthFx { int spring = -1, damper = -1, constant = -1, sine = -1; } g_sfx;
static SynthState g_synthState; static SynthOut g_synthLast; static uint32_t g_synthLastPush = 0; static uint32_t g_synthLastTs = 0;
static int16_t DiToFf(long v) { return S16(v * 32767.0 / 10000.0); }

static ff_effect CondFx(uint16_t type, long k) {
    ff_effect e = {}; e.type = type; e.id = -1; e.direction = 0x4000; e.replay.length = 0;
    for (auto& c : e.u.condition) { c.right_coeff = c.left_coeff = DiToFf(std::clamp(k, 0L, 10000L)); c.right_saturation = c.left_saturation = 0xFFFF; }
    if (!g_ffbHasGain) { double s = SoftScale(); for (auto& c : e.u.condition) { c.right_coeff = S16(c.right_coeff * s); c.left_coeff = S16(c.left_coeff * s); } }
    return e;
}
static void ReleaseSynthFx() { for (int* p : { &g_sfx.spring, &g_sfx.damper, &g_sfx.constant, &g_sfx.sine }) ReleaseReal(*p); }
static void SynthSet(int& real, const ff_effect& e) {
    bool fresh = real < 0;
    if (UploadReal(e, real) && fresh) FfWrite(real, 1);
}
static void ApplySynth(const SynthOut& o, bool force) {
    if (g_ffb < 0 || !g_devHasFfb) return;
    double s = (g_cfg.ffbInvert ? -1.0 : 1.0) * SoftScale();
    if (force || o.spring != g_synthLast.spring || g_sfx.spring < 0) SynthSet(g_sfx.spring, CondFx(FF_SPRING, o.spring));
    if (force || o.damper != g_synthLast.damper || g_sfx.damper < 0) SynthSet(g_sfx.damper, CondFx(FF_DAMPER, o.damper));
    if (force || o.constant != g_synthLast.constant || g_sfx.constant < 0) {
        ff_effect e = {}; e.type = FF_CONSTANT; e.id = -1; e.direction = 0xC000;   // positive = towards +X, like DirectInput
        e.u.constant.level = S16(DiToFf(o.constant) * s); SynthSet(g_sfx.constant, e);
    }
    if (force || o.sineMag != g_synthLast.sineMag || o.sinePeriodMs != g_synthLast.sinePeriodMs || g_sfx.sine < 0) {
        ff_effect e = {}; e.type = FF_PERIODIC; e.id = -1; e.direction = 0xC000; e.u.periodic.waveform = FF_SINE;
        e.u.periodic.magnitude = S16(DiToFf(std::max(0L, o.sineMag)) * std::fabs(s)); e.u.periodic.period = (uint16_t)std::max(1L, o.sinePeriodMs);
        SynthSet(g_sfx.sine, e);
    }
    g_synthLast = o;
}

// Decide who drives the wheel: FH6's own effects, or the bridge's telemetry-based effects.
static void SetSynthOwns(bool own) {
    if (own == g_synthOwns) return;
    g_synthOwns = own;
    if (g_ffb < 0 || !g_devHasFfb) return;
    if (own) {
        for (auto& e : g_eff) if (e.real >= 0) FfWrite(e.real, 0);
        g_synthState = SynthState(); g_synthLast = SynthOut(); g_synthLast.spring = -1;
        Log("force feedback source -> bridge (telemetry)");
    } else {
        ReleaseSynthFx();
        for (auto& e : g_eff) if (e.used) { e.dirty = 0; PushEffect(e); if (e.real >= 0 && e.playing) FfWrite(e.real, e.count); }
        Log("force feedback source -> FH6");
    }
}

static std::atomic<int> g_srcShown{ 0 };   // 0 none, 1 FH6, 2 bridge+telemetry, 3 bridge basic (no telemetry)
static void SynthTick(bool forceRewrite) {
    uint32_t now = Tick();
    Tele t; uint32_t tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
    bool teleLive = tt && now - tt < 1000;
    bool gameForce = g_lastGameForceTick && now - g_lastGameForceTick < 3000;
    bool own;
    switch (g_cfg.ffbMode) {
    case 1: own = false; break;                 // FH6 only
    case 2: own = true; break;                  // bridge only
    default: own = !gameForce; break;           // Auto: bridge unless FH6 sends real forces
    }
    SetSynthOwns(own);
    if (!own) { g_srcShown = 1; return; }
    g_srcShown = teleLive ? 2 : 3;
    if (forceRewrite) ApplySynth(g_synthLast, true);
    if (now - g_synthLastPush < 10) return;     // update the wheel at 100 Hz max
    float dt = (now - g_synthLastPush) / 1000.f; g_synthLastPush = now;
    SynthOut o;
    if (teleLive) {
        if (t.timestampMs == g_synthLastTs) return;   // no new packet since last update
        g_synthLastTs = t.timestampMs;
        o = ComputeSynth(t, dt, g_cfg.roadDetail, g_synthState);
    } else {
        Tele none; o = ComputeSynth(none, dt, g_cfg.roadDetail, g_synthState);   // gentle centring + damping
    }
    ApplySynth(o, false);
    static uint32_t lastTrace = 0;
    if (now - lastTrace > 100) {
        lastTrace = now;
        Trace("SYNTH tele=%d race=%d kmh=%.0f slipF=%.2f grip=%.2f spring=%ld damper=%ld const=%ld sine=%ld/%ldms",
            (int)teleLive, (int)t.raceOn, t.speed * 3.6f, (std::fabs(t.combSlip[0]) + std::fabs(t.combSlip[1])) / 2, o.grip, o.spring, o.damper, o.constant, o.sineMag, o.sinePeriodMs);
    }
}

static bool OpenFfb() {
    if (g_ffb >= 0) return true;
    std::string path; { std::lock_guard<std::mutex> l(g_wheelPathMx); path = g_wheelPath; }
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) { Log("cannot open %s for force feedback: %s", path.c_str(), strerror(errno)); g_devHasFfb = false; return false; }
    unsigned long ff[NLONGS(FF_MAX + 1)] = {}; ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff)), ff);
    if (!TestBit(ff, FF_CONSTANT) && !TestBit(ff, FF_SPRING) && !TestBit(ff, FF_PERIODIC)) { close(fd); g_devHasFfb = false; Log("wheel has no force feedback"); return false; }
    g_ffb = fd; g_ffbHasGain = TestBit(ff, FF_GAIN);
    int n = 0; ioctl(fd, EVIOCGEFFECTS, &n);
    if (TestBit(ff, FF_AUTOCENTER)) FfWrite(FF_AUTOCENTER, 0);
    g_devGain = 0xFFFF; g_devHasFfb = true;
    Log("wheel opened for force feedback: %d effect slots, gain %s", n, g_ffbHasGain ? "yes" : "no (scaled in software)");
    return true;
}
static void CloseFfb() {
    if (g_ffb < 0) return;
    ReleaseSynthFx(); g_synthOwns = false;
    ReleaseAllEffects();
    close(g_ffb); g_ffb = -1; g_devHasFfb = false;
    Log("force feedback released");
}

// Force feedback thread: owns g_ffb. Takes FH6's effects from the virtual wheel queue (coalesced), or runs
// the telemetry-generated effects, and writes to the wheel without ever blocking steering input.
static void FfbThread() {
    int lastStrength = -1, lastInvert = -1; bool lastMuted = false; uint32_t lastTry = 0;
    std::vector<FfbCmd> batch; batch.reserve(4096);
    while (!g_quit) {
        bool want = g_bridgeOn && g_wheelPresent;
        if (!want) {
            if (g_ffb >= 0) CloseFfb();
            g_srcShown = 0; lastStrength = -1;
            { std::lock_guard<std::mutex> l(g_qMx); g_q.clear(); }
            SleepMs(20); continue;
        }
        if (g_ffb < 0 && Tick() - lastTry > 1000) { lastTry = Tick(); if (OpenFfb()) lastStrength = -1; }
        if (g_ffb < 0) { { std::lock_guard<std::mutex> l(g_qMx); g_q.clear(); } SleepMs(20); continue; }
        bool rewrite = false;
        if (g_cfg.ffbStrength != lastStrength || g_ffbMuted != lastMuted || g_cfg.ffbInvert != lastInvert) {
            bool invChanged = lastInvert != -1 && g_cfg.ffbInvert != lastInvert;
            lastStrength = g_cfg.ffbStrength; lastMuted = g_ffbMuted; lastInvert = g_cfg.ffbInvert; ApplyGain();
            if (g_ffbMuted) for (auto& e : g_eff) if (e.real >= 0) FfWrite(e.real, 0);
            if (!g_ffbHasGain || invChanged) { for (auto& e : g_eff) if (e.used) e.dirty = 1; rewrite = true; }
        }
        batch.clear();
        { std::lock_guard<std::mutex> l(g_qMx); batch.assign(g_q.begin(), g_q.end()); g_q.clear(); }
        for (const FfbCmd& c : batch) HandleFfb(c);
        FlushEffects();
        SynthTick(rewrite);
        SleepMs(2);
    }
    CloseFfb();
}

// ------------------------------------------------------------------ virtual wheel (uinput, replaces vJoy)
static int g_vj = -1;
static const int VBTN_CODES[32] = {
    BTN_TRIGGER, BTN_THUMB, BTN_THUMB2, BTN_TOP, BTN_TOP2, BTN_PINKIE, BTN_BASE, BTN_BASE2, BTN_BASE3, BTN_BASE4, BTN_BASE5, BTN_BASE6,
    0x12c, 0x12d, 0x12e, BTN_DEAD,
    BTN_TRIGGER_HAPPY1, BTN_TRIGGER_HAPPY2, BTN_TRIGGER_HAPPY3, BTN_TRIGGER_HAPPY4, BTN_TRIGGER_HAPPY5, BTN_TRIGGER_HAPPY6, BTN_TRIGGER_HAPPY7, BTN_TRIGGER_HAPPY8,
    BTN_TRIGGER_HAPPY9, BTN_TRIGGER_HAPPY10, BTN_TRIGGER_HAPPY11, BTN_TRIGGER_HAPPY12, BTN_TRIGGER_HAPPY13, BTN_TRIGGER_HAPPY14, BTN_TRIGGER_HAPPY15, BTN_TRIGGER_HAPPY16 };

static bool OpenVJoy() {
    if (g_vj >= 0) return true;
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        g_uinputOk = false;
        g_vjoyStatus = errno == ENOENT ? "Virtual wheel: uinput module not loaded" : "Virtual wheel: no access to /dev/uinput";
        return false;
    }
    g_uinputOk = true;
    for (int ev : { EV_KEY, EV_ABS, EV_FF, EV_SYN }) ioctl(fd, UI_SET_EVBIT, ev);
    for (int c : VBTN_CODES) ioctl(fd, UI_SET_KEYBIT, c);
    for (int f : { FF_CONSTANT, FF_RAMP, FF_PERIODIC, FF_SQUARE, FF_TRIANGLE, FF_SINE, FF_SAW_UP, FF_SAW_DOWN,
                   FF_SPRING, FF_FRICTION, FF_DAMPER, FF_INERTIA, FF_GAIN, FF_AUTOCENTER }) ioctl(fd, UI_SET_FFBIT, f);
    uinput_setup us = {}; us.id.bustype = BUS_USB; us.id.vendor = VIRT_VID; us.id.product = VIRT_PID; us.id.version = 0x0219;
    snprintf(us.name, UINPUT_MAX_NAME_SIZE, "%s", VIRT_NAME); us.ff_effects_max = 40;
    bool ok = ioctl(fd, UI_DEV_SETUP, &us) == 0;
    for (int a : { ABS_X, ABS_Y, ABS_Z, ABS_RX }) {
        uinput_abs_setup ab = {}; ab.code = (uint16_t)a; ab.absinfo.minimum = 0; ab.absinfo.maximum = 32767;
        ab.absinfo.value = a == ABS_X ? 16384 : 0; ok = ok && ioctl(fd, UI_ABS_SETUP, &ab) == 0;
    }
    for (int a : { ABS_HAT0X, ABS_HAT0Y }) { uinput_abs_setup ab = {}; ab.code = (uint16_t)a; ab.absinfo.minimum = -1; ab.absinfo.maximum = 1; ok = ok && ioctl(fd, UI_ABS_SETUP, &ab) == 0; }
    if (!ok || ioctl(fd, UI_DEV_CREATE) < 0) { Log("uinput create failed: %s", strerror(errno)); close(fd); g_vjoyStatus = "Virtual wheel: could not be created"; return false; }
    g_vj = fd; g_vjOwned = true; g_vjoyStatus = "Virtual wheel: active";
    Log("virtual wheel created (%04x:%04x \"%s\")", VIRT_VID, VIRT_PID, VIRT_NAME);
    return true;
}
static void CloseVJoy() {
    if (g_vj < 0) return;
    ioctl(g_vj, UI_DEV_DESTROY); close(g_vj); g_vj = -1; g_vjOwned = false; g_vjoyStatus = "Virtual wheel: idle";
    std::lock_guard<std::mutex> l(g_qMx); g_q.clear(); g_q.push_back(FfbCmd{ C_RESET });
}

// Answers the game's force-feedback requests on the virtual wheel. Uploads must be answered quickly
// (the game waits for them), so this only records them; the FFB thread does the slow USB writes.
static void VirtFfbPump() {
    if (g_vj < 0) return;
    input_event ev;
    while (read(g_vj, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
            uinput_ff_upload up = {}; up.request_id = (uint32_t)ev.value;
            if (ioctl(g_vj, UI_BEGIN_FF_UPLOAD, &up) == 0) {
                FfbCmd c{ C_UPLOAD }; c.id = up.effect.id; c.eff = up.effect;
                c.eff.u.periodic.custom_data = nullptr;   // user pointer, never followed
                Push(c); up.retval = 0; ioctl(g_vj, UI_END_FF_UPLOAD, &up);
            }
        } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
            uinput_ff_erase er = {}; er.request_id = (uint32_t)ev.value;
            if (ioctl(g_vj, UI_BEGIN_FF_ERASE, &er) == 0) { FfbCmd c{ C_ERASE }; c.id = (int)er.effect_id; Push(c); er.retval = 0; ioctl(g_vj, UI_END_FF_ERASE, &er); }
        } else if (ev.type == EV_FF) {
            if (ev.code == FF_GAIN) { FfbCmd c{ C_GAIN }; c.value = ev.value; Push(c); }
            else if (ev.code == FF_AUTOCENTER) { /* the bridge keeps the wheel's own centring off */ }
            else { FfbCmd c{ C_PLAY }; c.id = ev.code; c.value = ev.value; Push(c); }
        }
    }
}

// ------------------------------------------------------------------ worker thread
static void Worker() {
    int lastPov = -2; uint32_t lastTry = 0, lastProc = 0;
    LONG lastSent[4] = { -1, -1, -1, -1 }; LONG lastVb = -1;
    // oscillation detector state
    LONG oscPrev = -1; int oscDir = 0; LONG oscTurn = -1; std::deque<uint32_t> oscRev; uint32_t lastSteerTrace = 0;
    while (!g_quit) {
        bool want = g_bridgeOn || g_setupActive || g_uiWantsInput;
        if (!want) {
            CloseKeyboard(); if (g_trace) { std::lock_guard<std::mutex> tl(g_traceMx); fflush(g_trace); }
            CloseWheel(); CloseVJoy(); lastPov = -2; lastVb = -1; for (auto& v : lastSent) v = -1;
            { std::lock_guard<std::mutex> l(g_stateMx); g_wheelStatus = "Wheel: released (bridge off)"; }
            SleepMs(30); continue;
        }
        if (g_wh.fd < 0 && Tick() - lastTry > 1000) {
            lastTry = Tick();
            bool ok = OpenWheel();
            std::lock_guard<std::mutex> l(g_stateMx);
            g_wheelStatus = ok ? "Wheel: " + g_wheelName + " connected" : "Wheel: PXN not found - is it plugged in?";
        }
        static uint32_t lastVjTry = 0;
        if (g_bridgeOn) { if (g_vj < 0 && (lastVjTry == 0 || Tick() - lastVjTry > 1000)) { lastVjTry = Tick(); if (OpenVJoy()) OpenKeyboard(); } }
        else { CloseVJoy(); CloseKeyboard(); lastVjTry = 0; }
        SetGrab(g_bridgeOn);
        VirtFfbPump();

        bool changed = false;
        if (g_wh.fd >= 0) {
            pollfd p[2] = { { g_wh.fd, POLLIN, 0 }, { g_vj, POLLIN, 0 } };
            int r = poll(p, g_vj >= 0 ? 2 : 1, 4);
            if (r > 0 && (p[0].revents & (POLLERR | POLLHUP | POLLNVAL))) { CloseWheel(); continue; }
            input_event ev[64];
            for (;;) {
                ssize_t n = read(g_wh.fd, ev, sizeof(ev));
                if (n < 0) { if (errno == ENODEV) { CloseWheel(); } break; }
                if (n == 0) break;
                for (int i = 0; i < (int)(n / sizeof(input_event)); i++) {
                    const input_event& e = ev[i];
                    if (e.type == EV_ABS) {
                        if (e.code == ABS_HAT0X) g_wh.hatX = e.value; else if (e.code == ABS_HAT0Y) g_wh.hatY = e.value;
                        else for (int a = 0; a < NAXES; a++) if (g_wh.has[a] && AXIS_CODES[a] == e.code) g_wh.raw[a] = Norm(g_wh.abs[a], e.value);
                        changed = true;
                    } else if (e.type == EV_KEY) {
                        for (int b = 0; b < g_wh.nbtn; b++) if (g_wh.btnCode[b] == e.code) g_wh.btn[b] = e.value != 0;
                        changed = true;
                    } else if (e.type == EV_SYN && e.code == SYN_DROPPED) {
                        // resync after an overflow
                        for (int a = 0; a < NAXES; a++) if (g_wh.has[a]) { input_absinfo ai; if (ioctl(g_wh.fd, EVIOCGABS(AXIS_CODES[a]), &ai) == 0) g_wh.raw[a] = Norm(g_wh.abs[a], ai.value); }
                    }
                }
            }
            if (p[1].revents & POLLIN) VirtFfbPump();
        } else { SleepMs(5); continue; }
        if (g_wh.fd < 0) continue;
        if (!changed && Tick() - lastProc < 8) continue;
        lastProc = Tick();

        LONG raw[NAXES]; memcpy(raw, g_wh.raw, sizeof(raw));
        LONG out[F_COUNT];
        for (int f = 0; f < F_COUNT; f++) {
            int a = g_cfg.axis[f];
            LONG v = (a >= 0 && a < NAXES && g_wh.has[a]) ? raw[a] : (f == F_STEER ? 16384 : 0);
            if (a >= 0 && g_cfg.invert[f]) v = 32767 - v;
            int hm = g_helperMode; if (hm != 0 && hm - 1 != f) v = f == F_STEER ? 16384 : 0;   // mapping helper: hold others still
            out[f] = v;
        }
        { std::lock_guard<std::mutex> l(g_stateMx); memcpy(g_raw, raw, sizeof(raw)); memcpy(g_out, out, sizeof(out)); }
        // ---- safety: detect the wheel swinging back and forth by itself
        if (g_bridgeOn && !g_ffbMuted) {
            LONG s = out[F_STEER]; uint32_t now = Tick();
            if (oscPrev >= 0) {
                int d = (s > oscPrev + 40) ? 1 : (s < oscPrev - 40) ? -1 : 0;
                if (d != 0) {
                    if (oscDir != 0 && d != oscDir) {
                        if (oscTurn >= 0 && labs(s - oscTurn) > 2600) oscRev.push_back(now);
                        oscTurn = s;
                    }
                    if (oscTurn < 0) oscTurn = s;
                    oscDir = d;
                }
            }
            oscPrev = s;
            while (!oscRev.empty() && now - oscRev.front() > 5000) oscRev.pop_front();
            if (oscRev.size() >= 8) {   // 8 big reversals inside 5 s = wheel swinging by itself
                g_ffbMuted = true; oscRev.clear();
                Log("SAFETY: oscillation detected, force feedback muted"); Trace("SAFETY CUTOFF");
            }
            if (now - lastSteerTrace > 50) { lastSteerTrace = now; if (g_ffbCount > 0) Trace("steer=%ld", s); }
        }
        // ---- physical buttons + D-pad directions
        bool phys[SRC_COUNT] = {};
        for (int i = 0; i < g_wh.nbtn && i < SRC_BUTTONS; i++) phys[i] = g_wh.btn[i];
        phys[SRC_POV0 + 0] = g_wh.hatY < 0; phys[SRC_POV0 + 1] = g_wh.hatX > 0;
        phys[SRC_POV0 + 2] = g_wh.hatY > 0; phys[SRC_POV0 + 3] = g_wh.hatX < 0;
        { std::lock_guard<std::mutex> l(g_stateMx); memcpy(g_phys, phys, sizeof(phys)); }
        // ---- apply mapping
        LONG vb = 0; bool povDir[4] = {};
        bool keyNow[SRC_COUNT] = {};
        bool mapLive = g_bridgeOn && !g_mapCapture;   // don't fire keys while assigning in the app
        for (int i = 0; i < SRC_COUNT; i++) {
            const Mapping m = g_cfg.map[i];
            if (!phys[i]) continue;
            switch (m.type) {
            case MAP_DEFAULT: if (i < SRC_BUTTONS) vb |= (1L << i); else povDir[i - SRC_POV0] = true; break;
            case MAP_VBTN: vb |= (1L << (m.val - 1)); break;
            case MAP_KEY: keyNow[i] = mapLive; break;
            default: break;
            }
        }
        for (int i = 0; i < SRC_COUNT; i++) {          // keyboard keys: press / release on edges
            if (keyNow[i] != g_keyDown[i]) {
                int code = g_keyCode[i] ? g_keyCode[i] : g_cfg.map[i].val;
                if (keyNow[i]) { g_keyCode[i] = g_cfg.map[i].val; SendKey(g_keyCode[i], true); }
                else { SendKey(code, false); g_keyCode[i] = 0; }
                g_keyDown[i] = keyNow[i];
            }
        }
        int pov = -1;
        if (povDir[0] && !povDir[2]) pov = 0; else if (povDir[2] && !povDir[0]) pov = 2;
        else if (povDir[1] && !povDir[3]) pov = 1; else if (povDir[3] && !povDir[1]) pov = 3;
        if (g_vj >= 0) {
            const int ax[4] = { ABS_X, ABS_Y, ABS_Z, ABS_RX }; bool any = false;
            for (int f = 0; f < 4; f++) if (out[f] != lastSent[f]) { Emit(g_vj, EV_ABS, ax[f], (int)out[f]); lastSent[f] = out[f]; any = true; }
            if (vb != lastVb) { for (int b = 0; b < 32; b++) if (lastVb < 0 || ((vb ^ lastVb) >> b & 1)) Emit(g_vj, EV_KEY, VBTN_CODES[b], (int)(vb >> b & 1)); lastVb = vb; any = true; }
            if (pov != lastPov) {
                Emit(g_vj, EV_ABS, ABS_HAT0X, pov == 1 ? 1 : pov == 3 ? -1 : 0);
                Emit(g_vj, EV_ABS, ABS_HAT0Y, pov == 0 ? -1 : pov == 2 ? 1 : 0);
                lastPov = pov; any = true;
            }
            if (any) Emit(g_vj, EV_SYN, SYN_REPORT, 0);
        }
    }
    CloseKeyboard(); CloseWheel(); CloseVJoy();
}

// ------------------------------------------------------------------ UI (custom-drawn, see ui.inc)
#include "remote.inc"
#include "update.inc"
#include "ui.inc"
