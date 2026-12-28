// A microphone in front of an old mono boombox playing FM radio.
// station -> airwaves -> antenna -> IF filter -> discriminator -> amplifier -> cone -> grille -> air -> mic
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace fm
{
constexpr int kStations = 8;
constexpr float kPi = 3.14159265358979f;
constexpr float kSpacingHz = 140000.0f, kDeviationHz = 75000.0f;

inline float stationPosition (int i) { return (i + 0.5f) / kStations; }
inline int nearestStation (float dial) { return std::clamp ((int) (dial * kStations), 0, kStations - 1); }
// Drives the tuning lamp only. It has no effect on the sound.
inline float tuningLamp (float dial)
{
    return std::clamp (1.0f - std::abs (dial - stationPosition (nearestStation (dial))) * kStations * 3.0f, 0.0f, 1.0f);
}

struct Biquad
{
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    // type: 0 low-pass, 1 high-pass, 2 resonant peak
    void set (int type, float hz, float q, float sr, float gainDb = 0.0f)
    {
        const float w = 2.0f * kPi * std::min (hz, sr * 0.45f) / sr, cs = std::cos (w), al = std::sin (w) / (2.0f * q);
        const float A = std::pow (10.0f, gainDb / 40.0f);
        float n0, n1, n2, d0 = 1 + al, d1 = -2 * cs, d2 = 1 - al;
        if (type == 0)      { n0 = n2 = (1 - cs) * 0.5f; n1 = 1 - cs; }
        else if (type == 1) { n0 = n2 = (1 + cs) * 0.5f; n1 = -(1 + cs); }
        else                { n0 = 1 + al * A; n1 = -2 * cs; n2 = 1 - al * A; d0 = 1 + al / A; d2 = 1 - al / A; }
        b0 = n0 / d0; b1 = n1 / d0; b2 = n2 / d0; a1 = d1 / d0; a2 = d2 / d0; z1 = z2 = 0;
    }
    float run (float x)
    {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// A station on the air: its audio now, and its carrier frequency relative to the dial.
// Speaker, cabinet and recording chain values, fitted to a reference recording.
struct Voicing { float coneHz = 151, topHz = 6000, mode1 = 5.3f, mode2 = -0.5f, mode3 = 10, cabinet = 12, drive = 0.92f, record = 1, dip = -14; };

struct Source { int index = 0; float l = 0, r = 0, hz = 0; bool present = false; };

class Engine
{
public:
    void prepare (double sampleRate)
    {
        const auto keep = voicing;
        const float fade[] = { fadeDb[0], fadeDb[1], fadeDb[2], fadeDb[3] };
        *this = Engine();
        voicing = keep;
        std::copy (fade, fade + 4, fadeDb);
        sr = (float) sampleRate;
        over = std::max (2, (int) std::lround (384000.0 / sampleRate));
        hi = sr * over;
        emph = 1.0f - std::exp (-1.0f / (sr * 75.0e-6f));
        deemphCoeff = 1.0f - std::exp (-1.0f / (hi * 75.0e-6f));

        const float q6[] = { 0.5176f, 0.7071f, 1.9319f }, q8[] = { 0.5098f, 0.6013f, 0.9000f, 2.5629f };
        for (int k = 0; k < 3; ++k) { ifI[k].set (0, 105000.0f, q6[k], hi); ifQ[k].set (0, 105000.0f, q6[k], hi); }
        for (int k = 0; k < 4; ++k) { audioLp[k].set (0, 15000.0f, q8[k], hi); decimate[k].set (0, sr * 0.42f, q8[k], hi); }
        coupling.set (1, 110.0f, 0.8f, hi);

        // Break-up modes of a small, tired paper cone, then its treble limit.
        mode[0].set (2, 1100.0f, 2.0f, hi, voicing.mode1);
        mode[1].set (2, 2300.0f, 2.5f, hi, voicing.mode2);
        mode[2].set (2, 3700.0f, 3.0f, hi, voicing.mode3);
        coneTop.set (0, voicing.topHz, 0.8f, hi);
        cabinet.set (2, 160.0f, 1.1f, sr, voicing.cabinet);
        scoop.set (2, 580.0f, 0.9f, sr, voicing.dip);

        // Perforated shell: trapped air resonating through the holes, and the shell itself.
        holes.set (0, 4800.0f, 2.2f, sr);
        shell.set (2, 780.0f, 7.0f, sr, 4.0f);
    }

    // antenna, volume, wear and distance are all 0..1. Returns the microphone signal (mono).
    float process (const Source (&src)[2], float antenna, float volume, float wear, float distance)
    {
        // Tuning response: how much of each carrier gets through, by distance from the needle.
        // Full strength only very close to a station, then a long, gradual fade.
        float pass[2] = {};
        for (int k = 0; k < 2; ++k)
        {
            const float d = std::abs (src[k].hz) / kSpacingHz; // in station spacings
            const float at[] = { 0.01f, 0.035f, 0.14f, 0.28f, 0.44f, 0.75f };
            const float db[] = { 0.0f, fadeDb[0], fadeDb[1], fadeDb[2], fadeDb[3], -80.0f };
            float v = d <= at[0] ? 0.0f : db[5];
            for (int j = 0; j < 5; ++j)
                if (d > at[j] && d <= at[j + 1])
                    v = db[j] + (db[j + 1] - db[j]) * (d - at[j]) / (at[j + 1] - at[j]);
            pass[k] = std::pow (10.0f, v / 20.0f);
        }

        // Transmitters: pre-emphasis and the broadcaster's limiter.
        float nowL[2] = {}, nowR[2] = {};
        for (int k = 0; k < 2; ++k)
        {
            const auto& s = src[k];
            if (! s.present) continue;
            const float l = 0.6f * s.l, r = 0.6f * s.r;
            nowL[k] = std::clamp ((l - (1.0f - emph) * preL[s.index]) / emph, -1.0f, 1.0f);
            nowR[k] = std::clamp ((r - (1.0f - emph) * preR[s.index]) / emph, -1.0f, 1.0f);
            preL[s.index] = l; preR[s.index] = r;
        }

        // Station processing: an automatic gain control keeps programmes loud and even.
        for (int k = 0; k < 2; ++k)
        {
            if (! src[k].present) continue;
            float& level = agc[src[k].index];
            const float peak = std::max (std::abs (nowL[k]), std::abs (nowR[k]));
            level += (peak > level ? 200.0f : 3.0f) / sr * (peak - level);
            const float lift = std::min (6.0f, 0.7f / (level + 0.02f));
            nowL[k] = std::clamp (nowL[k] * lift, -1.0f, 1.0f);
            nowR[k] = std::clamp (nowR[k] * lift, -1.0f, 1.0f);
        }

        // Signal meter for the nearest station, falling evenly across the whole fade.
        const float quality = src[0].present
            ? std::clamp ((0.44f - std::abs (src[0].hz) / kSpacingHz) / 0.405f, 0.0f, 1.0f) : 0.0f;

        const float received = 0.12f + 0.88f * antenna * antenna;
        const float gain = 4.0f * volume * volume * voicing.drive;
        float cone = 0.0f;

        for (int n = 1; n <= over; ++n)
        {
            const float t = (float) n / over;
            pilot += 2.0f * kPi * 19000.0f / hi;
            if (pilot > 2.0f * kPi) pilot -= 2.0f * kPi;
            const float p1 = std::cos (pilot), p2 = std::cos (2.0f * pilot);

            // Antenna: whatever carriers are nearby, plus thermal noise.
            float i = gauss() * 0.035f, q = gauss() * 0.035f;
            for (int k = 0; k < 2; ++k)
            {
                const auto& s = src[k];
                if (! s.present) continue;
                // Carriers beyond the simulated bandwidth are faded out so they cannot alias.
                const float window = std::clamp ((190000.0f - std::abs (s.hz)) / 40000.0f, 0.0f, 1.0f);
                if (window == 0.0f) continue;
                const float l = lastL[s.index] + t * (nowL[k] - lastL[s.index]);
                const float r = lastR[s.index] + t * (nowR[k] - lastR[s.index]);
                const float mpx = 0.45f * (l + r) + 0.45f * (l - r) * p2 + 0.1f * p1;
                float& ph = phaseRf[s.index];
                ph += 2.0f * kPi * (s.hz + kDeviationHz * mpx) / hi;
                ph -= 2.0f * kPi * std::floor (ph / (2.0f * kPi));
                i += received * pass[k] * window * std::cos (ph);
                q += received * pass[k] * window * std::sin (ph);
            }

            // Tuner: IF filter, then limiter and discriminator.
            for (int k = 0; k < 3; ++k) { i = ifI[k].run (i); q = ifQ[k].run (q); }
            float a = std::atan2 (q * prevI - i * prevQ, i * prevI + q * prevQ) * hi / (2.0f * kPi * kDeviationHz);
            prevI = i; prevQ = q;
            for (int k = 0; k < 4; ++k) a = audioLp[k].run (a);
            deemph += deemphCoeff * (a - deemph);

            // Weak-signal circuit, as in analog tuners: with little carrier it softens
            // the treble and turns the hiss down.
            hiCut += (quality + (1.0f - quality) * 2.0f * kPi * 3000.0f / hi) * (deemph - hiCut);

            // Amplifier: coupling capacitor, then a supply rail that soft-clips.
            const float v = coupling.run (hiCut * (0.3f + 0.7f * quality)) * gain;
            const float drive = v / std::sqrt (std::sqrt (1.0f + v * v * v * v)); // amplifier rail

            // Cone: a mass on a suspension that stiffens, driven by a coil that leaves the magnet gap.
            const float w0 = 2.0f * kPi * voicing.coneHz, dt = 1.0f / hi;
            const float off = x + 0.15f * wear; // a sagging cone sits off centre
            const float motor = std::max (0.3f, 1.0f - 0.35f * wear * off * off);
            float spring = x * (1.0f + (0.2f + 0.6f * wear) * x * x);
            const float over1 = std::abs (x) - 1.1f;
            if (over1 > 0.0f) spring += std::copysign (10.0f * over1, x); // hits the end of its travel
            const float rub = std::max (0.0f, std::abs (x) - 0.35f) * wear * wear * gauss() * 1.2f;
            const float acc = w0 * w0 * (motor * drive - spring + rub) - w0 / 1.1f * vel;
            vel += acc * dt;
            x = std::clamp (x + vel * dt, -2.0f, 2.0f);

            // Sound pressure follows cone acceleration.
            float p = acc / (w0 * w0);
            for (auto& m : mode) p = m.run (p);
            p = coneTop.run (p);
            for (auto& d : decimate) p = d.run (p);
            cone = p;
        }
        for (int k = 0; k < 2; ++k)
            if (src[k].present) { lastL[src[k].index] = nowL[k]; lastR[src[k].index] = nowR[k]; }

        // Grille: sound bouncing in the gap between cone and shell, then leaving through the holes.
        const float bounce = tap (gap, 0.000175f * sr);
        gapDamp += 0.55f * (bounce - gapDamp);
        const float inGap = cone - 0.35f * gapDamp;
        gap[pos & kMask] = inGap;
        const float out = shell.run (holes.run (inGap));
        air[pos & kMask] = out;

        // Microphone: close up it gets extra bass; further back it hears more of the room.
        const float metres = 0.05f + 0.95f * distance * distance;
        micLow += (1.0f - std::exp (-2.0f * kPi * std::min (900.0f, 55.0f / metres) / sr)) * (out - micLow);
        float mic = out + micLow * std::min (1.2f, 0.12f / metres);

        const float paths[] = { 0.55f, 1.35f, 2.3f }; // extra travel in metres: desk, then two walls
        const float strengths[] = { 0.55f, 0.3f, 0.22f };
        for (int k = 0; k < 3; ++k)
        {
            const float extra = std::sqrt (metres * metres + paths[k] * paths[k]) - metres;
            const float level = strengths[k] * metres / (metres + extra);
            roomDamp[k] += 0.45f * (tap (air, extra / 343.0f * sr) - roomDamp[k]);
            mic += level * roomDamp[k];
        }
        ++pos;

        // The recordist sets the mic gain to suit the distance; a trace of mic hiss remains.
        // Recording input: a loud boombox overloads it, flattening the peaks.
        float rec = cabinet.run (scoop.run (mic)) * voicing.record * (0.3f + volume);
        const float r2 = rec * rec, r8 = r2 * r2 * r2 * r2;
        rec *= std::pow (1.0f + r8, -0.125f);
        return 0.67f * rec + gauss() * 0.0004f * (1.0f + 3.0f * distance);
    }

private:
    static constexpr int kSize = 4096, kMask = kSize - 1;

    float tap (const float (&line)[kSize], float delay) const
    {
        delay = std::clamp (delay, 1.0f, (float) kSize - 2);
        const int whole = (int) delay;
        const float a = line[(pos - whole) & kMask], b = line[(pos - whole - 1) & kMask];
        return a + (delay - whole) * (b - a);
    }
    float uni()
    {
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        return (seed >> 8) * (1.0f / 16777216.0f);
    }
    float gauss() { return (uni() + uni() + uni() + uni() - 2.0f) * 1.732f; }

    float agc[kStations] = {};
    float sr = 44100.0f, hi = 396900.0f, emph = 0.26f, deemphCoeff = 0.03f, pilot = 0.0f;
    float prevI = 1.0f, prevQ = 0.0f, deemph = 0.0f, x = 0.0f, vel = 0.0f, gapDamp = 0.0f, micLow = 0.0f;
    int over = 9, pos = 0;
    uint32_t seed = 0x9e3779b9u;
    float phaseRf[kStations] = {}, lastL[kStations] = {}, lastR[kStations] = {}, preL[kStations] = {}, preR[kStations] = {};
    float hiCut = 0.0f;
    float roomDamp[3] = {}, gap[kSize] = {}, air[kSize] = {};
    Biquad ifI[3], ifQ[3], audioLp[4], decimate[4], coupling, mode[3], scoop, coneTop, holes, shell, cabinet;
public:
    Voicing voicing;
    float fadeDb[4] = { -15, -22, -28, -36 };
};
}
