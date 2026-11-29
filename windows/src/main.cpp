// AnyWheel (formerly "FH6 Wheel Bridge")
// Reads a PXN V99 (or any DirectInput wheel) and re-exposes only steering / throttle / brake / clutch /
// buttons on a vJoy virtual wheel, and passes force feedback from the game back to the real wheel.
// While ON, HidHide hides the real wheel from Forza Horizon 6 (and the GameInput service it reads
// through) so the game only sees the clean virtual wheel. Other games are unaffected.

#define DIRECTINPUT_VERSION 0x0800
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dinput.h>
#include <setupapi.h>
#include <devguid.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <algorithm>

#pragma warning(disable: 4996 4995)
#include "public.h"
#include "vjoyinterface.h"
#include "synth.h"
#pragma comment(lib, "ws2_32.lib")

#pragma comment(lib, "dinput8.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "vJoyInterface.lib")
#pragma comment(lib, "delayimp.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// ------------------------------------------------------------------ settings
static const WORD WHEEL_VID = 0x11FF, WHEEL_PID = 0x3245;
static const UINT VJOY_ID = 1;
static const wchar_t* HIDHIDE_CLI = L"C:\\Program Files\\Nefarius Software Solutions\\HidHide\\x64\\HidHideCLI.exe";
static const wchar_t* AXIS_NAMES[8] = { L"X", L"Y", L"Z", L"Rx", L"Ry", L"Rz", L"Slider1", L"Slider2" };
enum { F_STEER, F_THROTTLE, F_BRAKE, F_CLUTCH, F_COUNT };
static const wchar_t* FUNC_NAMES[F_COUNT] = { L"Steering", L"Throttle", L"Brake", L"Clutch" };

// ---- button / D-pad mapping
// sources 0..31 = wheel buttons 1..32, 32..35 = D-pad up/right/down/left
enum { SRC_BUTTONS = 32, SRC_POV0 = 32, SRC_COUNT = 36 };
enum MapType : char { MAP_DEFAULT = 'd', MAP_NONE = 'n', MAP_VBTN = 'v', MAP_KEY = 'k' };
struct Mapping { MapType type = MAP_DEFAULT; int val = 0; };   // val: virtual button 1..32, or virtual-key code
static const wchar_t* POV_NAMES[4] = { L"D-pad Up", L"D-pad Right", L"D-pad Down", L"D-pad Left" };

struct Config {
    Mapping map[SRC_COUNT];
    int axis[F_COUNT] = { 0, 2, 5, 6 };    // DirectInput axis index, -1 = not used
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
    std::wstring pin;       // 6-digit pairing code
    int autoUpdate = 1;     // check GitHub for updates on start
    std::wstring fh6Path;
} g_cfg;

static std::wstring g_iniPath, g_exeDir;

static void LoadConfig() {
    const wchar_t* s = L"Bridge"; const wchar_t* f = g_iniPath.c_str();
    for (int i = 0; i < F_COUNT; i++) {
        std::wstring k = std::wstring(FUNC_NAMES[i]) + L"Axis", ki = std::wstring(FUNC_NAMES[i]) + L"Invert";
        g_cfg.axis[i] = GetPrivateProfileIntW(s, k.c_str(), g_cfg.axis[i], f);
        g_cfg.invert[i] = GetPrivateProfileIntW(s, ki.c_str(), g_cfg.invert[i], f);
    }
    // v2: setting renamed so the old (unsafe) 100% value is not carried over
    g_cfg.ffbStrength = std::min(100, std::max(0, (int)GetPrivateProfileIntW(s, L"FFBStrength2", g_cfg.ffbStrength, f)));
    g_cfg.ffbInvert = GetPrivateProfileIntW(s, L"FFBInvert", g_cfg.ffbInvert, f);
    g_cfg.autoOff = GetPrivateProfileIntW(s, L"AutoOff", g_cfg.autoOff, f);
    g_cfg.configured = GetPrivateProfileIntW(s, L"Configured", 0, f);
    g_cfg.ffbMode = std::min(2, std::max(0, (int)GetPrivateProfileIntW(s, L"FFBMode", g_cfg.ffbMode, f)));
    g_cfg.roadDetail = std::min(100, std::max(0, (int)GetPrivateProfileIntW(s, L"RoadDetail", g_cfg.roadDetail, f)));
    g_cfg.telePort = GetPrivateProfileIntW(s, L"TelemetryPort", g_cfg.telePort, f);
    g_cfg.remoteOn = GetPrivateProfileIntW(s, L"RemoteOn", g_cfg.remoteOn, f);
    g_cfg.remotePort = GetPrivateProfileIntW(s, L"RemotePort", g_cfg.remotePort, f);
    g_cfg.autoUpdate = GetPrivateProfileIntW(s, L"AutoUpdate", g_cfg.autoUpdate, f);
    { wchar_t pb[16] = {}; GetPrivateProfileStringW(s, L"Pin", L"", pb, 16, f); g_cfg.pin = pb; }
    for (int i = 0; i < SRC_COUNT; i++) {
        wchar_t k[16], v[32] = {}; swprintf_s(k, L"S%d", i);
        GetPrivateProfileStringW(L"Buttons", k, L"d", v, 32, f);
        Mapping m; m.type = (MapType)(char)v[0]; m.val = _wtoi(v + 1);
        if (m.type != MAP_NONE && m.type != MAP_VBTN && m.type != MAP_KEY) m.type = MAP_DEFAULT;
        if (m.type == MAP_VBTN && (m.val < 1 || m.val > 32)) m.type = MAP_DEFAULT;
        g_cfg.map[i] = m;
    }
    wchar_t buf[MAX_PATH * 2] = {};
    GetPrivateProfileStringW(s, L"FH6Path", L"", buf, MAX_PATH * 2, f);
    g_cfg.fh6Path = buf;
}
static void SaveConfig() {
    const wchar_t* s = L"Bridge"; const wchar_t* f = g_iniPath.c_str();
    auto put = [&](const std::wstring& k, int v) { WritePrivateProfileStringW(s, k.c_str(), std::to_wstring(v).c_str(), f); };
    for (int i = 0; i < F_COUNT; i++) {
        put(std::wstring(FUNC_NAMES[i]) + L"Axis", g_cfg.axis[i]);
        put(std::wstring(FUNC_NAMES[i]) + L"Invert", g_cfg.invert[i]);
    }
    put(L"FFBStrength2", g_cfg.ffbStrength); put(L"FFBInvert", g_cfg.ffbInvert);
    put(L"AutoOff", g_cfg.autoOff); put(L"Configured", g_cfg.configured);
    put(L"FFBMode", g_cfg.ffbMode); put(L"RoadDetail", g_cfg.roadDetail); put(L"TelemetryPort", g_cfg.telePort);
    put(L"RemoteOn", g_cfg.remoteOn); put(L"RemotePort", g_cfg.remotePort); put(L"AutoUpdate", g_cfg.autoUpdate);
    WritePrivateProfileStringW(s, L"Pin", g_cfg.pin.c_str(), f);
    for (int i = 0; i < SRC_COUNT; i++) {
        wchar_t k[16], v[32]; swprintf_s(k, L"S%d", i);
        const Mapping& m = g_cfg.map[i];
        if (m.type == MAP_DEFAULT || m.type == MAP_NONE) swprintf_s(v, L"%c", (wchar_t)m.type); else swprintf_s(v, L"%c%d", (wchar_t)m.type, m.val);
        WritePrivateProfileStringW(L"Buttons", k, v, f);
    }
    WritePrivateProfileStringW(s, L"FH6Path", g_cfg.fh6Path.c_str(), f);
}

// ------------------------------------------------------------------ small helpers
static void Log(const wchar_t* fmt, ...) {
    wchar_t buf[1024]; va_list ap; va_start(ap, fmt); _vsnwprintf_s(buf, _TRUNCATE, fmt, ap); va_end(ap);
    std::wstring p = g_exeDir + L"\\AnyWheel.log";
    FILE* fp = _wfopen(p.c_str(), L"a, ccs=UTF-8");
    if (fp) { SYSTEMTIME t; GetLocalTime(&t); fwprintf(fp, L"%02d:%02d:%02d.%03d  %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf); fclose(fp); }
}

static DWORD RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs = 15000) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si = { sizeof(si) }; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> b(cmd.begin(), cmd.end()); b.push_back(0);
    if (!CreateProcessW(nullptr, b.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return (DWORD)-1;
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code;
}

static bool IsProcessRunning(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = { sizeof(pe) }; bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, name) == 0) { found = true; break; }
    CloseHandle(snap); return found;
}

static bool FileExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

// Finds forzahorizon6.exe in any Steam library listed in libraryfolders.vdf
static std::wstring FindFH6() {
    std::vector<std::wstring> libs = { L"C:\\Program Files (x86)\\Steam" };
    FILE* fp = _wfopen(L"C:\\Program Files (x86)\\Steam\\steamapps\\libraryfolders.vdf", L"r");
    if (fp) {
        char line[2048];
        while (fgets(line, sizeof(line), fp)) {
            const char* k = strstr(line, "\"path\""); if (!k) continue;
            const char* a = strchr(k + 6, '"'); if (!a) continue; const char* e = strchr(a + 1, '"'); if (!e) continue;
            std::string p(a + 1, e); std::string q; for (size_t i = 0; i < p.size(); i++) { if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') i++; q += p[i]; }
            int n = MultiByteToWideChar(CP_UTF8, 0, q.c_str(), -1, nullptr, 0); std::wstring w(n, 0);
            MultiByteToWideChar(CP_UTF8, 0, q.c_str(), -1, &w[0], n); w.resize(n - 1); libs.push_back(w);
        }
        fclose(fp);
    }
    for (auto& l : libs) { std::wstring c = l + L"\\steamapps\\common\\ForzaHorizon6\\forzahorizon6.exe"; if (FileExists(c)) return c; }
    return L"";
}

// HID instance paths of the real wheel (all its collections)
static std::vector<std::wstring> WheelHidInstances() {
    std::vector<std::wstring> out;
    HDEVINFO h = SetupDiGetClassDevsW(&GUID_DEVCLASS_HIDCLASS, nullptr, nullptr, DIGCF_PRESENT);
    if (h == INVALID_HANDLE_VALUE) return out;
    wchar_t pref[64]; swprintf_s(pref, L"HID\\VID_%04X&PID_%04X", WHEEL_VID, WHEEL_PID);
    SP_DEVINFO_DATA d = { sizeof(d) };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(h, i, &d); i++) {
        wchar_t id[512]; if (!SetupDiGetDeviceInstanceIdW(h, &d, id, 512, nullptr)) continue;
        if (_wcsnicmp(id, pref, wcslen(pref)) == 0) out.push_back(id);
    }
    SetupDiDestroyDeviceInfoList(h);
    return out;
}

static void RestartService(const wchar_t* name) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT); if (!scm) return;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
    if (s) {
        SERVICE_STATUS st = {};
        if (QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED) {
            ControlService(s, SERVICE_CONTROL_STOP, &st);
            for (int i = 0; i < 50 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
            StartServiceW(s, 0, nullptr);
            Log(L"restarted service %s", name);
        }
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
}

static std::wstring g_lastHideMsg;
static bool SetHidden(bool hide) {
    if (!FileExists(HIDHIDE_CLI)) { g_lastHideMsg = L"HidHide not installed"; return false; }
    std::wstring args;
    if (hide) {
        auto inst = WheelHidInstances();
        for (auto& i : inst) args += L"--dev-hide \"" + i + L"\" ";
        if (!g_cfg.fh6Path.empty()) args += L"--app-reg \"" + g_cfg.fh6Path + L"\" ";
        const wchar_t* gi[] = { L"C:\\Program Files\\Microsoft GameInput\\x64\\GameInputRedistService.exe", L"C:\\Windows\\System32\\GameInputSvc.exe" };
        for (auto p : gi) if (FileExists(p)) args += L"--app-reg \"" + std::wstring(p) + L"\" ";
        args += L"--inv-on --cloak-on";   // inverse list: hide ONLY from the listed apps
        g_lastHideMsg = L"hiding " + std::to_wstring(inst.size()) + L" wheel interface(s) from FH6";
    } else {
        args = L"--cloak-off";
        g_lastHideMsg = L"wheel visible to all apps";
    }
    DWORD rc = RunHidden(HIDHIDE_CLI, args);
    Log(L"HidHideCLI %s -> %u", args.c_str(), rc);
    // GameInput keeps devices open; restart it so it re-enumerates with the new visibility
    RestartService(L"GameInputRedistService");
    RestartService(L"GameInputSvc");
    return rc == 0;
}

// ------------------------------------------------------------------ shared state
static HWND g_hwnd;
static std::atomic<bool> g_quit{ false }, g_bridgeOn{ false }, g_setupActive{ false };
static std::atomic<int> g_helperMode{ 0 };      // 0 = all, 1+F = only that function live
static std::mutex g_stateMx;
static LONG g_raw[8];                           // latest raw DI axes 0..32767
static BYTE g_btn[32];
static LONG g_out[F_COUNT];
static std::wstring g_wheelStatus = L"Wheel: not connected", g_vjoyStatus = L"vJoy: not started";
static std::atomic<long> g_ffbCount{ 0 }, g_ffbConst{ 0 }, g_ffbCond{ 0 }, g_ffbPeriodic{ 0 };
static bool g_phys[SRC_COUNT];                  // live physical button / D-pad state (for the UI)
static std::atomic<bool> g_mapCapture{ false }; // UI is waiting for a key to assign
static std::atomic<bool> g_uiWantsInput{ false }; // a page showing live inputs is open
static bool g_keyDown[SRC_COUNT]; static int g_keyVk[SRC_COUNT];
static std::atomic<int> g_wheelButtons{ 24 };

static void SendKey(int vk, bool down) {
    if (vk <= 0 || vk > 254) return;
    INPUT in = {}; in.type = INPUT_KEYBOARD;
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    in.ki.wScan = (WORD)(sc & 0xFF);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP) | ((sc & 0xFF00) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(in));
}
static void ReleaseAllKeys() {
    for (int i = 0; i < SRC_COUNT; i++) if (g_keyDown[i]) { SendKey(g_keyVk[i], false); g_keyDown[i] = false; g_keyVk[i] = 0; }
}

// ------------------------------------------------------------------ FFB command queue (vJoy thread -> worker thread)
enum CmdKind { C_NEW, C_REPORT, C_CONST, C_RAMP, C_PERIOD, C_COND, C_ENV, C_OP, C_FREE, C_CTRL, C_GAIN };
struct FfbCmd {
    CmdKind kind; UINT block = 0;
    FFBEType etype = ET_NONE;
    FFB_EFF_REPORT rep{}; FFB_EFF_CONSTANT cst{}; FFB_EFF_RAMP ramp{}; FFB_EFF_PERIOD per{};
    FFB_EFF_COND cond{}; FFB_EFF_ENVLP env{}; FFB_EFF_OP op{}; FFB_CTRL ctrl{}; BYTE gain = 255;
};
static std::mutex g_qMx; static std::deque<FfbCmd> g_q;
static void Push(const FfbCmd& c) { std::lock_guard<std::mutex> l(g_qMx); if (g_q.size() < 4096) g_q.push_back(c); g_ffbCount++; }

// vJoy 2.2 hands signed 16-bit fields over zero-extended (-3000 arrives as 62536). Restore the sign.
static LONG S16(LONG v) { return (v > 32767 && v <= 65535) ? v - 65536 : v; }

static void CALLBACK FfbCallback(PVOID data, PVOID) {
    const FFB_DATA* p = (const FFB_DATA*)data;
    UINT dev = 0; if (Ffb_h_DeviceID(p, &dev) != ERROR_SUCCESS || dev != VJOY_ID) return;
    FFBPType t; if (Ffb_h_Type(p, &t) != ERROR_SUCCESS) return;
    FfbCmd c{};
    UINT blk = 0; Ffb_h_EffectBlockIndex(p, &blk); c.block = blk;
    switch (t) {
    case PT_NEWEFREP: { UINT id = 0; if (Ffb_h_CreateNewEffect(p, &c.etype, &id) == ERROR_SUCCESS) { c.kind = C_NEW; c.block = id; Push(c); } } break;
    case PT_EFFREP:   if (Ffb_h_Eff_Report(p, &c.rep) == ERROR_SUCCESS) { c.kind = C_REPORT; c.block = c.rep.EffectBlockIndex; Push(c); } break;
    case PT_CONSTREP: if (Ffb_h_Eff_Constant(p, &c.cst) == ERROR_SUCCESS) { c.cst.Magnitude = S16(c.cst.Magnitude); c.kind = C_CONST; c.block = c.cst.EffectBlockIndex; Push(c); g_ffbConst++; } break;
    case PT_RAMPREP:  if (Ffb_h_Eff_Ramp(p, &c.ramp) == ERROR_SUCCESS) { c.ramp.Start = S16(c.ramp.Start); c.ramp.End = S16(c.ramp.End); c.kind = C_RAMP; c.block = c.ramp.EffectBlockIndex; Push(c); } break;
    case PT_PRIDREP:  if (Ffb_h_Eff_Period(p, &c.per) == ERROR_SUCCESS) { c.per.Offset = S16(c.per.Offset); c.kind = C_PERIOD; c.block = c.per.EffectBlockIndex; Push(c); g_ffbPeriodic++; } break;
    case PT_CONDREP:  if (Ffb_h_Eff_Cond(p, &c.cond) == ERROR_SUCCESS) { c.cond.CenterPointOffset = S16(c.cond.CenterPointOffset); c.cond.PosCoeff = S16(c.cond.PosCoeff); c.cond.NegCoeff = S16(c.cond.NegCoeff); c.kind = C_COND; c.block = c.cond.EffectBlockIndex; Push(c); g_ffbCond++; } break;
    case PT_ENVREP:   if (Ffb_h_Eff_Envlp(p, &c.env) == ERROR_SUCCESS) { c.kind = C_ENV; c.block = c.env.EffectBlockIndex; Push(c); } break;
    case PT_EFOPREP:  if (Ffb_h_EffOp(p, &c.op) == ERROR_SUCCESS) { c.kind = C_OP; c.block = c.op.EffectBlockIndex; Push(c); } break;
    case PT_BLKFRREP: c.kind = C_FREE; Push(c); break;
    case PT_CTRLREP:  if (Ffb_h_DevCtrl(p, &c.ctrl) == ERROR_SUCCESS) { c.kind = C_CTRL; Push(c); } break;
    case PT_GAINREP:  if (Ffb_h_DevGain(p, &c.gain) == ERROR_SUCCESS) { c.kind = C_GAIN; Push(c); } break;
    default: break;
    }
}

// ------------------------------------------------------------------ DirectInput wheel
static LPDIRECTINPUT8W g_di;
static LPDIRECTINPUTDEVICE8W g_dev;     // input: non-exclusive, read by the worker thread at ~1 kHz
static LPDIRECTINPUTDEVICE8W g_ffb;     // force feedback: exclusive, used only by the FFB thread
static GUID g_wheelGuid = GUID_NULL; static std::atomic<bool> g_wheelPresent{ false };
static std::atomic<bool> g_devHasFfb{ false };

static BOOL CALLBACK EnumDev(const DIDEVICEINSTANCEW* inst, VOID* ctx) {
    if (inst->guidProduct.Data1 == MAKELONG(WHEEL_VID, WHEEL_PID)) { *(GUID*)ctx = inst->guidInstance; return DIENUM_STOP; }
    return DIENUM_CONTINUE;
}

static void CloseWheel();
static bool OpenWheel() {
    if (g_dev) return true;
    if (!g_di && FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) return false;
    GUID g = GUID_NULL;
    g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, EnumDev, &g, DIEDFL_ATTACHEDONLY);
    if (g == GUID_NULL) return false;
    if (FAILED(g_di->CreateDevice(g, &g_dev, nullptr))) { g_dev = nullptr; return false; }
    g_dev->SetDataFormat(&c_dfDIJoystick2);
    // Reading never needs exclusive access. Force feedback uses its own exclusive instance on another thread,
    // so slow USB writes for effects can never hold up the steering.
    g_dev->SetCooperativeLevel(g_hwnd, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
    const DWORD offs[8] = { DIJOFS_X, DIJOFS_Y, DIJOFS_Z, DIJOFS_RX, DIJOFS_RY, DIJOFS_RZ, (DWORD)DIJOFS_SLIDER(0), (DWORD)DIJOFS_SLIDER(1) };
    for (DWORD o : offs) {
        DIPROPRANGE r = {}; r.diph.dwSize = sizeof(r); r.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        r.diph.dwHow = DIPH_BYOFFSET; r.diph.dwObj = o; r.lMin = 0; r.lMax = 32767;
        g_dev->SetProperty(DIPROP_RANGE, &r.diph);
        DIPROPDWORD dz = {}; dz.diph.dwSize = sizeof(dz); dz.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        dz.diph.dwHow = DIPH_BYOFFSET; dz.diph.dwObj = o; dz.dwData = 0;
        g_dev->SetProperty(DIPROP_DEADZONE, &dz.diph);
    }
    g_dev->Acquire();
    { DIDEVCAPS caps = { sizeof(caps) }; if (SUCCEEDED(g_dev->GetCapabilities(&caps))) g_wheelButtons = (int)std::min<DWORD>(32, caps.dwButtons); }
    g_wheelGuid = g; g_wheelPresent = true;
    Log(L"wheel opened for input");
    return true;
}

// ------------------------------------------------------------------ FFB effects on the real wheel
struct Eff {
    bool used = false; FFBEType type = ET_NONE; LPDIRECTINPUTEFFECT fx = nullptr;
    FFB_EFF_REPORT rep{}; bool hasRep = false;
    LONG constMag = 0; LONG rampStart = 0, rampEnd = 0;
    FFB_EFF_PERIOD per{}; FFB_EFF_COND cond{}; FFB_EFF_ENVLP env{}; bool hasEnv = false;
    bool playing = false; DWORD loops = 1;
    int dirty = 0;   // 1 = type-specific params changed, 2 = whole effect changed (pushed once per FFB tick)
};
static Eff g_eff[VJOY_FFB_MAX_EFFECTS_BLOCK_INDEX + 2];
static BYTE g_devGain = 255;
static std::atomic<bool> g_ffbMuted{ false };   // safety cutoff tripped
static bool g_synthOwns = false;                 // bridge-generated force feedback is driving the wheel
static DWORD g_lastGameForceTick = 0;            // last time FH6 sent a real (non-zero) steering force

// ---- FFB trace (what the game actually sends) -> FH6WheelBridge_ffb.log
static FILE* g_trace = nullptr; static long g_traceLines = 0; static std::mutex g_traceMx;
static void Trace(const wchar_t* fmt, ...) {
    std::lock_guard<std::mutex> tl(g_traceMx);
    if (g_traceLines > 400000) return;
    if (!g_trace) { std::wstring p = g_exeDir + L"\\AnyWheel_ffb.log"; g_trace = _wfopen(p.c_str(), L"w, ccs=UTF-8"); if (!g_trace) return; }
    wchar_t buf[512]; va_list ap; va_start(ap, fmt); _vsnwprintf_s(buf, _TRUNCATE, fmt, ap); va_end(ap);
    fwprintf(g_trace, L"%8lu %s\n", GetTickCount() % 100000000, buf); g_traceLines++;
    if ((g_traceLines & 63) == 0) fflush(g_trace);
}

static void ApplyGain() {
    if (!g_ffb || !g_devHasFfb) return;
    DIPROPDWORD p = {}; p.diph.dwSize = sizeof(p); p.diph.dwHeaderSize = sizeof(DIPROPHEADER); p.diph.dwHow = DIPH_DEVICE;
    double g = g_ffbMuted ? 0.0 : (g_devGain / 255.0) * (g_cfg.ffbStrength / 100.0);
    p.dwData = (DWORD)std::min(10000.0, std::max(0.0, g * 10000.0));
    g_ffb->SetProperty(DIPROP_FFGAIN, &p.diph);
}

static void ReleaseEffect(Eff& e) { if (e.fx) { e.fx->Stop(); e.fx->Unload(); e.fx->Release(); e.fx = nullptr; } e = Eff(); }
static void ReleaseAllEffects() { for (auto& e : g_eff) ReleaseEffect(e); }

static const GUID* GuidFor(FFBEType t) {
    switch (t) {
    case ET_CONST: return &GUID_ConstantForce; case ET_RAMP: return &GUID_RampForce; case ET_SQR: return &GUID_Square;
    case ET_SINE: return &GUID_Sine; case ET_TRNGL: return &GUID_Triangle; case ET_STUP: return &GUID_SawtoothUp;
    case ET_STDN: return &GUID_SawtoothDown; case ET_SPRNG: return &GUID_Spring; case ET_DMPR: return &GUID_Damper;
    case ET_INRT: return &GUID_Inertia; case ET_FRCTN: return &GUID_Friction; default: return nullptr;
    }
}

// sign of the effect along the steering axis, from the game's direction
static int DirSign(const Eff& e) {
    int s = 1;
    if (e.hasRep) {
        if (e.rep.Polar) {
            double deg = e.rep.Direction * 360.0 / 32768.0;
            double x = sin(deg * 3.14159265358979 / 180.0);
            if (x < -0.1) s = -1;
        } else {
            SHORT dx = (SHORT)e.rep.DirX; if (dx < 0) s = -1;
        }
    }
    return g_cfg.ffbInvert ? -s : s;
}

static void PushEffect(Eff& e, bool paramsOnlyTypeSpecific) {
    if (!g_ffb || !g_devHasFfb || !e.used) return;
    const GUID* guid = GuidFor(e.type); if (!guid) return;
    int sgn = DirSign(e);
    DWORD axes[1] = { DIJOFS_X }; LONG dir[1] = { 0 };
    DICONSTANTFORCE cf = { std::max(-10000L, std::min(10000L, (LONG)(e.constMag * sgn))) };
    DIRAMPFORCE rf = { e.rampStart * sgn, e.rampEnd * sgn };
    DIPERIODIC pf = { e.per.Magnitude, e.per.Offset * sgn, (e.per.Phase + (sgn < 0 ? 18000u : 0u)) % 36000u, (DWORD)e.per.Period * 1000u };
    DICONDITION cd = {};
    cd.lOffset = e.cond.CenterPointOffset * sgn; cd.lPositiveCoefficient = e.cond.PosCoeff; cd.lNegativeCoefficient = e.cond.NegCoeff;
    cd.dwPositiveSaturation = e.cond.PosSatur ? e.cond.PosSatur : 10000; cd.dwNegativeSaturation = e.cond.NegSatur ? e.cond.NegSatur : 10000;
    cd.lDeadBand = std::min(10000L, std::max(0L, e.cond.DeadBand));
    DIENVELOPE ev = { sizeof(DIENVELOPE), e.env.AttackLevel, e.env.AttackTime * 1000u, e.env.FadeLevel, e.env.FadeTime * 1000u };

    DIEFFECT fx = {}; fx.dwSize = sizeof(DIEFFECT); fx.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
    WORD dur = e.hasRep ? e.rep.Duration : 0xFFFF;
    fx.dwDuration = (dur == 0xFFFF || dur == 0) ? INFINITE : dur * 1000u;
    // gain 0 means "muted" - FH6 creates its rumble sine effects at gain 0 and raises it later
    fx.dwGain = e.hasRep ? (DWORD)(e.rep.Gain * 10000u / 255u) : 10000;
    fx.dwTriggerButton = DIEB_NOTRIGGER; fx.cAxes = 1; fx.rgdwAxes = axes; fx.rglDirection = dir;
    fx.dwStartDelay = e.hasRep ? e.rep.StartDelay * 1000u : 0;
    fx.lpEnvelope = e.hasEnv ? &ev : nullptr;
    switch (e.type) {
    case ET_CONST: fx.cbTypeSpecificParams = sizeof(cf); fx.lpvTypeSpecificParams = &cf; break;
    case ET_RAMP: fx.cbTypeSpecificParams = sizeof(rf); fx.lpvTypeSpecificParams = &rf; break;
    case ET_SPRNG: case ET_DMPR: case ET_INRT: case ET_FRCTN: fx.cbTypeSpecificParams = sizeof(cd); fx.lpvTypeSpecificParams = &cd; break;
    default: fx.cbTypeSpecificParams = sizeof(pf); fx.lpvTypeSpecificParams = &pf; break;
    }
    if (!e.fx) {
        HRESULT hr = g_ffb->CreateEffect(*guid, &fx, &e.fx, nullptr);
        if (FAILED(hr)) { e.fx = nullptr; Log(L"CreateEffect type %d failed 0x%08X", (int)e.type, hr); return; }
        if (e.playing && !g_synthOwns) e.fx->Start(e.loops, 0);
        return;
    }
    DWORD flags = paramsOnlyTypeSpecific ? DIEP_TYPESPECIFICPARAMS
        : (DIEP_TYPESPECIFICPARAMS | DIEP_DURATION | DIEP_GAIN | DIEP_STARTDELAY | DIEP_ENVELOPE);
    HRESULT hr = e.fx->SetParameters(&fx, flags | DIEP_NORESTART);
    if (FAILED(hr)) e.fx->SetParameters(&fx, flags);
}

static void TraceCmd(const FfbCmd& c) {
    // skip exact repeats (FH6 re-sends identical reports ~60x per second)
    static std::wstring last[16][VJOY_FFB_MAX_EFFECTS_BLOCK_INDEX + 2];
    if (c.kind == C_REPORT || c.kind == C_PERIOD || c.kind == C_COND || c.kind == C_CONST) {
        wchar_t key[256];
        switch (c.kind) {
        case C_REPORT: swprintf_s(key, L"%d %u %u %u", (int)c.rep.EffectType, c.rep.Gain, c.rep.Direction, c.rep.Duration); break;
        case C_PERIOD: swprintf_s(key, L"%lu %ld %lu", c.per.Magnitude, c.per.Offset, c.per.Period); break;
        case C_COND: swprintf_s(key, L"%d %ld %ld %ld", (int)c.cond.isY, c.cond.CenterPointOffset, c.cond.PosCoeff, c.cond.NegCoeff); break;
        default: swprintf_s(key, L"%ld", c.cst.Magnitude); break;
        }
        UINT b = std::min<UINT>(c.block, VJOY_FFB_MAX_EFFECTS_BLOCK_INDEX + 1);
        if (last[c.kind][b] == key) return;
        last[c.kind][b] = key;
    }
    switch (c.kind) {
    case C_NEW: Trace(L"NEW     blk=%u type=%d", c.block, (int)c.etype); break;
    case C_REPORT: Trace(L"REPORT  blk=%u type=%d dur=%u gain=%u axesDir=0x%02X polar=%d dir=%u dirY=%u delay=%u",
        c.block, (int)c.rep.EffectType, c.rep.Duration, c.rep.Gain, c.rep.AxesEnabledDirection, (int)c.rep.Polar, c.rep.Direction, c.rep.DirY, c.rep.StartDelay); break;
    case C_CONST: Trace(L"CONST   blk=%u mag=%ld", c.block, c.cst.Magnitude); break;
    case C_RAMP: Trace(L"RAMP    blk=%u %ld -> %ld", c.block, c.ramp.Start, c.ramp.End); break;
    case C_PERIOD: Trace(L"PERIOD  blk=%u mag=%lu off=%ld phase=%lu period=%lu", c.block, c.per.Magnitude, c.per.Offset, c.per.Phase, c.per.Period); break;
    case C_COND: Trace(L"COND    blk=%u isY=%d cp=%ld pos=%ld neg=%ld psat=%lu nsat=%lu db=%ld", c.block, (int)c.cond.isY, c.cond.CenterPointOffset, c.cond.PosCoeff, c.cond.NegCoeff, c.cond.PosSatur, c.cond.NegSatur, c.cond.DeadBand); break;
    case C_ENV: Trace(L"ENV     blk=%u att=%lu/%lu fade=%lu/%lu", c.block, c.env.AttackLevel, c.env.AttackTime, c.env.FadeLevel, c.env.FadeTime); break;
    case C_OP: Trace(L"OP      blk=%u op=%d loops=%u", c.block, (int)c.op.EffectOp, c.op.LoopCount); break;
    case C_FREE: Trace(L"FREE    blk=%u", c.block); break;
    case C_CTRL: Trace(L"CTRL    %d", (int)c.ctrl); break;
    case C_GAIN: Trace(L"GAIN    %u", c.gain); break;
    }
}

static void HandleFfb(const FfbCmd& c) {
    TraceCmd(c);
    if (c.kind == C_CTRL) {
        if (!g_ffb || !g_devHasFfb) return;
        if (g_synthOwns) {   // device-wide commands would also stop the bridge's own effects
            if (c.ctrl == CTRL_STOPALL || c.ctrl == CTRL_DEVRST) for (auto& e : g_eff) { if (e.fx) e.fx->Stop(); e.playing = false; }
            if (c.ctrl == CTRL_DEVRST) ReleaseAllEffects();
            return;
        }
        switch (c.ctrl) {
        case CTRL_ENACT: g_ffb->SendForceFeedbackCommand(DISFFC_SETACTUATORSON); break;
        case CTRL_DISACT: g_ffb->SendForceFeedbackCommand(DISFFC_SETACTUATORSOFF); break;
        case CTRL_STOPALL: for (auto& e : g_eff) { if (e.fx) e.fx->Stop(); e.playing = false; } break;
        case CTRL_DEVRST: ReleaseAllEffects(); g_ffb->SendForceFeedbackCommand(DISFFC_SETACTUATORSON); break;
        case CTRL_DEVPAUSE: g_ffb->SendForceFeedbackCommand(DISFFC_PAUSE); break;
        case CTRL_DEVCONT: g_ffb->SendForceFeedbackCommand(DISFFC_CONTINUE); break;
        }
        return;
    }
    if (c.kind == C_GAIN) { g_devGain = c.gain; ApplyGain(); return; }
    if (c.block == 0 || c.block > VJOY_FFB_MAX_EFFECTS_BLOCK_INDEX) return;
    Eff& e = g_eff[c.block];
    // FH6 re-sends every effect ~60 times a second, mostly unchanged. Only remember what changed here;
    // FlushEffects() writes each changed effect to the wheel once per tick.
    auto mark = [&](int d) { e.dirty = std::max(e.dirty, d); };
    switch (c.kind) {
    case C_NEW: ReleaseEffect(e); e.used = true; e.type = c.etype; break;
    case C_REPORT: {
        if (e.used && e.type != c.rep.EffectType && e.fx) { ReleaseEffect(e); }
        bool same = e.hasRep && e.rep.EffectType == c.rep.EffectType && e.rep.Duration == c.rep.Duration && e.rep.Gain == c.rep.Gain &&
                    e.rep.Polar == c.rep.Polar && e.rep.Direction == c.rep.Direction && e.rep.DirY == c.rep.DirY && e.rep.StartDelay == c.rep.StartDelay;
        e.used = true; e.type = c.rep.EffectType; e.rep = c.rep; e.hasRep = true;
        if (!same || !e.fx) mark(2);
        break; }
    case C_CONST: if (labs(c.cst.Magnitude) > 50) g_lastGameForceTick = GetTickCount();
        if (c.cst.Magnitude != e.constMag || !e.fx) { e.constMag = c.cst.Magnitude; mark(1); } break;
    case C_RAMP: if (c.ramp.Start != e.rampStart || c.ramp.End != e.rampEnd) { e.rampStart = c.ramp.Start; e.rampEnd = c.ramp.End; mark(1); } break;
    case C_PERIOD: if (memcmp(&e.per, &c.per, sizeof(c.per)) != 0) { e.per = c.per; mark(1); } break;
    case C_COND: if (!c.cond.isY && memcmp(&e.cond, &c.cond, sizeof(c.cond)) != 0) { e.cond = c.cond; mark(1); } break;
    case C_ENV: e.env = c.env; e.hasEnv = true; mark(2); break;
    case C_OP:
        if (c.op.EffectOp == EFF_STOP) { e.playing = false; if (e.fx) e.fx->Stop(); }
        else {
            e.playing = true; e.loops = c.op.LoopCount ? c.op.LoopCount : 1; if (e.loops == 255) e.loops = INFINITE;
            if (!e.fx || e.dirty) { PushEffect(e, e.dirty == 1); e.dirty = 0; }   // start with the latest parameters
            if (e.fx && !g_synthOwns) e.fx->Start(e.loops, c.op.EffectOp == EFF_SOLO ? DIES_SOLO : 0);
        }
        break;
    case C_FREE: ReleaseEffect(e); break;
    default: break;
    }
}

// Write each changed effect to the wheel once. While the bridge's own force feedback is driving the wheel,
// FH6's changes are kept and written when FH6 takes over again.
static void FlushEffects() {
    if (!g_ffb || !g_devHasFfb || g_synthOwns) return;
    for (auto& e : g_eff) if (e.used && e.dirty) { int d = e.dirty; e.dirty = 0; PushEffect(e, d == 1 && e.fx != nullptr); }
}

// ------------------------------------------------------------------ FH6 "Data Out" telemetry (UDP)
static std::mutex g_teleMx; static Tele g_tele; static DWORD g_teleTick = 0;
static std::atomic<long> g_telePackets{ 0 }; static std::atomic<int> g_teleRate{ 0 }; static std::atomic<int> g_teleLen{ 0 };
static std::wstring g_teleErr;

static DWORD WINAPI TeleThread(LPVOID) {
    WSADATA wd; if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) { g_teleErr = L"winsock failed"; return 0; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons((u_short)g_cfg.telePort); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s == INVALID_SOCKET || bind(s, (sockaddr*)&a, sizeof(a)) != 0) {
        g_teleErr = L"port " + std::to_wstring(g_cfg.telePort) + L" busy (another telemetry app?)";
        Log(L"telemetry bind failed on port %d", g_cfg.telePort); return 0;
    }
    DWORD tv = 200; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    uint8_t buf[2048]; long countWindow = 0; DWORD windowStart = GetTickCount();
    while (!g_quit) {
        int n = recv(s, (char*)buf, sizeof(buf), 0);
        if (n > 0) {
            Tele t;
            if (ParseForza(buf, n, t)) {
                std::lock_guard<std::mutex> l(g_teleMx); g_tele = t; g_teleTick = GetTickCount();
                g_telePackets++; countWindow++; g_teleLen = n;
            }
        }
        if (GetTickCount() - windowStart >= 1000) { g_teleRate = (int)countWindow; countWindow = 0; windowStart = GetTickCount(); }
    }
    closesocket(s); WSACleanup();
    return 0;
}

// ------------------------------------------------------------------ bridge-generated force feedback
struct SynthFx { LPDIRECTINPUTEFFECT spring = nullptr, damper = nullptr, constant = nullptr, sine = nullptr; } g_sfx;
static SynthState g_synthState; static SynthOut g_synthLast; static DWORD g_synthLastPush = 0; static uint32_t g_synthLastTs = 0;

static LPDIRECTINPUTEFFECT MakeFx(const GUID& g, void* params, DWORD cb) {
    DWORD axes[1] = { DIJOFS_X }; LONG dir[1] = { 0 };
    DIEFFECT fx = {}; fx.dwSize = sizeof(DIEFFECT); fx.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
    fx.dwDuration = INFINITE; fx.dwGain = 10000; fx.dwTriggerButton = DIEB_NOTRIGGER;
    fx.cAxes = 1; fx.rgdwAxes = axes; fx.rglDirection = dir; fx.cbTypeSpecificParams = cb; fx.lpvTypeSpecificParams = params;
    LPDIRECTINPUTEFFECT e = nullptr;
    HRESULT hr = g_ffb->CreateEffect(g, &fx, &e, nullptr);
    if (FAILED(hr)) { Log(L"synth CreateEffect failed 0x%08X", hr); return nullptr; }
    e->Start(1, 0);
    return e;
}
static void SetFxParams(LPDIRECTINPUTEFFECT e, void* params, DWORD cb) {
    if (!e) return;
    DWORD axes[1] = { DIJOFS_X }; LONG dir[1] = { 0 };
    DIEFFECT fx = {}; fx.dwSize = sizeof(DIEFFECT); fx.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
    fx.cAxes = 1; fx.rgdwAxes = axes; fx.rglDirection = dir; fx.cbTypeSpecificParams = cb; fx.lpvTypeSpecificParams = params;
    if (FAILED(e->SetParameters(&fx, DIEP_TYPESPECIFICPARAMS | DIEP_NORESTART))) e->SetParameters(&fx, DIEP_TYPESPECIFICPARAMS);
}
static DICONDITION Cond(long k) {
    DICONDITION c = {}; c.lPositiveCoefficient = c.lNegativeCoefficient = std::min(10000L, std::max(0L, k));
    c.dwPositiveSaturation = c.dwNegativeSaturation = 10000; return c;
}
static void ReleaseSynthFx() {
    for (LPDIRECTINPUTEFFECT* p : { &g_sfx.spring, &g_sfx.damper, &g_sfx.constant, &g_sfx.sine })
        if (*p) { (*p)->Stop(); (*p)->Unload(); (*p)->Release(); *p = nullptr; }
}
static void ApplySynth(const SynthOut& o) {
    if (!g_ffb || !g_devHasFfb) return;
    int sg = g_cfg.ffbInvert ? -1 : 1;
    DICONDITION sp = Cond(o.spring), dm = Cond(o.damper);
    DICONSTANTFORCE cf = { (LONG)o.constant * sg };
    DIPERIODIC pf = { (DWORD)std::max(0L, o.sineMag), 0, 0, (DWORD)o.sinePeriodMs * 1000u };
    if (!g_sfx.spring) g_sfx.spring = MakeFx(GUID_Spring, &sp, sizeof(sp)); else if (o.spring != g_synthLast.spring) SetFxParams(g_sfx.spring, &sp, sizeof(sp));
    if (!g_sfx.damper) g_sfx.damper = MakeFx(GUID_Damper, &dm, sizeof(dm)); else if (o.damper != g_synthLast.damper) SetFxParams(g_sfx.damper, &dm, sizeof(dm));
    if (!g_sfx.constant) g_sfx.constant = MakeFx(GUID_ConstantForce, &cf, sizeof(cf)); else if (o.constant != g_synthLast.constant) SetFxParams(g_sfx.constant, &cf, sizeof(cf));
    if (!g_sfx.sine) g_sfx.sine = MakeFx(GUID_Sine, &pf, sizeof(pf));
    else if (o.sineMag != g_synthLast.sineMag || o.sinePeriodMs != g_synthLast.sinePeriodMs) SetFxParams(g_sfx.sine, &pf, sizeof(pf));
    g_synthLast = o;
}

// Decide who drives the wheel: FH6's own effects, or the bridge's telemetry-based effects.
static void SetSynthOwns(bool own) {
    if (own == g_synthOwns) return;
    g_synthOwns = own;
    if (!g_ffb || !g_devHasFfb) return;
    if (own) {
        for (auto& e : g_eff) if (e.fx) e.fx->Stop();
        g_synthState = SynthState(); g_synthLast = SynthOut(); g_synthLast.spring = -1;
        Log(L"force feedback source -> bridge (telemetry)");
    } else {
        ReleaseSynthFx();
        for (auto& e : g_eff) if (e.used) { e.dirty = 2; if (e.fx) PushEffect(e, false); e.dirty = 0; if (e.fx && e.playing) e.fx->Start(e.loops, 0); }
        Log(L"force feedback source -> FH6");
    }
}

static std::atomic<int> g_srcShown{ 0 };   // 0 none, 1 FH6, 2 bridge+telemetry, 3 bridge basic (no telemetry)
static void SynthTick() {
    DWORD now = GetTickCount();
    Tele t; DWORD tt; { std::lock_guard<std::mutex> l(g_teleMx); t = g_tele; tt = g_teleTick; }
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
    ApplySynth(o);
    static DWORD lastTrace = 0;
    if (now - lastTrace > 100) {
        lastTrace = now;
        Trace(L"SYNTH tele=%d race=%d kmh=%.0f slipF=%.2f grip=%.2f spring=%ld damper=%ld const=%ld sine=%ld/%ldms",
            (int)teleLive, (int)t.raceOn, t.speed * 3.6f, (std::fabs(t.combSlip[0]) + std::fabs(t.combSlip[1])) / 2, o.grip, o.spring, o.damper, o.constant, o.sineMag, o.sinePeriodMs);
    }
}

static void CloseWheel() {
    g_wheelPresent = false;
    if (g_dev) { g_dev->Unacquire(); g_dev->Release(); g_dev = nullptr; Log(L"wheel released"); }
}

static bool OpenFfb() {
    if (g_ffb) return true;
    GUID g = g_wheelGuid; if (!g_di || g == GUID_NULL) return false;
    if (FAILED(g_di->CreateDevice(g, &g_ffb, nullptr))) { g_ffb = nullptr; return false; }
    g_ffb->SetDataFormat(&c_dfDIJoystick2);
    if (FAILED(g_ffb->SetCooperativeLevel(g_hwnd, DISCL_EXCLUSIVE | DISCL_BACKGROUND))) {
        g_ffb->Release(); g_ffb = nullptr; g_devHasFfb = false; return false;
    }
    DIPROPDWORD ac = {}; ac.diph.dwSize = sizeof(ac); ac.diph.dwHeaderSize = sizeof(DIPROPHEADER); ac.diph.dwHow = DIPH_DEVICE; ac.dwData = DIPROPAUTOCENTER_OFF;
    g_ffb->SetProperty(DIPROP_AUTOCENTER, &ac.diph);
    g_ffb->Acquire();
    g_ffb->SendForceFeedbackCommand(DISFFC_RESET); g_ffb->SendForceFeedbackCommand(DISFFC_SETACTUATORSON);
    g_devHasFfb = true;
    Log(L"wheel opened for force feedback (exclusive)");
    return true;
}
static void CloseFfb() {
    if (!g_ffb) return;
    ReleaseSynthFx(); g_synthOwns = false;
    ReleaseAllEffects();
    g_ffb->SendForceFeedbackCommand(DISFFC_RESET);
    g_ffb->Unacquire(); g_ffb->Release(); g_ffb = nullptr; g_devHasFfb = false;
    Log(L"force feedback released");
}

// Force feedback thread: owns g_ffb. Takes FH6's effects from the vJoy queue (coalesced), or runs the
// telemetry-generated effects, and writes to the wheel without ever blocking steering input.
static DWORD WINAPI FfbThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    timeBeginPeriod(1);
    int lastStrength = -1; bool lastMuted = false; DWORD lastTry = 0, lastAcq = 0;
    std::vector<FfbCmd> batch; batch.reserve(4096);
    while (!g_quit) {
        bool want = g_bridgeOn && g_wheelPresent;
        if (!want) {
            if (g_ffb) CloseFfb();
            g_srcShown = 0; lastStrength = -1;
            { std::lock_guard<std::mutex> l(g_qMx); g_q.clear(); }
            Sleep(20); continue;
        }
        if (!g_ffb && GetTickCount() - lastTry > 1000) { lastTry = GetTickCount(); if (OpenFfb()) lastStrength = -1; }
        if (!g_ffb) { { std::lock_guard<std::mutex> l(g_qMx); g_q.clear(); } Sleep(20); continue; }
        if (GetTickCount() - lastAcq > 500) { lastAcq = GetTickCount(); g_ffb->Acquire(); }
        if (g_cfg.ffbStrength != lastStrength || g_ffbMuted != lastMuted) {
            lastStrength = g_cfg.ffbStrength; lastMuted = g_ffbMuted; ApplyGain();
            if (g_ffbMuted) g_ffb->SendForceFeedbackCommand(DISFFC_STOPALL);
        }
        batch.clear();
        { std::lock_guard<std::mutex> l(g_qMx); batch.assign(g_q.begin(), g_q.end()); g_q.clear(); }
        for (const FfbCmd& c : batch) HandleFfb(c);
        FlushEffects();
        SynthTick();
        Sleep(2);
    }
    CloseFfb();
    timeEndPeriod(1);
    return 0;
}

// ------------------------------------------------------------------ vJoy
static bool g_vjoyAvailable = true;   // vJoyInterface.dll present (delay-loaded)
static bool g_vjOwned = false; static LONG g_vjMax[4] = { 32767, 32767, 32767, 32767 };
static bool OpenVJoy() {
    if (g_vjOwned) return true;
    if (!g_vjoyAvailable) { g_vjoyStatus = L"vJoy: not installed"; return false; }
    if (!vJoyEnabled()) { g_vjoyStatus = L"vJoy: driver not enabled"; return false; }
    VjdStat st = GetVJDStatus(VJOY_ID);
    if (st == VJD_STAT_BUSY) { g_vjoyStatus = L"vJoy: device 1 used by another program"; return false; }
    if (st == VJD_STAT_MISS) { g_vjoyStatus = L"vJoy: device 1 missing (run vJoyConf)"; return false; }
    if (!AcquireVJD(VJOY_ID)) { g_vjoyStatus = L"vJoy: could not acquire device 1"; return false; }
    const UINT ax[4] = { HID_USAGE_X, HID_USAGE_Y, HID_USAGE_Z, HID_USAGE_RX };
    for (int i = 0; i < 4; i++) { LONG m = 32767; if (GetVJDAxisMax(VJOY_ID, ax[i], &m)) g_vjMax[i] = m; }
    ResetVJD(VJOY_ID);
    FfbRegisterGenCB(FfbCallback, nullptr);
    g_vjOwned = true; g_vjoyStatus = L"vJoy: virtual wheel active";
    Log(L"vJoy acquired, ffb=%d", (int)IsDeviceFfb(VJOY_ID));
    return true;
}
static void CloseVJoy() {
    if (!g_vjOwned) return;
    ResetVJD(VJOY_ID); RelinquishVJD(VJOY_ID); g_vjOwned = false; g_vjoyStatus = L"vJoy: idle";
    std::lock_guard<std::mutex> l(g_qMx); g_q.clear();
}

// ------------------------------------------------------------------ worker thread
static DWORD WINAPI Worker(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    timeBeginPeriod(1);
    int lastPov = -2; DWORD lastTry = 0;
    // oscillation detector state
    LONG oscPrev = -1; int oscDir = 0; LONG oscTurn = -1; std::deque<DWORD> oscRev; DWORD lastSteerTrace = 0;
    while (!g_quit) {
        bool want = g_bridgeOn || g_setupActive || g_uiWantsInput;
        if (!want) { ReleaseAllKeys(); if (g_trace) fflush(g_trace); CloseWheel(); CloseVJoy(); { std::lock_guard<std::mutex> l(g_stateMx); g_wheelStatus = L"Wheel: released (bridge off)"; } Sleep(30); continue; }
        if (!g_dev && GetTickCount() - lastTry > 1000) {
            lastTry = GetTickCount();
            bool ok = OpenWheel();
            std::lock_guard<std::mutex> l(g_stateMx);
            g_wheelStatus = ok ? L"Wheel: PXN connected" : L"Wheel: PXN not found - is it plugged in?";
        }
        if (g_bridgeOn) { if (!g_vjOwned) OpenVJoy(); } else CloseVJoy();
        if (g_dev) {
            DIJOYSTATE2 js = {};
            HRESULT hr = g_dev->Poll();
            if (FAILED(hr)) { hr = g_dev->Acquire(); }
            hr = g_dev->GetDeviceState(sizeof(js), &js);
            if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) { g_dev->Acquire(); }
            else if (FAILED(hr)) { CloseWheel(); }
            else {
                LONG raw[8] = { js.lX, js.lY, js.lZ, js.lRx, js.lRy, js.lRz, js.rglSlider[0], js.rglSlider[1] };
                LONG out[F_COUNT];
                for (int f = 0; f < F_COUNT; f++) {
                    int a = g_cfg.axis[f];
                    LONG v = (a >= 0 && a < 8) ? raw[a] : (f == F_STEER ? 16384 : 0);
                    if (a >= 0 && g_cfg.invert[f]) v = 32767 - v;
                    int hm = g_helperMode; if (hm != 0 && hm - 1 != f) v = 16384;   // mapping helper: hold others still
                    out[f] = v;
                }
                {
                    std::lock_guard<std::mutex> l(g_stateMx);
                    memcpy(g_raw, raw, sizeof(raw)); memcpy(g_btn, js.rgbButtons, 32); memcpy(g_out, out, sizeof(out));
                }
                // ---- safety: detect the wheel swinging back and forth by itself
                if (g_bridgeOn && !g_ffbMuted) {
                    LONG s = out[F_STEER]; DWORD now = GetTickCount();
                    if (oscPrev >= 0) {
                        int d = (s > oscPrev + 40) ? 1 : (s < oscPrev - 40) ? -1 : 0;
                        if (d != 0) {
                            if (oscDir != 0 && d != oscDir) {
                                // direction reversal; count it if the swing since the last turn was big (>4% of range)
                                if (oscTurn >= 0 && labs(s - oscTurn) > 2600) oscRev.push_back(now);
                                oscTurn = s;
                            }
                            if (oscTurn < 0) oscTurn = s;
                            oscDir = d;
                        }
                    }
                    oscPrev = s;
                    while (!oscRev.empty() && now - oscRev.front() > 5000) oscRev.pop_front();
                    if (oscRev.size() >= 8) {   // 8 big (>8%) reversals inside 5 s = wheel swinging by itself
                        g_ffbMuted = true; oscRev.clear();
                        Log(L"SAFETY: oscillation detected, force feedback muted"); Trace(L"SAFETY CUTOFF");
                    }
                    if (now - lastSteerTrace > 50) { lastSteerTrace = now; if (g_ffbCount > 0) Trace(L"steer=%ld", s); }
                }
                // ---- physical buttons + D-pad directions
                bool phys[SRC_COUNT] = {};
                for (int i = 0; i < SRC_BUTTONS; i++) phys[i] = (js.rgbButtons[i] & 0x80) != 0;
                DWORD pv = js.rgdwPOV[0];
                if (LOWORD(pv) != 0xFFFF) {
                    int deg = (int)(pv / 100) % 360;
                    phys[SRC_POV0 + 0] = deg >= 300 || deg <= 60;    // up (incl. diagonals)
                    phys[SRC_POV0 + 1] = deg >= 30 && deg <= 150;    // right
                    phys[SRC_POV0 + 2] = deg >= 120 && deg <= 240;   // down
                    phys[SRC_POV0 + 3] = deg >= 210 && deg <= 330;   // left
                }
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
                        int vk = g_keyVk[i] ? g_keyVk[i] : g_cfg.map[i].val;
                        if (keyNow[i]) { g_keyVk[i] = g_cfg.map[i].val; SendKey(g_keyVk[i], true); }
                        else { SendKey(vk, false); g_keyVk[i] = 0; }
                        g_keyDown[i] = keyNow[i];
                    }
                }
                int pov = -1;
                if (povDir[0] && !povDir[2]) pov = 0; else if (povDir[2] && !povDir[0]) pov = 2;
                else if (povDir[1] && !povDir[3]) pov = 1; else if (povDir[3] && !povDir[1]) pov = 3;
                if (g_vjOwned) {
                    JOYSTICK_POSITION p = {}; p.bDevice = (BYTE)VJOY_ID;
                    p.wAxisX = (LONG)((double)out[F_STEER] * g_vjMax[0] / 32767.0);
                    p.wAxisY = (LONG)((double)out[F_THROTTLE] * g_vjMax[1] / 32767.0);
                    p.wAxisZ = (LONG)((double)out[F_BRAKE] * g_vjMax[2] / 32767.0);
                    p.wAxisXRot = (LONG)((double)out[F_CLUTCH] * g_vjMax[3] / 32767.0);
                    p.lButtons = vb;
                    p.bHats = (pov < 0) ? 0xFFFFFFFF : (DWORD)pov; p.bHatsEx1 = p.bHatsEx2 = p.bHatsEx3 = 0xFFFFFFFF;
                    if (!UpdateVJD(VJOY_ID, &p)) { g_vjOwned = false; g_vjoyStatus = L"vJoy: update failed, retrying"; }
                    if (pov != lastPov) { SetDiscPov(pov, VJOY_ID, 1); lastPov = pov; }
                }
            }
        }
        Sleep(1);
    }
    CloseWheel(); CloseVJoy();
    timeEndPeriod(1);
    CoUninitialize();
    return 0;
}

// ------------------------------------------------------------------ UI (custom-drawn, see ui.inc)
#include "version.h"
#include "remote.inc"
#include "update.inc"
#include "ui.inc"
