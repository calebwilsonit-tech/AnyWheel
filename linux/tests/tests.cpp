// Hardware-free checks for the shared telemetry parser and force-feedback synthesizer (synth.h),
// run on Linux. Exits non-zero on the first failure.
#include <cstdio>
#include <cstring>
#include <vector>
#include "synth.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void PutF(std::vector<uint8_t>& b, int off, float v) { memcpy(&b[off], &v, 4); }
static void PutI(std::vector<uint8_t>& b, int off, int32_t v) { memcpy(&b[off], &v, 4); }

struct Scene { int race; float kmh; float combF; float suspL, suspR; int kerb; float surf; float accX; };
static std::vector<uint8_t> Packet(const Scene& s, uint32_t ts, int size = 331) {
    std::vector<uint8_t> b(size, 0);
    PutI(b, 0, s.race); PutI(b, 4, (int32_t)ts); PutF(b, 20, s.accX); PutF(b, 40, s.kmh / 3.6f);
    PutF(b, 68, s.suspL); PutF(b, 72, s.suspR); PutF(b, 76, 0.5f); PutF(b, 80, 0.5f);
    PutI(b, 116, s.kerb); PutI(b, 120, s.kerb); PutF(b, 148, s.surf); PutF(b, 152, s.surf);
    PutF(b, 180, s.combF); PutF(b, 184, s.combF);
    return b;
}
static SynthOut Run(const Scene& s, int frames = 10) {
    SynthState st; SynthOut o; uint32_t ts = 1000;
    for (int i = 0; i < frames; i++) { Tele t; auto p = Packet(s, ts += 16); CHECK(ParseForza(p.data(), (int)p.size(), t)); o = ComputeSynth(t, 0.016f, 50, st); }
    return o;
}

int main() {
    // parser
    { Tele t; std::vector<uint8_t> shortPkt(100, 0); CHECK(!ParseForza(shortPkt.data(), 100, t)); }
    { Tele t; auto p = Packet({ 1, 100, 0, .5f, .5f, 0, 0, 0 }, 42); CHECK(ParseForza(p.data(), (int)p.size(), t)); CHECK(t.valid && t.raceOn == 1 && t.timestampMs == 42);
      CHECK(t.speed * 3.6f > 99.f && t.speed * 3.6f < 101.f); }
    { Tele t; auto p = Packet({ 1, 900, 0, .5f, .5f, 0, 0, 0 }, 1); CHECK(!ParseForza(p.data(), (int)p.size(), t)); }   // 900 km/h = garbage

    // synthesizer
    SynthOut menu = Run({ 0, 0, 0, .5f, .5f, 0, 0, 0 }); CHECK(menu.spring == 1500 && menu.damper == 1800 && menu.constant == 0);
    SynthOut parked = Run({ 1, 0, 0, .5f, .5f, 0, 0, 0 });
    SynthOut fast = Run({ 1, 150, .3f, .5f, .5f, 0, 0, 0 });
    CHECK(fast.spring > parked.spring);                                   // heavier with speed
    CHECK(parked.damper > fast.damper);                                   // extra damping when parked
    SynthOut under = Run({ 1, 150, 1.6f, .5f, .5f, 0, 0, 0 });
    CHECK(under.spring < fast.spring && under.grip < 1.f);                // lighter when the fronts slide
    SynthOut kerb = Run({ 1, 100, .4f, .5f, .5f, 1, 0, 0 });
    CHECK(kerb.sineMag > 0 && kerb.sinePeriodMs == 18);                   // kerb rumble
    SynthOut air = Run({ 1, 100, .3f, 0.f, 0.f, 0, 0, 0 });
    CHECK(air.spring < Run({ 1, 100, .3f, .5f, .5f, 0, 0, 0 }).spring);   // light in the air
    // an impact gives one jolt
    { SynthState st; uint32_t ts = 0; SynthOut o; long peak = 0;
      for (int i = 0; i < 20; i++) { Tele t; auto p = Packet({ 1, 120, .3f, .5f, .5f, 0, 0, i == 10 ? 60.f : 0.f }, ts += 16); ParseForza(p.data(), (int)p.size(), t); o = ComputeSynth(t, 0.016f, 50, st); peak = std::max(peak, std::labs(o.constant)); }
      CHECK(peak > 2000); }

    printf(g_fail ? "%d check(s) failed\n" : "all synth checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
