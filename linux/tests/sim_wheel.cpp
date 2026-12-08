// End-to-end test without hardware. Creates a simulated PXN V99 (uinput, same USB ids, axes, buttons and
// force feedback), starts AnyWheel with a throw-away config, drives it through the phone-remote HTTP API and
// plays the game's part on the virtual wheel:
//   wheel input -> virtual wheel,  game force feedback -> real wheel,  wheel hidden while on,  keys,
//   telemetry-generated force feedback,  clean shutdown.
// Usage: sim_wheel /path/to/AnyWheel        (needs /dev/uinput access and a desktop session for the window)
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int g_fail = 0, g_pass = 0;
#define CHECK(c, what) do { if (c) { g_pass++; printf("  ok    %s\n", what); } else { g_fail++; printf("  FAIL  %s\n", what); } fflush(stdout); } while (0)
static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static void Emit(int fd, int t, int c, int v) { input_event e = {}; e.type = (uint16_t)t; e.code = (uint16_t)c; e.value = v; if (write(fd, &e, sizeof(e)) < 0) {} }
static void Syn(int fd) { Emit(fd, EV_SYN, SYN_REPORT, 0); }

// ---------------------------------------------------------------- simulated PXN V99
static int g_pxn = -1;
struct FfLog { std::mutex mx; std::vector<ff_effect> uploads; std::vector<std::pair<int, int>> plays; std::vector<int> erases; int gain = -1; int autocenter = -1; } g_ff;
static std::atomic<bool> g_stop{ false };

static void PxnFfThread() {
    while (!g_stop) {
        pollfd p = { g_pxn, POLLIN, 0 }; if (poll(&p, 1, 20) <= 0) continue;
        input_event ev;
        while (read(g_pxn, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
                uinput_ff_upload up = {}; up.request_id = (uint32_t)ev.value;
                ioctl(g_pxn, UI_BEGIN_FF_UPLOAD, &up);
                { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.uploads.push_back(up.effect); }
                up.retval = 0; ioctl(g_pxn, UI_END_FF_UPLOAD, &up);
            } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
                uinput_ff_erase er = {}; er.request_id = (uint32_t)ev.value;
                ioctl(g_pxn, UI_BEGIN_FF_ERASE, &er);
                { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.erases.push_back((int)er.effect_id); }
                er.retval = 0; ioctl(g_pxn, UI_END_FF_ERASE, &er);
            } else if (ev.type == EV_FF) {
                std::lock_guard<std::mutex> l(g_ff.mx);
                if (ev.code == FF_GAIN) g_ff.gain = ev.value; else if (ev.code == FF_AUTOCENTER) g_ff.autocenter = ev.value;
                else g_ff.plays.push_back({ ev.code, ev.value });
            }
        }
    }
}

static bool CreatePxn() {
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK); if (fd < 0) { perror("/dev/uinput"); return false; }
    for (int e : { EV_KEY, EV_ABS, EV_FF, EV_SYN }) ioctl(fd, UI_SET_EVBIT, e);
    for (int k = BTN_TRIGGER; k <= BTN_BASE6; k++) ioctl(fd, UI_SET_KEYBIT, k);                     // 12
    for (int k = BTN_TRIGGER_HAPPY1; k <= BTN_TRIGGER_HAPPY12; k++) ioctl(fd, UI_SET_KEYBIT, k);   // + 12 = 24
    for (int f : { FF_CONSTANT, FF_PERIODIC, FF_SINE, FF_SPRING, FF_DAMPER, FF_FRICTION, FF_INERTIA, FF_RAMP, FF_GAIN, FF_AUTOCENTER }) ioctl(fd, UI_SET_FFBIT, f);
    uinput_setup us = {}; us.id.bustype = BUS_USB; us.id.vendor = 0x11FF; us.id.product = 0x3245; us.id.version = 0x0111;
    snprintf(us.name, UINPUT_MAX_NAME_SIZE, "PXN V99 (simulated)"); us.ff_effects_max = 16;
    ioctl(fd, UI_DEV_SETUP, &us);
    for (int a : { ABS_X, ABS_Z, ABS_RZ, ABS_THROTTLE }) {
        uinput_abs_setup ab = {}; ab.code = (uint16_t)a; ab.absinfo.minimum = 0; ab.absinfo.maximum = 65535; ab.absinfo.value = a == ABS_X ? 32768 : 0;
        ioctl(fd, UI_ABS_SETUP, &ab);
    }
    for (int a : { ABS_HAT0X, ABS_HAT0Y }) { uinput_abs_setup ab = {}; ab.code = (uint16_t)a; ab.absinfo.minimum = -1; ab.absinfo.maximum = 1; ioctl(fd, UI_ABS_SETUP, &ab); }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("UI_DEV_CREATE"); close(fd); return false; }
    g_pxn = fd; return true;
}

// finds /dev/input/eventN by USB ids or name
static std::string FindNode(uint16_t vid, uint16_t pid, const char* name = nullptr) {
    DIR* d = opendir("/dev/input"); std::string out; if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (strncmp(e->d_name, "event", 5)) continue;
        std::string p = std::string("/dev/input/") + e->d_name;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK); if (fd < 0) continue;
        input_id id = {}; char n[256] = {}; ioctl(fd, EVIOCGID, &id); ioctl(fd, EVIOCGNAME(255), n); close(fd);
        if (name ? strcmp(n, name) == 0 : (id.vendor == vid && id.product == pid)) { out = p; break; }
    }
    closedir(d); return out;
}
static std::string WaitNode(uint16_t vid, uint16_t pid, const char* name, int ms) {
    for (int t = 0; t < ms; t += 50) { std::string n = FindNode(vid, pid, name); if (!n.empty()) return n; Sleep(50); }
    return "";
}

// latest values seen on an event node
struct Reader { int fd = -1; int abs[ABS_CNT] = {}; int key[KEY_CNT] = {}; int events = 0;
    void Drain() { input_event e; while (read(fd, &e, sizeof(e)) == (ssize_t)sizeof(e)) { events++; if (e.type == EV_ABS) abs[e.code] = e.value; else if (e.type == EV_KEY) key[e.code] = e.value; } } };

// ---------------------------------------------------------------- phone-remote API
static int g_port = 47950; static const char* PIN = "424242";
static std::string Http(const std::string& path) {
    int s = socket(AF_INET, SOCK_STREAM, 0); sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr*)&a, sizeof(a)) != 0) { close(s); return ""; }
    std::string req = "GET " + path + (path.find('?') == std::string::npos ? "?" : "&") + "pin=" + PIN + " HTTP/1.1\r\nHost: x\r\n\r\n";
    if (send(s, req.data(), req.size(), 0) < 0) {}
    std::string r; char b[8192]; ssize_t n; while ((n = recv(s, b, sizeof(b), 0)) > 0) r.append(b, (size_t)n);
    close(s); size_t p = r.find("\r\n\r\n"); return p == std::string::npos ? r : r.substr(p + 4);
}
static bool Has(const std::string& j, const char* s) { return j.find(s) != std::string::npos; }

static void SendTelemetry(int port, int race, float kmh, int kerb, uint32_t ts) {
    std::vector<uint8_t> b(331, 0); auto pf = [&](int o, float v) { memcpy(&b[o], &v, 4); }; auto pi = [&](int o, int32_t v) { memcpy(&b[o], &v, 4); };
    pi(0, race); pi(4, (int32_t)ts); pf(40, kmh / 3.6f); pf(68, .5f); pf(72, .5f); pf(76, .5f); pf(80, .5f); pi(116, kerb); pi(120, kerb); pf(180, .3f); pf(184, .3f);
    int s = socket(AF_INET, SOCK_DGRAM, 0); sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(s, b.data(), b.size(), 0, (sockaddr*)&a, sizeof(a)); close(s);
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: %s /path/to/AnyWheel\n", argv[0]); return 2; }
    if (!FindNode(0x1234, 0xBEAD, nullptr).empty()) { printf("a vJoy/AnyWheel virtual wheel already exists - close AnyWheel first\n"); return 2; }
    printf("simulated PXN V99\n");
    if (!CreatePxn()) return 1;
    std::thread ffThread(PxnFfThread);
    std::string pxnNode = WaitNode(0x11FF, 0x3245, nullptr, 3000);
    CHECK(!pxnNode.empty(), "simulated wheel appears as an input device");
    Sleep(300);   // let udev apply permissions

    // throw-away config: remote on with a known code, other ports so a real AnyWheel isn't disturbed
    char tmpl[] = "/tmp/anywheel-test-XXXXXX"; std::string dir = mkdtemp(tmpl);
    std::string cfg = dir + "/config/AnyWheel"; std::string cmd = "mkdir -p " + cfg + " " + dir + "/state"; if (system(cmd.c_str())) {}
    FILE* f = fopen((cfg + "/AnyWheel.ini").c_str(), "w");
    fprintf(f, "[Bridge]\nRemoteOn=1\nRemotePort=%d\nPin=%s\nTelemetryPort=5390\nAutoUpdate=0\nAutoOff=0\nFFBStrength2=25\n", g_port, PIN); fclose(f);

    pid_t app = fork();
    if (app == 0) {
        setenv("XDG_CONFIG_HOME", (dir + "/config").c_str(), 1); setenv("XDG_STATE_HOME", (dir + "/state").c_str(), 1);
        execl(argv[1], argv[1], "--gapplication-app-id=io.github.calebwilsonit_tech.AnyWheel.Test", (char*)nullptr); _exit(127);
    }
    std::string st;
    for (int i = 0; i < 100 && st.empty(); i++) { Sleep(100); st = Http("/api/state"); }
    printf("app started\n");
    CHECK(Has(st, "\"app\":\"AnyWheel\""), "phone-remote API answers with the pairing code");

    // ---- bridge on
    printf("bridge on\n");
    st = Http("/api/do?a=power&v=1");
    CHECK(Has(st, "\"bridge\":true"), "bridge turns on");
    std::string vnode = WaitNode(0x1234, 0xBEAD, nullptr, 4000);
    CHECK(!vnode.empty(), "virtual wheel (vJoy ids 1234:BEAD) is created");
    Sleep(1500);
    st = Http("/api/state");
    CHECK(Has(st, "\"wheel\":true"), "AnyWheel found the PXN");
    CHECK(Has(st, "\"hidden\":true"), "PXN is grabbed (hidden from the game)");
    CHECK(Has(st, "\"wheelFfb\":true"), "PXN force feedback opened");
    { std::lock_guard<std::mutex> l(g_ff.mx); CHECK(g_ff.autocenter == 0, "wheel's own auto-centre switched off"); }

    Reader game; game.fd = open(vnode.c_str(), O_RDWR | O_NONBLOCK);       // what FH6 (via Proton) opens
    Reader other; other.fd = open(pxnNode.c_str(), O_RDONLY | O_NONBLOCK);  // any other program reading the real wheel
    CHECK(game.fd >= 0, "game can open the virtual wheel");
    game.Drain(); other.Drain(); other.events = 0;

    // ---- input: steering, pedals, buttons, D-pad
    printf("input\n");
    Emit(g_pxn, EV_ABS, ABS_X, 65535); Emit(g_pxn, EV_ABS, ABS_Z, 32768); Emit(g_pxn, EV_ABS, ABS_RZ, 65535); Emit(g_pxn, EV_ABS, ABS_THROTTLE, 16384);
    Emit(g_pxn, EV_KEY, BTN_TRIGGER, 1); Emit(g_pxn, EV_KEY, BTN_TRIGGER_HAPPY1, 1); Emit(g_pxn, EV_ABS, ABS_HAT0Y, -1); Syn(g_pxn);
    Sleep(150); game.Drain(); other.Drain();
    CHECK(game.abs[ABS_X] == 32767, "steering full right -> virtual X 32767");
    CHECK(std::abs(game.abs[ABS_Y] - 16384) < 40, "throttle half (Z) -> virtual Y");
    CHECK(game.abs[ABS_Z] == 32767, "brake full (Rz) -> virtual Z");
    CHECK(std::abs(game.abs[ABS_RX] - 8192) < 40, "clutch quarter (Throttle) -> virtual Rx");
    CHECK(game.key[BTN_TRIGGER] == 1, "button 1 -> virtual button 1");
    CHECK(game.key[0x12c] == 1, "button 13 -> virtual button 13");
    CHECK(game.abs[ABS_HAT0Y] == -1, "D-pad up -> virtual hat up");
    CHECK(other.events == 0, "other programs see nothing from the grabbed PXN");
    st = Http("/api/state");
    { size_t p = st.find("\"phys\":\""); std::string ph = p == std::string::npos ? "" : st.substr(p + 8, 36);
      CHECK(ph.size() == 36 && ph[0] == '1' && ph[12] == '1' && ph[32] == '1' && ph[1] == '0', "live button / D-pad state reported"); }

    // mapping helper: only throttle live
    Http("/api/set?k=helper&v=2"); Sleep(100); game.Drain();
    CHECK(game.abs[ABS_X] == 16384 && game.abs[ABS_Z] == 0 && std::abs(game.abs[ABS_Y] - 16384) < 40, "mapping helper holds the other controls still");
    Http("/api/set?k=helper&v=0"); Sleep(100); game.Drain();
    CHECK(game.abs[ABS_X] == 32767, "mapping helper off restores steering");

    // button -> virtual button 5, button -> keyboard key
    Http("/api/set?k=map&s=0&t=v&v=5"); Emit(g_pxn, EV_KEY, BTN_TRIGGER, 0); Syn(g_pxn); Sleep(60); Emit(g_pxn, EV_KEY, BTN_TRIGGER, 1); Syn(g_pxn); Sleep(120); game.Drain();
    CHECK(game.key[BTN_TOP2] == 1 && game.key[BTN_TRIGGER] == 0, "button 1 remapped to virtual button 5");
    Http("/api/set?k=map&s=1&t=k&v=72");   // Windows VK 'H' (horn) from the phone app
    // Keyboard device nodes belong to root:input, so a normal user can't watch the key presses; check that
    // the device exists (and only press the button if its events can be captured, so nothing types into the desktop).
    bool kbdExists = false;
    for (int t = 0; t < 40 && !kbdExists; t++) { FILE* pf = fopen("/proc/bus/input/devices", "r"); char line[512];
        while (pf && fgets(line, sizeof(line), pf)) if (strstr(line, "Name=\"AnyWheel Keyboard\"")) kbdExists = true;
        if (pf) fclose(pf); if (!kbdExists) Sleep(50); }
    CHECK(kbdExists, "keyboard device created for key mappings");
    std::string kbdNode = FindNode(0, 0, "AnyWheel Keyboard");
    if (!kbdNode.empty()) {
        Reader kb; kb.fd = open(kbdNode.c_str(), O_RDONLY | O_NONBLOCK);
        if (ioctl(kb.fd, EVIOCGRAB, 1) == 0) {   // keep test key presses away from the desktop
            int downs = 0; input_event e;
            Emit(g_pxn, EV_KEY, BTN_THUMB, 1); Syn(g_pxn); Sleep(80);
            while (read(kb.fd, &e, sizeof(e)) == (ssize_t)sizeof(e)) if (e.type == EV_KEY && e.code == KEY_H && e.value == 1) downs++;
            Emit(g_pxn, EV_KEY, BTN_THUMB, 0); Syn(g_pxn); Sleep(80);
            int ups = 0; while (read(kb.fd, &e, sizeof(e)) == (ssize_t)sizeof(e)) if (e.type == EV_KEY && e.code == KEY_H && e.value == 0) ups++;
            CHECK(downs == 1 && ups == 1, "button 2 mapped to key H presses and releases H");
        }
        close(kb.fd);
    } else printf("  skip  key press delivery (keyboard devices need the input group to watch)\n");
    Http("/api/set?k=map&s=0&t=d&v=0"); Http("/api/set?k=map&s=1&t=d&v=0");

    // ---- force feedback from the game
    printf("force feedback from the game\n");
    Http("/api/set?k=mode&v=1");   // FH6's own only
    { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.uploads.clear(); g_ff.plays.clear(); }
    ff_effect ce = {}; ce.type = FF_CONSTANT; ce.id = -1; ce.direction = 0xC000; ce.u.constant.level = 12000;
    CHECK(ioctl(game.fd, EVIOCSFF, &ce) == 0, "game uploads a constant force to the virtual wheel");
    Emit(game.fd, EV_FF, FF_GAIN, 0xFFFF); Emit(game.fd, EV_FF, ce.id, 1);
    ff_effect sp = {}; sp.type = FF_SPRING; sp.id = -1; sp.u.condition[0].right_coeff = sp.u.condition[0].left_coeff = 8000;
    sp.u.condition[0].right_saturation = sp.u.condition[0].left_saturation = 0xFFFF; sp.u.condition[0].center = 1000;
    CHECK(ioctl(game.fd, EVIOCSFF, &sp) == 0, "game uploads a spring");
    Emit(game.fd, EV_FF, sp.id, 1);
    Sleep(200);
    {
        std::lock_guard<std::mutex> l(g_ff.mx);
        bool gotConst = false, gotSpring = false; for (auto& e : g_ff.uploads) { if (e.type == FF_CONSTANT && e.u.constant.level == 12000) gotConst = true; if (e.type == FF_SPRING && e.u.condition[0].center == 1000) gotSpring = true; }
        CHECK(gotConst, "constant force reaches the PXN unchanged");
        CHECK(gotSpring, "spring reaches the PXN unchanged");
        CHECK(!g_ff.plays.empty() && g_ff.plays.back().second == 1, "effects are started on the PXN");
        CHECK(std::abs(g_ff.gain - (int)(0.25 * 65535)) < 50, "strength 25% applied as PXN gain");
    }
    // repeated identical updates are coalesced
    { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.uploads.clear(); }
    for (int i = 0; i < 200; i++) { ff_effect e = ce; ioctl(game.fd, EVIOCSFF, &e); }
    Sleep(100);
    { std::lock_guard<std::mutex> l(g_ff.mx); CHECK(g_ff.uploads.size() <= 2, "200 identical game updates -> at most 2 USB writes"); }
    // strength + reverse direction
    Http("/api/set?k=strength&v=60"); Http("/api/set?k=invert&v=1"); Sleep(200);
    {
        std::lock_guard<std::mutex> l(g_ff.mx);
        CHECK(std::abs(g_ff.gain - (int)(0.6 * 65535)) < 50, "strength 60% applied");
        bool rev = false, revSpring = false; for (auto& e : g_ff.uploads) { if (e.type == FF_CONSTANT && e.u.constant.level == -12000) rev = true; if (e.type == FF_SPRING && e.u.condition[0].center == -1000) revSpring = true; }
        CHECK(rev, "reverse direction flips the constant force");
        CHECK(revSpring, "reverse direction mirrors the spring centre");
    }
    Http("/api/set?k=invert&v=0");
    // game stops / frees effects
    { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.plays.clear(); g_ff.erases.clear(); }
    Emit(game.fd, EV_FF, ce.id, 0); Sleep(80);
    CHECK(ioctl(game.fd, EVIOCRMFF, sp.id) == 0, "game frees the spring");
    Sleep(150);
    { std::lock_guard<std::mutex> l(g_ff.mx);
      bool stopped = false; for (auto& p : g_ff.plays) if (p.second == 0) stopped = true;
      CHECK(stopped, "stop reaches the PXN"); CHECK(!g_ff.erases.empty(), "freed effect is removed from the PXN"); }

    // ---- generated force feedback from telemetry
    printf("generated force feedback\n");
    Http("/api/set?k=mode&v=2");
    { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.uploads.clear(); }
    for (int i = 0; i < 40; i++) { SendTelemetry(5390, 1, 120, i > 20, 1000 + i * 16); Sleep(16); }
    st = Http("/api/state");
    CHECK(Has(st, "\"live\":true"), "Data Out telemetry received");
    CHECK(Has(st, "\"ffbSource\":2"), "force feedback source = generated from telemetry");
    {
        std::lock_guard<std::mutex> l(g_ff.mx);
        int spring = 0, damper = 0, sine = 0; for (auto& e : g_ff.uploads) { if (e.type == FF_SPRING) spring = std::max(spring, (int)e.u.condition[0].right_coeff); if (e.type == FF_DAMPER) damper++; if (e.type == FF_PERIODIC && e.u.periodic.magnitude > 0) sine++; }
        CHECK(spring > 15000, "speed-dependent centring spring written to the PXN");
        CHECK(damper > 0, "damper written to the PXN");
        CHECK(sine > 0, "kerb rumble written to the PXN");
    }

    // ---- safety cutoff: wheel swinging by itself
    printf("safety\n");
    for (int i = 0; i < 24; i++) { Emit(g_pxn, EV_ABS, ABS_X, (i & 1) ? 60000 : 5000); Syn(g_pxn); Sleep(60); }
    Sleep(100); st = Http("/api/state");
    CHECK(Has(st, "\"muted\":true"), "oscillation mutes force feedback");
    { std::lock_guard<std::mutex> l(g_ff.mx); CHECK(g_ff.gain == 0, "muted = PXN gain 0"); }
    Http("/api/do?a=rearm"); Sleep(100); st = Http("/api/state");
    CHECK(Has(st, "\"muted\":false"), "re-arm works");

    // ---- bridge off
    printf("bridge off\n");
    { std::lock_guard<std::mutex> l(g_ff.mx); g_ff.erases.clear(); }
    st = Http("/api/do?a=power&v=0");
    CHECK(Has(st, "\"bridge\":false"), "bridge turns off");
    Sleep(600);
    CHECK(FindNode(0x1234, 0xBEAD, nullptr).empty(), "virtual wheel removed");
    { std::lock_guard<std::mutex> l(g_ff.mx); CHECK(g_ff.erases.size() >= 3, "generated effects removed from the PXN"); }
    other.Drain(); other.events = 0;
    Emit(g_pxn, EV_ABS, ABS_X, 30000); Syn(g_pxn); Sleep(80); other.Drain();
    CHECK(other.events > 0, "PXN visible to other programs again");

    // ---- shutdown
    kill(app, SIGTERM); int status = 0;
    for (int i = 0; i < 30 && waitpid(app, &status, WNOHANG) == 0; i++) Sleep(100);
    if (waitpid(app, &status, WNOHANG) == 0) { kill(app, SIGKILL); waitpid(app, &status, 0); }
    g_stop = true; ffThread.join();
    close(game.fd); close(other.fd); ioctl(g_pxn, UI_DEV_DESTROY); close(g_pxn);
    cmd = "rm -rf " + dir; if (system(cmd.c_str())) {}
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
