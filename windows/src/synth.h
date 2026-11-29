// Forza "Data Out" telemetry parser + force-feedback synthesizer.
// Pure functions (no Windows / DirectInput) so they can be unit-tested.
//
// Every Forza since FM7 starts its UDP packet with the same 232-byte "sled" block; Horizon games
// then append extra fields. Only the sled block is used here, so the parser works for any packet
// size >= 232 and does not depend on FH6's exact layout of the later fields.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>

struct Tele {
    bool valid = false;
    int32_t raceOn = 0;
    uint32_t timestampMs = 0;
    float rpm = 0, maxRpm = 0;
    float acc[3] = {};        // m/s^2, car local: x right, y up, z forward
    float vel[3] = {};        // m/s, car local
    float angVel[3] = {};     // rad/s: pitch, yaw, roll
    float suspN[4] = {};      // normalized suspension travel 0 (extended) .. 1 (compressed): FL FR RL RR
    float slipRatio[4] = {};
    int32_t rumble[4] = {};   // wheel on rumble strip (1/0)
    float puddle[4] = {};
    float surf[4] = {};       // surface rumble
    float slipAngle[4] = {};  // normalized: |x| > 1 = loss of grip
    float combSlip[4] = {};   // normalized combined slip
    float speed = 0;          // m/s
};

static inline float RdF(const uint8_t* b, int off) { float f; memcpy(&f, b + off, 4); return std::isfinite(f) ? f : 0.f; }
static inline int32_t RdI(const uint8_t* b, int off) { int32_t v; memcpy(&v, b + off, 4); return v; }

static inline bool ParseForza(const uint8_t* b, int len, Tele& t) {
    if (len < 232) return false;
    t = Tele();
    t.raceOn = RdI(b, 0);
    t.timestampMs = (uint32_t)RdI(b, 4);
    t.maxRpm = RdF(b, 8); t.rpm = RdF(b, 16);
    for (int i = 0; i < 3; i++) { t.acc[i] = RdF(b, 20 + 4 * i); t.vel[i] = RdF(b, 32 + 4 * i); t.angVel[i] = RdF(b, 44 + 4 * i); }
    for (int i = 0; i < 4; i++) {
        t.suspN[i] = RdF(b, 68 + 4 * i);
        t.slipRatio[i] = RdF(b, 84 + 4 * i);
        t.rumble[i] = RdI(b, 116 + 4 * i);
        t.puddle[i] = RdF(b, 132 + 4 * i);
        t.surf[i] = RdF(b, 148 + 4 * i);
        t.slipAngle[i] = RdF(b, 164 + 4 * i);
        t.combSlip[i] = RdF(b, 180 + 4 * i);
    }
    t.speed = std::sqrt(t.vel[0] * t.vel[0] + t.vel[1] * t.vel[1] + t.vel[2] * t.vel[2]);
    // sanity: reject garbage (speeds above 700 km/h, absurd accelerations)
    if (t.speed > 200.f || std::fabs(t.acc[0]) > 1000.f) return false;
    t.valid = true;
    return true;
}

// All outputs are DirectInput units (0..10000 / -10000..10000) before the user's strength slider.
struct SynthOut {
    long spring = 0;      // centring spring coefficient (computed by the wheel itself - always the correct direction)
    long damper = 0;      // damper coefficient (also computed by the wheel)
    long constant = 0;    // bumps / impacts
    long sineMag = 0;     // kerbs / gravel texture
    long sinePeriodMs = 30;
    float grip = 1.f;     // for display
};

struct SynthState {
    bool havePrev = false;
    Tele prev;
    float jolt = 0.f;
    float impactLeftMs = 0.f;
    float impactSign = 1.f;
    float impactCooldownMs = 0.f;   // one jolt per impact, not one per packet
};

static inline float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// roadDetail: 0..100 (bumps / kerbs / gravel amount)
static inline SynthOut ComputeSynth(const Tele& t, float dtSec, int roadDetail, SynthState& st) {
    SynthOut o;
    const float rd = Clampf(roadDetail / 100.f, 0.f, 1.f);
    if (!t.valid || !t.raceOn) {           // menus, paused, replays: gentle centring only
        o.spring = 1500; o.damper = 1800;
        st.havePrev = false; st.jolt = 0; st.impactLeftMs = 0;
        return o;
    }
    const float kmh = t.speed * 3.6f;

    // ---- weight: heavier with speed, lighter when the front tyres slide (understeer) or are in the air
    float spring = 2500.f + Clampf(kmh, 0.f, 160.f) / 160.f * 6500.f;   // 25% .. 90% of the wheel's centring force
    float cs = (std::fabs(t.combSlip[0]) + std::fabs(t.combSlip[1])) * 0.5f;
    float grip = cs <= 0.8f ? 1.f : std::max(0.3f, 1.f - (cs - 0.8f) * 0.8f);
    bool airborne = t.suspN[0] < 0.02f && t.suspN[1] < 0.02f;
    if (airborne) grip *= 0.3f;
    o.grip = grip;
    o.spring = (long)(spring * grip);

    // ---- damping: keeps a direct-drive wheel from oscillating; extra at parking speeds
    float damper = 1600.f + (kmh < 15.f ? (15.f - kmh) / 15.f * 1400.f : 0.f);
    o.damper = (long)damper;

    // ---- bumps: left/right front suspension moving differently twists the wheel
    if (st.havePrev && dtSec > 0.001f && dtSec < 0.2f) {
        float dvL = (t.suspN[0] - st.prev.suspN[0]) / dtSec;
        float dvR = (t.suspN[1] - st.prev.suspN[1]) / dtSec;
        float bump = Clampf((dvL - dvR) * 900.f, -3500.f, 3500.f) * rd;
        st.jolt = 0.6f * st.jolt + 0.4f * bump;

        // impacts: sudden change in acceleration (walls, cars, big landings)
        float dax = t.acc[0] - st.prev.acc[0], daz = t.acc[2] - st.prev.acc[2];
        float jerk = std::sqrt(dax * dax + daz * daz);
        if (jerk > 25.f && kmh > 10.f && st.impactCooldownMs <= 0.f) {
            st.impactLeftMs = 90.f; st.impactCooldownMs = 400.f; st.impactSign = dax >= 0 ? 1.f : -1.f;
        }
    }
    if (st.impactCooldownMs > 0.f) st.impactCooldownMs -= dtSec * 1000.f;
    float c = st.jolt;
    if (st.impactLeftMs > 0) { c += st.impactSign * 4500.f * std::min(1.f, rd + 0.3f); st.impactLeftMs -= dtSec * 1000.f; }
    o.constant = (long)Clampf(c, -6000.f, 6000.f);

    // ---- texture: kerbs (rumble strips) and rough surfaces
    bool kerb = t.rumble[0] || t.rumble[1];
    float sr = std::max(std::fabs(t.surf[0]), std::fabs(t.surf[1]));
    if (kerb && kmh > 5.f) { o.sineMag = (long)(3000.f * rd); o.sinePeriodMs = 18; }
    else if (sr > 0.02f && kmh > 5.f) { o.sineMag = (long)(Clampf(sr, 0.f, 1.f) * 2200.f * rd); o.sinePeriodMs = 35; }

    st.prev = t; st.havePrev = true;
    return o;
}
