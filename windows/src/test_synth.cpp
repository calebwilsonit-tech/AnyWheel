// Offline test: builds fake Forza Data Out packets, sends them over UDP loopback, parses them and
// prints the force feedback the bridge would generate. Touches no hardware.
#define NOMINMAX
#include <winsock2.h>
#include <cstdio>
#include <vector>
#include "synth.h"
#pragma comment(lib, "ws2_32.lib")

static void PutF(std::vector<uint8_t>& b, int off, float v) { memcpy(&b[off], &v, 4); }
static void PutI(std::vector<uint8_t>& b, int off, int32_t v) { memcpy(&b[off], &v, 4); }

struct Scene { const char* name; int race; float kmh; float combF; float suspL, suspR; int kerb; float surf; float accX; };

static std::vector<uint8_t> Packet(const Scene& s, uint32_t ts, int size) {
    std::vector<uint8_t> b(size, 0);
    PutI(b, 0, s.race); PutI(b, 4, (int32_t)ts);
    PutF(b, 20, s.accX);
    PutF(b, 40, s.kmh / 3.6f);                       // velocity z (forward)
    PutF(b, 68, s.suspL); PutF(b, 72, s.suspR); PutF(b, 76, 0.5f); PutF(b, 80, 0.5f);
    PutI(b, 116, s.kerb); PutI(b, 120, s.kerb);
    PutF(b, 148, s.surf); PutF(b, 152, s.surf);
    PutF(b, 180, s.combF); PutF(b, 184, s.combF);
    return b;
}

int main() {
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP), tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(5399); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(rx, (sockaddr*)&a, sizeof(a)) != 0) { printf("bind failed\n"); return 1; }
    DWORD tv = 500; setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    const Scene scenes[] = {
        { "menu (race off)",          0,   0, 0.0f, 0.5f, 0.5f, 0, 0.0f,  0 },
        { "parked",                   1,   0, 0.0f, 0.5f, 0.5f, 0, 0.0f,  0 },
        { "50 km/h cruising",         1,  50, 0.3f, 0.5f, 0.5f, 0, 0.0f,  0 },
        { "150 km/h cruising",        1, 150, 0.3f, 0.5f, 0.5f, 0, 0.0f,  0 },
        { "150 km/h understeer",      1, 150, 1.6f, 0.5f, 0.5f, 0, 0.0f,  0 },
        { "100 km/h on kerb",         1, 100, 0.4f, 0.5f, 0.5f, 1, 0.0f,  0 },
        { "80 km/h gravel",           1,  80, 0.5f, 0.5f, 0.5f, 0, 0.4f,  0 },
        { "airborne jump",            1, 120, 0.0f, 0.0f, 0.0f, 0, 0.0f,  0 },
    };
    int fails = 0;
    for (int size : { 232, 324, 331, 400 }) {
        SynthState st; uint32_t ts = 1000;
        printf("\n=== packet size %d ===\n", size);
        for (auto& s : scenes) {
            SynthOut o;
            for (int k = 0; k < 5; k++) {   // a few frames so smoothing settles
                auto p = Packet(s, ts += 16, size);
                sendto(tx, (const char*)p.data(), (int)p.size(), 0, (sockaddr*)&a, sizeof(a));
                uint8_t buf[2048]; int n = recv(rx, (char*)buf, sizeof(buf), 0);
                Tele t; if (n <= 0 || !ParseForza(buf, n, t)) { printf("  PARSE FAILED for %s\n", s.name); fails++; break; }
                o = ComputeSynth(t, 0.016f, 50, st);
            }
            printf("  %-24s spring=%5ld damper=%5ld const=%6ld sine=%5ld/%2ldms grip=%.2f\n", s.name, o.spring, o.damper, o.constant, o.sineMag, o.sinePeriodMs, o.grip);
        }
    }
    // bump: left front compresses suddenly -> torque pulse, then decays
    {
        SynthState st; uint32_t ts = 0; printf("\n=== bump on left front at 80 km/h ===\n");
        float seq[] = { 0.5f, 0.5f, 0.7f, 0.6f, 0.5f, 0.5f, 0.5f };
        for (float sl : seq) {
            Scene s = { "", 1, 80, 0.3f, sl, 0.5f, 0, 0, 0 }; auto p = Packet(s, ts += 16, 324); Tele t; ParseForza(p.data(), (int)p.size(), t);
            auto o = ComputeSynth(t, 0.016f, 50, st); printf("  suspL=%.2f const=%ld\n", sl, o.constant);
        }
    }
    // impact: sudden lateral accel spike
    {
        SynthState st; uint32_t ts = 0; printf("\n=== wall impact at 100 km/h ===\n");
        float ax[] = { 0, 0, 60, 5, 0, 0, 0, 0, 0 };
        for (float x : ax) {
            Scene s = { "", 1, 100, 0.3f, 0.5f, 0.5f, 0, 0, x }; auto p = Packet(s, ts += 16, 324); Tele t; ParseForza(p.data(), (int)p.size(), t);
            auto o = ComputeSynth(t, 0.016f, 50, st); printf("  accX=%5.1f const=%ld\n", x, o.constant);
        }
    }
    // garbage packets must be rejected
    {
        std::vector<uint8_t> shortPkt(100, 0); Tele t;
        if (ParseForza(shortPkt.data(), 100, t)) { printf("FAIL: short packet accepted\n"); fails++; }
        Scene s = { "", 1, 5000, 0, 0.5f, 0.5f, 0, 0, 0 }; auto p = Packet(s, 1, 324);
        if (ParseForza(p.data(), 324, t)) { printf("FAIL: 5000 km/h accepted\n"); fails++; }
    }
    printf("\n%s (%d failures)\n", fails ? "TESTS FAILED" : "ALL TESTS PASSED", fails);
    closesocket(rx); closesocket(tx); WSACleanup();
    return fails;
}
